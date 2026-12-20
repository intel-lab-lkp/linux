// SPDX-License-Identifier: GPL-2.0

//! Slub allocator sheaf abstraction.
//!
//! Sheaves are percpu array-based caching layers for the slub allocator.
//! They provide a mechanism for pre-allocating objects that can later
//! be retrieved without risking allocation failure, making them useful in
//! contexts where memory allocation must be guaranteed to succeed.
//!
//! The term "sheaf" is the English word for a bundle of straw. In this context
//! it means a bundle of pre-allocated objects. A per-NUMA-node cache of sheaves
//! is called a "barn". Because you store your sheaves in barns.
//!
//! # Use cases
//!
//! Sheaves are particularly useful when:
//!
//! - Allocations must be guaranteed to succeed in a restricted context (e.g.,
//!   while holding locks or in atomic context).
//! - Multiple allocations need to be performed as a batch operation.
//! - Fast-path allocation performance is critical. Allocating from a sheaf
//!   takes an object from an array that the caller owns and does not take
//!   the per-CPU lock of the cache. Note that the abstraction adds reference
//!   counting on top of this, see [`Sheaf`].
//!
//! # Architecture
//!
//! The sheaf system consists of three main components:
//!
//! - [`KMemCache`]: A slab cache configured with sheaf support.
//! - [`Sheaf`]: A pre-filled container of objects from a specific cache.
//! - [`SBox`]: An owned allocation from a sheaf, similar to a `Box`.
//!
//! # Examples
//!
//! ```
//! use kernel::alloc::sheaf::{KMemCache, KMemCacheInit};
//! use kernel::prelude::*;
//!
//! struct MyObject {
//!     value: u32,
//! }
//!
//! impl KMemCacheInit for MyObject {
//!     fn init() -> impl Init<MyObject> {
//!         init!(MyObject { value: 0 })
//!     }
//! }
//!
//! // Create a cache with a sheaf capacity of at least 16 objects.
//! let cache = KMemCache::<MyObject>::new(c"my_cache", 16)?;
//!
//! // Pre-fill a sheaf with at least 8 objects.
//! let mut sheaf = cache.as_arc_borrow().sheaf(8, GFP_KERNEL)?;
//!
//! // Allocations from the sheaf are guaranteed to succeed until empty.
//! let obj = sheaf.alloc().ok_or(ENOMEM)?;
//!
//! // Return the sheaf when done, attempting to refill it.
//! sheaf.return_refill(GFP_KERNEL);
//! # Ok::<(), Error>(())
//! ```
//!
//! # Constraints
//!
//! - Sheaves are slower when `CONFIG_SLUB_TINY` is enabled, or when slab
//!   debugging (`slab_debug`) is enabled for the cache, due to cpu sheaves
//!   being disabled. All prefilled sheaves become "oversize" and go through a
//!   slower allocation path.
//! - The sheaf capacity of a cache is decided at cache creation time. The
//!   capacity requested when creating the cache is a minimum. The allocator
//!   calculates a capacity based on the object size and uses the larger of the
//!   two.
//!
//! # Context
//!
//! The slab allocator protects the per-CPU sheaves of a cache with a per-CPU
//! lock. Of the operations on a sheaf, only those on a regular sheaf take
//! the lock, that is, on a sheaf that is created with a `size` that does not
//! exceed the sheaf capacity of the cache:
//!
//! - Creating a regular sheaf takes the lock.
//! - Returning or dropping a regular sheaf takes the lock, unless the sheaf
//!   was filled from the memory reserves.
//!
//! Creating, returning and dropping an oversize sheaf do not take the lock.
//!
//! Without `PREEMPT_RT`, taking the lock only disables preemption, so an
//! interrupt handler on the same CPU can take the lock while it is held. A
//! caller cannot rely on a sheaf being oversize, as the allocator selects
//! the sheaf capacity of the cache. A sheaf must therefore not be created,
//! returned or dropped in hard or soft interrupt context.
//!
//! These operations do not sleep when they are called with [`GFP_NOWAIT`],
//! and a sheaf that is dropped is returned with [`GFP_NOWAIT`]. They can thus
//! be called in atomic context outside of interrupt handlers, for instance
//! with a spinlock held or with preemption disabled. Note that dropping a
//! [`Sheaf`] or an [`SBox`] may drop the last reference to the
//! [`KMemCache`], which may sleep. See the `# Context` section of
//! [`KMemCache`].
//!
//! Allocating from a sheaf with [`Sheaf::alloc`] does not take the lock and
//! does not sleep, so it is not restricted in this way.
//!
//! On `PREEMPT_RT` kernels, the locks of the slab allocator are sleeping
//! locks. As for any other use of the memory allocator, the functions in
//! this module must then not be called with a raw spinlock held, or with
//! preemption or interrupts disabled.

// TODO: The `# Constraints` section above names `CONFIG_SLUB_TINY`. Update it
// when the `slab_tiny` boot parameter is merged. The option then only selects
// the default of the parameter.

use core::{
    convert::Infallible,
    marker::PhantomData,
    ops::{
        Deref,
        DerefMut, //
    },
    ptr::NonNull, //
};

use kernel::prelude::*;

use crate::sync::{Arc, ArcBorrow};

/// A slab cache with sheaf support.
///
/// This type wraps a kernel `kmem_cache` configured with a sheaf capacity,
/// enabling pre-allocation of objects via [`Sheaf`].
///
/// For now, this type only exists for sheaf management.
///
/// # Type parameter
///
/// - `T`: The type of objects managed by this cache. Must implement
///   [`KMemCacheInit`] to provide initialization logic for new allocations.
///
/// # Context
///
/// Dropping the last reference to a `KMemCache` destroys the cache via
/// `kmem_cache_destroy`, which may sleep. [`Sheaf`] and [`SBox`] instances
/// created from the cache each hold a reference, so the last reference may
/// be dropped when one of those is dropped. The last reference must not be
/// dropped from a context where sleeping is not allowed.
///
/// # Invariants
///
/// - `cache` is a valid pointer to a `kmem_cache` created with
///   `__kmem_cache_create_args`.
/// - The cache is valid for the lifetime of this struct.
pub struct KMemCache<T: KMemCacheInit> {
    cache: NonNull<bindings::kmem_cache>,
    _p: PhantomData<T>,
}

// SAFETY: `KMemCache<T>` owns a `kmem_cache`, which is internally
// synchronized and has no thread affinity. The cache may be destroyed from a
// thread other than the one that created it.
unsafe impl<T: KMemCacheInit + Send> Send for KMemCache<T> {}

// SAFETY: All operations available through `&KMemCache<T>` are
// internally synchronized by the C side, so the cache may be used from
// multiple threads concurrently if the objects it manages can be sent between
// threads.
unsafe impl<T: KMemCacheInit + Send> Sync for KMemCache<T> {}

impl<T: KMemCacheInit> KMemCache<T> {
    // TODO: The documentation of `new` names `CONFIG_SLUB_TINY`. Update it
    // when the `slab_tiny` boot parameter is merged. The option then only
    // selects the default of the parameter.

    /// Creates a new slab cache with sheaf support.
    ///
    /// Creates a kernel slab cache for objects of type `T` with at least the
    /// specified sheaf capacity. The cache uses the provided `name` for
    /// identification in `/sys/kernel/slab/` and debugging output. The slab
    /// allocator can keep a pointer to `name` after the cache is created, so
    /// the name must be `'static`.
    ///
    /// Creating a cache may sleep, so this function must not be called from a
    /// context where sleeping is not allowed.
    ///
    /// `sheaf_capacity` is the minimum number of objects that a regular sheaf
    /// from this cache can hold. The allocator calculates a capacity based on
    /// the object size and uses the larger of the two, so a value of zero
    /// selects the calculated capacity. Set `sheaf_capacity` to the largest
    /// `size` that is expected to be passed to [`sheaf`](Self::sheaf) to avoid
    /// oversize sheaves. The value is ignored when `CONFIG_SLUB_TINY` is
    /// enabled or when slab debugging (`slab_debug`) is enabled for the cache.
    ///
    /// `T` must not be a zero-sized type, and it must not be larger than
    /// `KMALLOC_MAX_SIZE`. Creating a cache for such a type is a build error.
    ///
    /// # Errors
    ///
    /// Returns [`ENOMEM`] if the slab allocator fails to create the cache, or
    /// if the allocation of the [`Arc`] fails.
    pub fn new(name: &'static CStr, sheaf_capacity: u32) -> Result<Arc<Self>> {
        // The slab allocator cannot manage objects of these sizes. It only
        // rejects a size of zero itself when `CONFIG_DEBUG_VM` is enabled.
        // Without that option, a size of zero may cause a division by zero
        // when the cache is created. For objects that are too large, the
        // creation of the cache fails. Reject both when the code is built
        // instead.
        const {
            assert!(
                core::mem::size_of::<T>() != 0,
                "A slab cache cannot hold objects of a zero-sized type"
            );
            assert!(
                core::mem::size_of::<T>() <= bindings::KMALLOC_MAX_SIZE as usize,
                "A slab cache cannot hold objects larger than `KMALLOC_MAX_SIZE`"
            );
        }

        let flags = 0;
        let mut args: bindings::kmem_cache_args = pin_init::zeroed();
        args.sheaf_capacity = sheaf_capacity;

        // With an alignment of zero, the slab allocator only guarantees
        // `ARCH_SLAB_MINALIGN`, which may be smaller than the alignment of `T`.
        args.align = core::mem::align_of::<T>().try_into()?;

        // NOTE: `T::init` is not installed as the constructor of the cache.
        // The slab allocator runs a constructor when it adds memory to the
        // cache, not when an object is allocated, and it has no matching
        // destructor. Objects are initialized in `Sheaf::alloc` instead.
        args.ctor = None;

        // SAFETY: `name` is a valid C string. It is `'static`, so the slab
        // allocator can keep a pointer to it. `args` is properly initialized,
        // and the size of `T` is not zero and not larger than
        // `KMALLOC_MAX_SIZE`, as asserted above.
        let ptr = unsafe {
            bindings::__kmem_cache_create_args(
                name.as_char_ptr(),
                core::mem::size_of::<T>().try_into()?,
                &mut args,
                flags,
            )
        };

        // INVARIANT: `ptr` was returned by `__kmem_cache_create_args` and is
        // non-null (checked below). The cache is valid until
        // `kmem_cache_destroy` is called in `Drop`.
        Ok(Arc::new(
            Self {
                cache: NonNull::new(ptr).ok_or(ENOMEM)?,
                _p: PhantomData,
            },
            GFP_KERNEL,
        )?)
    }

    /// Creates a pre-filled sheaf from this cache.
    ///
    /// Allocates a sheaf and pre-fills it with at least `size` objects. Once
    /// created, allocations from the sheaf via [`Sheaf::alloc`] are guaranteed
    /// to succeed until the sheaf is depleted.
    ///
    /// `size` must not be zero. If `size` exceeds the sheaf capacity of the
    /// cache, an "oversize" sheaf is allocated. Oversize sheaves are slower to
    /// create, and they are flushed and freed rather than cached for reuse
    /// when returned.
    ///
    /// The allocation flags `gfp` control how memory is obtained. Use
    /// [`GFP_KERNEL`] for normal allocations that may sleep, or
    /// [`GFP_NOWAIT`] for non-blocking allocations.
    ///
    /// This function must not be called in interrupt context. See the
    /// `# Context` section of the [module documentation](self).
    ///
    /// # Errors
    ///
    /// Returns [`ENOMEM`] if the sheaf or its objects could not be allocated,
    /// or if `size` is zero. Returns [`EINVAL`] if `size` does not fit in a
    /// `u32`.
    #[inline]
    pub fn sheaf(
        self: ArcBorrow<'_, Self>,
        size: usize,
        gfp: kernel::alloc::Flags,
    ) -> Result<Sheaf<T>> {
        // SAFETY: `self.as_raw()` returns a valid cache pointer, and `size`
        // has been validated to fit in a `c_uint`.
        let ptr = unsafe {
            bindings::kmem_cache_prefill_sheaf(self.as_raw(), gfp.as_raw(), size.try_into()?)
        };

        // INVARIANT: `ptr` was returned by `kmem_cache_prefill_sheaf` and is
        // non-null (checked below). `cache` is the cache from which this sheaf
        // was created. `dropped` is false since the sheaf has not been returned.
        Ok(Sheaf {
            sheaf: NonNull::new(ptr).ok_or(ENOMEM)?,
            cache: self.into(),
            dropped: false,
        })
    }

    #[inline]
    fn as_raw(&self) -> *mut bindings::kmem_cache {
        self.cache.as_ptr()
    }
}

impl<T: KMemCacheInit> Drop for KMemCache<T> {
    fn drop(&mut self) {
        // SAFETY: `self.as_raw()` returns a valid cache pointer that was
        // created by `__kmem_cache_create_args`. As all objects allocated from
        // this hold a reference on `self`, they must have been dropped for this
        // `drop` method to execute.
        unsafe { bindings::kmem_cache_destroy(self.as_raw()) };
    }
}

/// Trait for types that can be initialized in a slab cache.
///
/// This trait provides the initialization logic for the objects of a
/// [`KMemCache`]. An object is initialized when it is allocated from a
/// [`Sheaf`].
///
/// # Implementation
///
/// Implementers must provide [`init`](KMemCacheInit::init), which returns
/// an in-place initializer for the type.
///
/// # Examples
///
/// ```
/// use kernel::alloc::sheaf::KMemCacheInit;
/// use kernel::prelude::*;
///
/// struct MyData {
///     counter: u32,
///     name: [u8; 16],
/// }
///
/// impl KMemCacheInit for MyData {
///     fn init() -> impl Init<MyData> {
///         init!(MyData {
///             counter: 0,
///             name: [0; 16],
///         })
///     }
/// }
/// ```
pub trait KMemCacheInit: Sized {
    /// Returns an initializer for creating new objects of this type.
    ///
    /// The initializer is applied to newly allocated objects when they are
    /// allocated from a sheaf via [`Sheaf::alloc`]. The cache itself has no
    /// constructor. The initializer should set all fields to their default or
    /// initial values.
    fn init() -> impl Init<Self, Infallible>;
}

/// A pre-filled container of slab objects.
///
/// A sheaf holds a set of pre-allocated objects from a [`KMemCache`].
/// Allocations from a sheaf are guaranteed to succeed until the sheaf is
/// depleted, making sheaves useful in contexts where allocation failure is
/// not acceptable.
///
/// Allocating from a sheaf is cheap. A sheaf is owned by its user, so
/// [`Sheaf::alloc`] takes an object from the array of the sheaf without
/// taking the per-CPU lock of the cache, whereas an allocation directly from
/// the cache takes that lock. Note that each [`SBox`] allocated from a sheaf
/// holds a reference to the cache the sheaf was created from, to keep the
/// cache alive until the object is freed. [`Sheaf::alloc`] thus increments
/// the reference count of the cache, and dropping the [`SBox`] decrements
/// it. Both are atomic operations on a counter that is shared by all users
/// of the cache.
///
/// # Lifecycle
///
/// Sheaves are created via [`KMemCache::sheaf`] and should be returned to the
/// allocator when no longer needed via [`Sheaf::return_refill`]. If a sheaf is
/// simply dropped, it is returned with `GFP_NOWAIT` flags, which may result in
/// the sheaf being flushed and freed rather than being cached for reuse.
///
/// A sheaf holds a reference to the [`KMemCache`] it was created from.
/// Dropping the sheaf may thus drop the last reference to the cache and
/// destroy the cache, which may sleep. See the `# Context` section of
/// [`KMemCache`].
///
/// # Invariants
///
/// - `sheaf` is a valid pointer to a `slab_sheaf` obtained from
///   `kmem_cache_prefill_sheaf`.
/// - `cache` is the cache from which this sheaf was created.
/// - `dropped` tracks whether the sheaf has been explicitly returned.
pub struct Sheaf<T: KMemCacheInit> {
    sheaf: NonNull<bindings::slab_sheaf>,
    cache: Arc<KMemCache<T>>,
    dropped: bool,
}

// SAFETY: A prefilled sheaf is exclusively owned by the caller and has no
// affinity to the CPU or thread that created it: `kmem_cache_alloc_from_sheaf`
// does not touch percpu state, and `kmem_cache_return_sheaf` reattaches the
// sheaf to the CPU that is current at return time. Thus the sheaf may be sent
// to another thread if the objects it manages can.
unsafe impl<T: KMemCacheInit + Send> Send for Sheaf<T> {}

// NOTE: `Sheaf` is deliberately not `Sync`. The C side mutates sheaf state
// without synchronization, relying on the caller's exclusive ownership. The
// mutable receivers of the methods on `Sheaf` enforce this exclusivity.

impl<T: KMemCacheInit> Sheaf<T> {
    #[inline]
    fn as_raw(&self) -> *mut bindings::slab_sheaf {
        self.sheaf.as_ptr()
    }

    /// Returns the sheaf to the cache and tries to refill it using `flags`.
    ///
    /// If the sheaf cannot simply become the percpu spare sheaf, but there's
    /// space for a full sheaf in the barn, we try to refill the sheaf back to
    /// the cache's `sheaf_capacity` to avoid handling partially full sheaves.
    ///
    /// If the refill fails because `flags` is e.g. [`GFP_NOWAIT`], or the barn
    /// is full, the sheaf is instead flushed and freed.
    ///
    /// This function must not be called in interrupt context. See the
    /// `# Context` section of the [module documentation](self).
    #[inline]
    pub fn return_refill(mut self, flags: kernel::alloc::Flags) {
        self.dropped = true;
        // SAFETY: `self.cache.as_raw()` and `self.as_raw()` return valid
        // pointers to the cache and sheaf respectively.
        unsafe {
            bindings::kmem_cache_return_sheaf(self.cache.as_raw(), flags.as_raw(), self.as_raw())
        };
        drop(self);
    }

    /// Allocates an object from the sheaf.
    ///
    /// Returns a new [`SBox`] containing an initialized object, or [`None`]
    /// if the sheaf is depleted. Allocations are guaranteed to succeed as
    /// long as the sheaf contains pre-allocated objects.
    ///
    /// The `gfp` flags passed to `kmem_cache_alloc_from_sheaf` are set to zero,
    /// meaning no additional flags like `__GFP_ZERO` or `__GFP_ACCOUNT` are
    /// applied.
    ///
    /// The returned `T` is initialized as part of this function.
    pub fn alloc(&mut self) -> Option<SBox<T>> {
        // SAFETY: `self.cache.as_raw()` and `self.as_raw()` return valid
        // pointers. The function returns NULL when the sheaf is empty.
        let ptr =
            unsafe { bindings::kmem_cache_alloc_from_sheaf(self.cache.as_raw(), 0, self.as_raw()) };

        let ptr = NonNull::new(ptr.cast::<T>())?;

        // SAFETY:
        // - `ptr` points to uninitialized memory for a `T`, as it was just
        //   returned by the cache.
        // - The initializer is an `Init`, so `ptr` does not need to be pinned.
        unsafe { pin_init::raw_init(ptr.as_ptr(), T::init()) };

        // INVARIANT: `ptr` was returned by `kmem_cache_alloc_from_sheaf`
        // and initialized above. `cache` is the cache from which this object
        // was allocated. The object remains valid until freed in `Drop`.
        Some(SBox {
            ptr,
            cache: self.cache.clone(),
        })
    }
}

impl<T: KMemCacheInit> Drop for Sheaf<T> {
    fn drop(&mut self) {
        if !self.dropped {
            // SAFETY: `self.cache.as_raw()` and `self.as_raw()` return valid
            // pointers. Using `GFP_NOWAIT` because the drop may occur in a
            // context where sleeping is not permitted.
            unsafe {
                bindings::kmem_cache_return_sheaf(
                    self.cache.as_raw(),
                    GFP_NOWAIT.as_raw(),
                    self.as_raw(),
                )
            };
        }
    }
}

/// An owned allocation from a cache sheaf.
///
/// `SBox` is similar to `Box` but is backed by a slab cache allocation obtained
/// through a [`Sheaf`]. It provides owned access to an initialized object and
/// ensures the object is properly freed back to the cache when dropped.
///
/// The contained `T` is initialized when the `SBox` is returned from
/// [`Sheaf::alloc`] and dropped when the `SBox` is dropped.
///
/// An `SBox` holds a reference to the [`KMemCache`] it was allocated from.
/// Dropping the `SBox` may thus drop the last reference to the cache and
/// destroy the cache, which may sleep. See the `# Context` section of
/// [`KMemCache`].
///
/// # Invariants
///
/// - `ptr` points to a valid, initialized object of type `T`.
/// - `cache` is the cache from which this object was allocated.
/// - The object remains valid for the lifetime of the `SBox`.
pub struct SBox<T: KMemCacheInit> {
    ptr: NonNull<T>,
    cache: Arc<KMemCache<T>>,
}

// SAFETY: `SBox<T>` owns a `T`. Sheaf allocated objects are ordinary slab
// objects that may be freed from any thread, so an `SBox<T>` may be sent to
// another thread if `T` can.
unsafe impl<T: KMemCacheInit + Send> Send for SBox<T> {}

// SAFETY: `SBox<T>` has no interior mutability, so sharing `&SBox<T>` between
// threads only shares `&T`.
unsafe impl<T: KMemCacheInit + Sync> Sync for SBox<T> {}

impl<T: KMemCacheInit> Deref for SBox<T> {
    type Target = T;

    #[inline]
    fn deref(&self) -> &Self::Target {
        // SAFETY: `ptr` is valid and properly aligned per the type invariants.
        unsafe { self.ptr.as_ref() }
    }
}

impl<T: KMemCacheInit> DerefMut for SBox<T> {
    #[inline]
    fn deref_mut(&mut self) -> &mut Self::Target {
        // SAFETY: `ptr` is valid and properly aligned per the type invariants,
        // and we have exclusive access via `&mut self`.
        unsafe { self.ptr.as_mut() }
    }
}

impl<T: KMemCacheInit> Drop for SBox<T> {
    fn drop(&mut self) {
        // SAFETY: By type invariant, `ptr` points to a valid and initialized
        // object. We do not touch `ptr` after returning it to the cache.
        unsafe { core::ptr::drop_in_place(self.ptr.as_ptr()) };

        // SAFETY: `self.ptr` was allocated from `self.cache` via
        // `kmem_cache_alloc_from_sheaf` and is valid.
        unsafe {
            bindings::kmem_cache_free(self.cache.as_raw(), self.ptr.as_ptr().cast());
        }
    }
}
