// SPDX-License-Identifier: GPL-2.0

//! Slub allocator sheaf abstraction.
//!
//! Sheaves are percpu array-based caching layers for the slub allocator.
//! They provide a mechanism for pre-allocating objects that can later
//! be retrieved without risking allocation failure, making them useful in
//! contexts where memory allocation must be guaranteed to succeed.
//!
//! The term "sheaf" is the english word for a bundle of straw. In this context
//! it means a bundle of pre-allocated objects. A per-NUMA-node cache of sheaves
//! is called a "barn". Because you store your sheafs in barns.
//!
//! # Use cases
//!
//! Sheaves are particularly useful when:
//!
//! - Allocations must be guaranteed to succeed in a restricted context (e.g.,
//!   while holding locks or in atomic context).
//! - Multiple allocations need to be performed as a batch operation.
//! - Fast-path allocation performance is critical, as sheaf allocations avoid
//!   atomic operations by using local locks with preemption disabled. Note
//!   that the abstraction adds reference counting on top of this for dynamic
//!   caches, see [`Sheaf`].
//!
//! # Architecture
//!
//! The sheaf system supports two modes of operation:
//!
//! - **Static caches**: [`KMemCache`] represents a cache that is never
//!   destroyed, typically one created by C code at kernel boot time. These
//!   have `'static` lifetime and produce [`StaticSheaf`] instances.
//! - **Dynamic caches**: [`KMemCacheHandle`] owns a cache created through
//!   this abstraction. These are reference-counted, destroyed when the last
//!   reference is dropped, and produce [`DynamicSheaf`] instances.
//!
//! Both modes use the same core types:
//!
//! - [`Sheaf`]: A pre-filled container of objects from a specific cache.
//! - [`SBox`]: An owned allocation from a sheaf, similar to a `Box`.
//!
//! # Example
//!
//! Using a dynamically created cache:
//!
//! ```
//! use kernel::c_str;
//! use kernel::alloc::sheaf::{KMemCacheHandle, KMemCacheInit, Sheaf, SBox};
//! use kernel::prelude::*;
//!
//! struct MyObject {
//!     value: u32,
//! }
//!
//! impl KMemCacheInit<MyObject> for MyObject {
//!     fn init() -> impl Init<MyObject> {
//!         init!(MyObject { value: 0 })
//!     }
//! }
//!
//! // Create a cache with a sheaf capacity of at least 16 objects.
//! let cache = KMemCacheHandle::<MyObject>::new(c_str!("my_cache"), 16)?;
//!
//! // Pre-fill a sheaf with 8 objects.
//! let mut sheaf = cache.as_arc_borrow().sheaf(8, GFP_KERNEL)?;
//!
//! // Allocations from the sheaf are guaranteed to succeed until empty.
//! let obj = sheaf.alloc().unwrap();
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

use crate::{
    sync::{
        Arc,
        ArcBorrow, //
    },
    types::Opaque, //
};

/// A slab cache with sheaf support.
///
/// This type is a transparent wrapper around a kernel `kmem_cache`. It can be
/// used with caches created either by C code or via [`KMemCacheHandle`].
///
/// When a reference to this type has `'static` lifetime (i.e., `&'static
/// KMemCache<T>`), it represents a cache that is never destroyed, typically
/// one created by C code at boot time. Such references produce
/// [`StaticSheaf`] instances via [`sheaf`].
///
/// [`sheaf`]: KMemCache::sheaf
///
/// # Type parameter
///
/// - `T`: The type of objects managed by this cache. Must implement
///   [`KMemCacheInit`] to provide initialization logic for allocations.
#[repr(transparent)]
pub struct KMemCache<T: KMemCacheInit<T>> {
    inner: Opaque<bindings::kmem_cache>,
    _p: PhantomData<T>,
}

// SAFETY: The C `kmem_cache` is internally synchronized and has no thread
// affinity, so a `KMemCache<T>` may be sent to another thread if the objects
// it manages can.
unsafe impl<T: KMemCacheInit<T> + Send> Send for KMemCache<T> {}

// SAFETY: All operations available through `&KMemCache<T>` (creating sheaves
// and allocating objects) are internally synchronized by the C side, so the
// cache may be used from multiple threads concurrently if the objects it
// manages can be sent between threads.
unsafe impl<T: KMemCacheInit<T> + Send> Sync for KMemCache<T> {}

impl<T: KMemCacheInit<T>> KMemCache<T> {
    /// Creates a pre-filled sheaf from this cache.
    ///
    /// Allocates a sheaf and pre-fills it with `size` objects. Once created,
    /// allocations from the sheaf via [`Sheaf::alloc`] are guaranteed to
    /// succeed until the sheaf is depleted.
    ///
    /// # Arguments
    ///
    /// - `size`: The number of objects to pre-allocate. Must not be zero. If
    ///   `size` exceeds the sheaf capacity of the cache, an "oversize" sheaf
    ///   is allocated. Oversize sheaves are slower to create, and they are
    ///   flushed and freed rather than cached for reuse when returned.
    /// - `gfp`: Allocation flags controlling how memory is obtained. Use
    ///   [`GFP_KERNEL`] for normal allocations that may sleep, or
    ///   [`GFP_NOWAIT`] for non-blocking allocations.
    ///
    /// # Errors
    ///
    /// Returns [`ENOMEM`] if the sheaf or its objects could not be allocated,
    /// or if `size` is zero.
    #[inline]
    pub fn sheaf(
        &'static self,
        size: usize,
        gfp: kernel::alloc::Flags,
    ) -> Result<Sheaf<'static, T, Static>> {
        // SAFETY: `self.as_raw()` returns a valid cache pointer, and `size`
        // has been validated to fit in a `c_uint`.
        let ptr = unsafe {
            bindings::kmem_cache_prefill_sheaf(self.inner.get(), gfp.as_raw(), size.try_into()?)
        };

        // INVARIANT: `ptr` was returned by `kmem_cache_prefill_sheaf` and is
        // non-null (checked below). `cache` is the cache from which this sheaf
        // was created, and it is a `CacheRef::Static` as required for a
        // `Sheaf` of `Static` mode. `dropped` is false since the sheaf has not
        // been returned.
        Ok(Sheaf {
            sheaf: NonNull::new(ptr).ok_or(ENOMEM)?,
            cache: CacheRef::from_static(self),
            dropped: false,
            _p: PhantomData,
        })
    }

    #[inline]
    fn as_raw(&self) -> *mut bindings::kmem_cache {
        self.inner.get()
    }

    /// Creates a reference to a [`KMemCache`] from a raw pointer.
    ///
    /// This is useful for wrapping a C-initialized static `kmem_cache`, such as
    /// the global `radix_tree_node_cachep` used by XArrays.
    ///
    /// # Safety
    ///
    /// - `ptr` must be a valid pointer to a `kmem_cache` that was created for
    ///   objects of type `T`.
    /// - The cache must remain valid for the lifetime `'a`.
    /// - The caller must ensure that the cache was configured appropriately for
    ///   the type `T`, including proper size and alignment.
    #[inline]
    pub unsafe fn from_raw<'a>(ptr: *mut bindings::kmem_cache) -> &'a Self {
        // SAFETY: The caller guarantees that `ptr` is a valid pointer to a
        // `kmem_cache` created for objects of type `T`, that it remains valid
        // for lifetime `'a`, and that the cache is properly configured for `T`.
        unsafe { &*ptr.cast::<Self>() }
    }
}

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
/// Dropping the last reference to a `KMemCacheHandle` destroys the cache via
/// `kmem_cache_destroy`, which may sleep. [`SBox`] instances allocated from
/// the handle each hold a reference, so the last reference may be dropped
/// when an [`SBox`] is dropped. The last reference must not be dropped from a
/// context where sleeping is not allowed.
///
/// A [`Sheaf`] created from the handle also holds a reference, but dropping
/// a [`Sheaf`] never drops the last one. See the `# Lifecycle` section of
/// [`Sheaf`].
///
/// # Invariants
///
/// - `cache` is a valid pointer to a `kmem_cache` created with
///   `__kmem_cache_create_args`.
/// - The cache is valid for the lifetime of this struct.
#[repr(transparent)]
pub struct KMemCacheHandle<T: KMemCacheInit<T>> {
    cache: NonNull<KMemCache<T>>,
}

// SAFETY: `KMemCacheHandle<T>` owns a `kmem_cache`, which is internally
// synchronized and has no thread affinity. The cache may be destroyed from a
// thread other than the one that created it.
unsafe impl<T: KMemCacheInit<T> + Send> Send for KMemCacheHandle<T> {}

// SAFETY: All operations available through `&KMemCacheHandle<T>` are
// internally synchronized by the C side, so the cache may be used from
// multiple threads concurrently if the objects it manages can be sent between
// threads.
unsafe impl<T: KMemCacheInit<T> + Send> Sync for KMemCacheHandle<T> {}

impl<T: KMemCacheInit<T>> KMemCacheHandle<T> {
    /// Creates a new slab cache with sheaf support.
    ///
    /// Creates a kernel slab cache for objects of type `T` with at least the
    /// specified sheaf capacity. The cache uses the provided `name` for
    /// identification in `/sys/kernel/slab/` and debugging output.
    ///
    /// # Arguments
    ///
    /// - `name`: A string identifying the cache. This name appears in sysfs and
    ///   debugging output.
    /// - `sheaf_capacity`: The minimum number of objects a regular sheaf from
    ///   this cache can hold. The allocator calculates a capacity based on the
    ///   object size and uses the larger of the two, so a value of zero
    ///   selects the calculated capacity. Set this to the largest `size` that
    ///   is expected to be passed to [`sheaf`](Self::sheaf) to avoid oversize
    ///   sheaves. The value is ignored when `CONFIG_SLUB_TINY` is enabled or
    ///   when slab debugging (`slab_debug`) is enabled for the cache.
    ///
    /// # Errors
    ///
    /// Returns an error if:
    ///
    /// - The cache could not be created due to memory pressure.
    /// - The size of `T` cannot be represented as a `c_uint`.
    pub fn new(name: &CStr, sheaf_capacity: u32) -> Result<Arc<Self>>
    where
        T: KMemCacheInit<T>,
    {
        let flags = 0;
        let mut args: bindings::kmem_cache_args = pin_init::zeroed();
        args.sheaf_capacity = sheaf_capacity;

        // With an alignment of zero, the slab allocator only guarantees
        // `ARCH_SLAB_MINALIGN`, which may be smaller than the alignment of `T`.
        args.align = core::mem::align_of::<T>().try_into()?;

        // NOTE: We are not initializing at object allocation time, because
        // there is no matching teardown function on the C side machinery.
        args.ctor = None;

        // SAFETY: `name` is a valid C string, `args` is properly initialized,
        // and the size of `T` has been validated to fit in a `c_uint`.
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
                cache: NonNull::new(ptr.cast()).ok_or(ENOMEM)?,
            },
            GFP_KERNEL,
        )?)
    }

    /// Creates a pre-filled sheaf from this cache.
    ///
    /// Allocates a sheaf and pre-fills it with `size` objects. Once created,
    /// allocations from the sheaf via [`Sheaf::alloc`] are guaranteed to
    /// succeed until the sheaf is depleted.
    ///
    /// # Arguments
    ///
    /// - `size`: The number of objects to pre-allocate. Must not be zero. If
    ///   `size` exceeds the sheaf capacity of the cache, an "oversize" sheaf
    ///   is allocated. Oversize sheaves are slower to create, and they are
    ///   flushed and freed rather than cached for reuse when returned.
    /// - `gfp`: Allocation flags controlling how memory is obtained. Use
    ///   [`GFP_KERNEL`] for normal allocations that may sleep, or
    ///   [`GFP_NOWAIT`] for non-blocking allocations.
    ///
    /// # Errors
    ///
    /// Returns [`ENOMEM`] if the sheaf or its objects could not be allocated,
    /// or if `size` is zero.
    #[inline]
    pub fn sheaf<'a>(
        self: ArcBorrow<'a, Self>,
        size: usize,
        gfp: kernel::alloc::Flags,
    ) -> Result<Sheaf<'a, T, Dynamic>> {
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
            cache: CacheRef::Arc(self.into()),
            dropped: false,
            _p: PhantomData,
        })
    }

    #[inline]
    fn as_raw(&self) -> *mut bindings::kmem_cache {
        self.cache.as_ptr().cast()
    }
}

impl<T: KMemCacheInit<T>> Drop for KMemCacheHandle<T> {
    #[inline]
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
/// This trait provides the initialization logic for objects allocated from a
/// [`KMemCache`]. The initializer is called when objects are allocated from a
/// sheaf via [`Sheaf::alloc`].
///
/// # Implementation
///
/// Implementors must provide [`init`](KMemCacheInit::init), which returns an
/// infallible initializer for the type.
///
/// # Example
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
/// impl KMemCacheInit<MyData> for MyData {
///     fn init() -> impl Init<MyData> {
///         init!(MyData {
///             counter: 0,
///             name: [0; 16],
///         })
///     }
/// }
/// ```
pub trait KMemCacheInit<T> {
    /// Returns an initializer for creating new objects of type `T`.
    ///
    /// The initializer is applied to newly allocated objects when they are allocated from a sheaf
    /// via [`Sheaf::alloc`]. The initializer should set all fields to their default or initial
    /// values.
    fn init() -> impl Init<T, Infallible>;
}

/// Marker type for sheaves from static caches.
///
/// Used as a type parameter for [`Sheaf`] to indicate the sheaf was created
/// from a `&'static KMemCache<T>`.
pub enum Static {}

/// Marker type for sheaves from dynamic caches.
///
/// Used as a type parameter for [`Sheaf`] to indicate the sheaf was created
/// from a [`KMemCacheHandle`] via [`ArcBorrow`].
pub enum Dynamic {}

/// A sheaf from a static cache.
///
/// This is a [`Sheaf`] backed by a `&'static KMemCache<T>`.
pub type StaticSheaf<'a, T> = Sheaf<'a, T, Static>;

/// A sheaf from a dynamic cache.
///
/// This is a [`Sheaf`] backed by a reference-counted [`KMemCacheHandle`].
pub type DynamicSheaf<'a, T> = Sheaf<'a, T, Dynamic>;

/// A pre-filled container of slab objects.
///
/// A sheaf holds a set of pre-allocated objects from a [`KMemCache`].
/// Allocations from a sheaf are guaranteed to succeed until the sheaf is
/// depleted, making sheaves useful in contexts where allocation failure is
/// not acceptable.
///
/// Sheaves provide faster allocation than direct allocation because they use
/// local locks with preemption disabled rather than atomic operations. Note
/// that each [`SBox`] allocated from a [`DynamicSheaf`] holds a reference to
/// the [`KMemCacheHandle`] the sheaf was created from, to keep the cache
/// alive until the object is freed. [`Sheaf::alloc`] thus increments the
/// reference count of the handle, and dropping the [`SBox`] decrements it.
/// Both are atomic operations on a counter that is shared by all users of the
/// cache.
///
/// This does not apply to a [`StaticSheaf`]. A static cache is never
/// destroyed, so objects allocated from it do not hold a reference and no
/// reference counting takes place.
///
/// # Type parameters
///
/// - `'a`: The lifetime of the cache reference the sheaf was created from.
///   The cache is guaranteed to outlive `'a`.
/// - `T`: The type of objects in this sheaf.
/// - `A`: Either [`Static`] or [`Dynamic`], indicating whether the backing
///   cache is a static reference or a reference-counted handle.
///
/// For convenience, [`StaticSheaf`] and [`DynamicSheaf`] type aliases are
/// provided.
///
/// # Lifecycle
///
/// Sheaves are created via [`KMemCache::sheaf`] or [`KMemCacheHandle::sheaf`]
/// and should be returned to the allocator when no longer needed via
/// [`Sheaf::return_refill`]. If a sheaf is simply dropped, it is returned with
/// `GFP_NOWAIT` flags, which may result in the sheaf being flushed and freed
/// rather than being cached for reuse.
///
/// A sheaf created from a [`KMemCacheHandle`] holds a reference to the
/// handle. Dropping the sheaf never drops the last reference to the handle,
/// and thus never destroys the cache: [`KMemCacheHandle::sheaf`] ties the
/// lifetime `'a` of the sheaf to the [`ArcBorrow`] it is called on, so the
/// reference the [`ArcBorrow`] was created from outlives the sheaf. A sheaf
/// can therefore be dropped in a context where sleeping is not allowed. Note
/// that this does not extend to [`SBox`] instances allocated from the sheaf.
///
/// # Invariants
///
/// - `sheaf` is a valid pointer to a `slab_sheaf` obtained from
///   `kmem_cache_prefill_sheaf`.
/// - `cache` is the cache from which this sheaf was created.
/// - If `A` is [`Static`], `cache` is a `CacheRef::Static`.
/// - `dropped` tracks whether the sheaf has been explicitly returned.
pub struct Sheaf<'a, T: KMemCacheInit<T>, A> {
    sheaf: NonNull<bindings::slab_sheaf>,
    cache: CacheRef<T>,
    dropped: bool,
    _p: PhantomData<(&'a KMemCache<T>, A)>,
}

// SAFETY: A prefilled sheaf is exclusively owned by the caller and has no
// affinity to the CPU or thread that created it: `kmem_cache_alloc_from_sheaf`
// does not touch percpu state, and `kmem_cache_return_sheaf` reattaches the
// sheaf to the CPU that is current at return time. Thus the sheaf may be sent
// to another thread if the objects it manages can.
unsafe impl<T: KMemCacheInit<T> + Send, A> Send for Sheaf<'_, T, A> {}

// NOTE: `Sheaf` is deliberately not `Sync`. The C side mutates sheaf state
// without synchronization, relying on the caller's exclusive ownership. The
// mutable receivers of the methods on `Sheaf` enforce this exclusivity.

impl<'a, T: KMemCacheInit<T>, A> Sheaf<'a, T, A> {
    #[inline]
    fn as_raw(&self) -> *mut bindings::slab_sheaf {
        self.sheaf.as_ptr()
    }

    /// Return the sheaf and try to refill using `flags`.
    ///
    /// If the sheaf cannot simply become the percpu spare sheaf, but there's
    /// space for a full sheaf in the barn, we try to refill the sheaf back to
    /// the cache's sheaf_capacity to avoid handling partially full sheaves.
    ///
    /// If the refill fails because gfp is e.g. GFP_NOWAIT, or the barn is full,
    /// the sheaf is instead flushed and freed.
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

    /// Refills the sheaf to at least the specified size.
    ///
    /// Replenishes the sheaf by preallocating objects until it contains at
    /// least `size` objects. If the sheaf already contains `size` or more
    /// objects, this is a no-op. In practice, the sheaf is refilled to its
    /// full capacity.
    ///
    /// # Arguments
    ///
    /// - `flags`: Allocation flags controlling how memory is obtained.
    /// - `size`: The minimum number of objects the sheaf should contain after
    ///   refilling. If `size` exceeds the cache's `sheaf_capacity`, the sheaf
    ///   may be replaced with a larger one.
    ///
    /// # Errors
    ///
    /// Returns an error if the objects could not be allocated. If refilling
    /// fails, the existing sheaf is left intact.
    #[inline]
    pub fn refill(&mut self, flags: kernel::alloc::Flags, size: usize) -> Result {
        // SAFETY: `self.cache.as_raw()` returns a valid cache pointer and
        // `&raw mut self.sheaf` points to a valid sheaf per the type invariants.
        kernel::error::to_result(unsafe {
            bindings::kmem_cache_refill_sheaf(
                self.cache.as_raw(),
                flags.as_raw(),
                (&raw mut (self.sheaf)).cast(),
                size.try_into()?,
            )
        })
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
    #[inline]
    pub fn alloc(&mut self) -> Option<SBox<T, A>> {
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
        // was allocated. By the type invariant of `Sheaf`, `cache` is a
        // `CacheRef::Static` if `A` is `Static`. The object remains valid
        // until freed in `Drop`.
        Some(SBox {
            ptr,
            cache: self.cache.clone(),
            _p: PhantomData,
        })
    }
}

impl<'a, T: KMemCacheInit<T>, A> Drop for Sheaf<'a, T, A> {
    #[inline]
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

/// Internal reference to a cache, either static or reference-counted.
///
/// # Invariants
///
/// - For `CacheRef::Static`: the `NonNull` points to a valid `KMemCache<T>`
///   with `'static` lifetime, derived from a `&'static KMemCache<T>` reference.
enum CacheRef<T: KMemCacheInit<T>> {
    /// A reference-counted handle to a dynamically created cache.
    Arc(Arc<KMemCacheHandle<T>>),
    /// A pointer to a static lifetime cache.
    Static(NonNull<KMemCache<T>>),
}

impl<T: KMemCacheInit<T>> Clone for CacheRef<T> {
    #[inline]
    fn clone(&self) -> Self {
        match self {
            Self::Arc(arg0) => Self::Arc(arg0.clone()),
            Self::Static(arg0) => Self::Static(*arg0),
        }
    }
}

impl<T: KMemCacheInit<T>> CacheRef<T> {
    /// Creates a `CacheRef::Static` referring to `cache`.
    #[inline]
    fn from_static(cache: &'static KMemCache<T>) -> Self {
        // INVARIANT: The pointer is derived from a `&'static KMemCache<T>`.
        Self::Static(NonNull::from(cache))
    }

    #[inline]
    fn as_raw(&self) -> *mut bindings::kmem_cache {
        match self {
            CacheRef::Arc(handle) => handle.as_raw(),
            // SAFETY: By type invariant, `ptr` points to a valid `KMemCache<T>`
            // with `'static` lifetime.
            CacheRef::Static(ptr) => unsafe { ptr.as_ref() }.as_raw(),
        }
    }
}

/// An owned allocation from a cache sheaf.
///
/// `SBox` is similar to `Box` but is backed by a slab cache allocation obtained
/// through a [`Sheaf`]. It provides owned access to an initialized object and
/// ensures the object is properly freed back to the cache when dropped.
///
/// The contained `T` is initialized when the `SBox` is returned from alloc and
/// dropped when the `SBox` is dropped.
///
/// An `SBox` allocated from a [`KMemCacheHandle`] backed sheaf holds a
/// reference to the handle. Dropping the `SBox` may thus drop the last
/// reference to the handle and destroy the cache, which may sleep. See the
/// `# Context` section of [`KMemCacheHandle`].
///
/// # Type parameters
///
/// - `T`: The type of the contained object.
/// - `A`: Either [`Static`] or [`Dynamic`], the mode of the [`Sheaf`] the
///   object was allocated from.
///
/// # Invariants
///
/// - `ptr` points to a valid, initialized object of type `T`.
/// - `cache` is the cache from which this object was allocated.
/// - If `A` is [`Static`], `cache` is a `CacheRef::Static`.
/// - The object remains valid for the lifetime of the `SBox`.
pub struct SBox<T: KMemCacheInit<T>, A> {
    ptr: NonNull<T>,
    cache: CacheRef<T>,
    _p: PhantomData<A>,
}

// SAFETY: `SBox<T, A>` owns a `T`. Sheaf allocated objects are ordinary slab
// objects that may be freed from any thread, so an `SBox<T, A>` may be sent
// to another thread if `T` can.
unsafe impl<T: KMemCacheInit<T> + Send, A> Send for SBox<T, A> {}

// SAFETY: `SBox<T, A>` has no interior mutability, so sharing `&SBox<T, A>`
// between threads only shares `&T`.
unsafe impl<T: KMemCacheInit<T> + Sync, A> Sync for SBox<T, A> {}

impl<T: KMemCacheInit<T>> SBox<T, Static> {
    /// Consumes the `SBox` and returns the raw pointer to the contained value.
    ///
    /// The caller becomes responsible for freeing the memory. The object is not
    /// dropped and remains initialized. Use [`static_from_ptr`] to reconstruct
    /// an `SBox` from the pointer.
    ///
    /// This method is only available for objects allocated from a static
    /// cache. An object from a [`KMemCacheHandle`] holds a reference to the
    /// handle, which would be leaked.
    ///
    /// [`static_from_ptr`]: SBox::static_from_ptr
    #[inline]
    pub fn into_ptr(self) -> *mut T {
        let ptr = self.ptr.as_ptr();
        // By the type invariant, `cache` is a `CacheRef::Static`, which does
        // not own any resources, so nothing is leaked.
        core::mem::forget(self);
        ptr
    }

    /// Reconstructs an `SBox` from a raw pointer and cache.
    ///
    /// This is intended for use with objects that were previously converted to
    /// raw pointers via [`into_ptr`], typically for passing through C code.
    ///
    /// [`into_ptr`]: SBox::into_ptr
    ///
    /// # Safety
    ///
    /// - `value` must be a valid pointer to an initialized `T` that was
    ///   allocated from `cache`.
    /// - The caller must ensure that no other `SBox` or reference exists for
    ///   `value`.
    #[inline]
    pub unsafe fn static_from_ptr(cache: &'static KMemCache<T>, value: *mut T) -> Self {
        // INVARIANT: The caller guarantees `value` points to a valid,
        // initialized `T` allocated from `cache`. `cache` is a
        // `CacheRef::Static`, as required for `Static` mode.
        Self {
            // SAFETY: By function safety requirements, `value` is not null.
            ptr: unsafe { NonNull::new_unchecked(value) },
            cache: CacheRef::from_static(cache),
            _p: PhantomData,
        }
    }
}

impl<T: KMemCacheInit<T>, A> Deref for SBox<T, A> {
    type Target = T;

    #[inline]
    fn deref(&self) -> &Self::Target {
        // SAFETY: `ptr` is valid and properly aligned per the type invariants.
        unsafe { self.ptr.as_ref() }
    }
}

impl<T: KMemCacheInit<T>, A> DerefMut for SBox<T, A> {
    #[inline]
    fn deref_mut(&mut self) -> &mut Self::Target {
        // SAFETY: `ptr` is valid and properly aligned per the type invariants,
        // and we have exclusive access via `&mut self`.
        unsafe { self.ptr.as_mut() }
    }
}

impl<T: KMemCacheInit<T>, A> Drop for SBox<T, A> {
    #[inline]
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
