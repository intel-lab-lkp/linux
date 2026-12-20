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
//!   counting on top of this for dynamic caches, see [`Sheaf`].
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
//! - [`SBox`]: An owned allocation from a sheaf, similar to a `Box`. A sheaf
//!   hands out allocations as `Pin<SBox<T, A>>`, since an object in a slab
//!   cache does not move.
//!
//! # Object lifecycle
//!
//! The type of the objects of a cache selects when the objects are
//! initialized, with [`KMemCacheInit::Lifecycle`]:
//!
//! - [`InitOnAlloc`]: An object is initialized when it is allocated from a
//!   sheaf, and it is dropped when its [`SBox`] is dropped. A free object in
//!   the cache is uninitialized memory.
//! - [`Constructed`]: The objects in the cache are always initialized. The
//!   cache has a constructor, which the slab allocator runs for each object
//!   when it adds memory to the cache. Allocating an object from a sheaf
//!   does not initialize it. When its [`SBox`] is dropped, the object is
//!   dropped and then initialized again, before it is returned to the cache.
//!
//! # Examples
//!
//! Using a dynamically created cache:
//!
//! ```
//! use kernel::alloc::sheaf::{InitOnAlloc, KMemCacheHandle, KMemCacheInit};
//! use kernel::prelude::*;
//!
//! struct MyObject {
//!     value: u32,
//! }
//!
//! impl KMemCacheInit for MyObject {
//!     type Lifecycle = InitOnAlloc;
//!
//!     fn init() -> impl PinInit<MyObject> {
//!         init!(MyObject { value: 0 })
//!     }
//! }
//!
//! // Create a cache with a sheaf capacity of at least 16 objects.
//! let cache = KMemCacheHandle::<MyObject>::new(c"my_cache", 16)?;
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
//! - [`Sheaf::refill`] takes the lock when it replaces a regular sheaf with
//!   a larger one, as it returns the regular sheaf.
//!
//! Creating, returning and dropping an oversize sheaf do not take the lock,
//! and neither does a refill that keeps the sheaf.
//!
//! Without `PREEMPT_RT`, taking the lock only disables preemption, so an
//! interrupt handler on the same CPU can take the lock while it is held. A
//! caller cannot rely on a sheaf being oversize, as the allocator selects
//! the sheaf capacity of the cache. A sheaf must therefore not be created,
//! refilled, returned or dropped in hard or soft interrupt context.
//!
//! These operations do not sleep when they are called with [`GFP_NOWAIT`],
//! and a sheaf that is dropped is returned with [`GFP_NOWAIT`]. They can thus
//! be called in atomic context outside of interrupt handlers, for instance
//! with a spinlock held or with preemption disabled. Note that dropping an
//! [`SBox`] may drop the last reference to a [`KMemCacheHandle`], which may
//! sleep. See the `# Context` section of [`KMemCacheHandle`].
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
/// used with caches created by C code.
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
///
/// # Invariants
///
/// - `inner` is a valid `kmem_cache`, and the size and alignment of its
///   objects are suitable for `T`.
/// - The cache is not created with `SLAB_TYPESAFE_BY_RCU`. The memory of an
///   object is thus not accessed by others while the object is free, or
///   after it is allocated again.
/// - If the cache has a constructor, an object that is freed through this
///   abstraction is in the constructed state. This is the state in which the
///   users of the cache expect to find an object that they allocate.
/// - If the [lifecycle](KMemCacheInit::Lifecycle) of `T` is [`Constructed`],
///   an object is a valid `T` when it is allocated from the cache.
#[repr(transparent)]
pub struct KMemCache<T: KMemCacheInit> {
    inner: Opaque<bindings::kmem_cache>,
    _p: PhantomData<T>,
}

// SAFETY: The C `kmem_cache` is internally synchronized and has no thread
// affinity, so a `KMemCache<T>` may be sent to another thread if the objects
// it manages can.
unsafe impl<T: KMemCacheInit + Send> Send for KMemCache<T> {}

// SAFETY: All operations available through `&KMemCache<T>` (creating sheaves
// and allocating objects) are internally synchronized by the C side, so the
// cache may be used from multiple threads concurrently if the objects it
// manages can be sent between threads.
unsafe impl<T: KMemCacheInit + Send> Sync for KMemCache<T> {}

impl<T: KMemCacheInit> KMemCache<T> {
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
    pub fn sheaf(&'static self, size: usize, gfp: kernel::alloc::Flags) -> Result<StaticSheaf<T>> {
        // SAFETY: `self.as_raw()` returns a valid cache pointer, and `size`
        // has been validated to fit in a `c_uint`.
        let ptr = unsafe {
            bindings::kmem_cache_prefill_sheaf(self.as_raw(), gfp.as_raw(), size.try_into()?)
        };

        // INVARIANT: `ptr` was returned by `kmem_cache_prefill_sheaf` and is
        // non-null (checked below). `cache` is the cache from which this sheaf
        // was created. `dropped` is false since the sheaf has not been
        // returned.
        Ok(Sheaf {
            sheaf: NonNull::new(ptr).ok_or(ENOMEM)?,
            cache: self,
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
    /// - The cache must not have been created with `SLAB_TYPESAFE_BY_RCU`. RCU
    ///   readers may access an object in such a cache while the object is
    ///   free, and after it is allocated again. This abstraction assumes that
    ///   it has exclusive access to an object from the time the object is
    ///   allocated in [`Sheaf::alloc`] until it is freed when the [`SBox`] is
    ///   dropped.
    /// - If the cache has a constructor, an object must be in the constructed
    ///   state when it is freed. This is the state in which the users of the
    ///   cache expect to find an object that they allocate. The slab
    ///   allocator does not run the constructor each time an object is
    ///   allocated, so each user of the cache has to leave an object in this
    ///   state when it frees the object. Dropping an [`SBox`] drops the `T`
    ///   in place, initializes it again if its
    ///   [lifecycle](KMemCacheInit::Lifecycle) is [`Constructed`], and then
    ///   frees the object. `T` must thus guarantee that the object is in the
    ///   constructed state at that point, no matter how safe code used the
    ///   `T`.
    /// - If the [lifecycle](KMemCacheInit::Lifecycle) of `T` is
    ///   [`Constructed`], an object must be a valid `T` when it is allocated
    ///   from the cache, as [`Sheaf::alloc`] does not initialize it. The
    ///   cache must thus have a constructor that initializes a `T`, and the
    ///   other users of the cache must free an object in a state that is a
    ///   valid `T`.
    #[inline]
    pub unsafe fn from_raw<'a>(ptr: *mut bindings::kmem_cache) -> &'a Self {
        // SAFETY: The caller guarantees that `ptr` is a valid pointer to a
        // `kmem_cache` created for objects of type `T`, that it remains valid
        // for lifetime `'a`, and that the cache is properly configured for `T`.
        //
        // INVARIANT: By the safety requirements of this function, the cache
        // is valid with a suitable object layout for `T`, it is not created
        // with `SLAB_TYPESAFE_BY_RCU`, and if it has a constructor, `T`
        // guarantees that an object is in the constructed state when it is
        // freed. If the lifecycle of `T` is `Constructed`, an object is a
        // valid `T` when it is allocated.
        unsafe { &*ptr.cast::<Self>() }
    }
}

/// A handle that owns a slab cache with sheaf support.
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
///   `__kmem_cache_create_args`. The cache upholds the invariants of
///   [`KMemCache`].
/// - The cache is valid for the lifetime of this struct.
#[repr(transparent)]
pub struct KMemCacheHandle<T: KMemCacheInit> {
    cache: NonNull<KMemCache<T>>,
}

// SAFETY: `KMemCacheHandle<T>` owns a `kmem_cache`, which is internally
// synchronized and has no thread affinity. The cache may be destroyed from a
// thread other than the one that created it.
unsafe impl<T: KMemCacheInit + Send> Send for KMemCacheHandle<T> {}

// SAFETY: All operations available through `&KMemCacheHandle<T>` are
// internally synchronized by the C side, so the cache may be used from
// multiple threads concurrently if the objects it manages can be sent between
// threads.
unsafe impl<T: KMemCacheInit + Send> Sync for KMemCacheHandle<T> {}

impl<T: KMemCacheInit> KMemCacheHandle<T> {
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
    /// If the [lifecycle](KMemCacheInit::Lifecycle) of `T` is
    /// [`Constructed`], the cache is created with a constructor that
    /// initializes the objects with [`KMemCacheInit::init`].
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

        // The lifecycle of `T` decides whether the cache has a constructor.
        // Objects with the `Constructed` lifecycle are initialized by the
        // constructor when the slab allocator adds memory to the cache.
        // Objects with the `InitOnAlloc` lifecycle are initialized in
        // `Sheaf::alloc`, and their cache has no constructor.
        args.ctor = <T::Lifecycle as private::LifecycleOps<T>>::CONSTRUCTOR;

        // SAFETY: `name` is a valid C string. It is `'static`, so the slab
        // allocator can keep a pointer to it. `args` is properly initialized,
        // and the size of `T` is not zero and not larger than
        // `KMALLOC_MAX_SIZE`, as asserted above. If `args.ctor` is set, it is
        // `constructor::<T>`. The slab allocator calls it for each object
        // that it adds to the cache, before the object is allocated for the
        // first time, and KFENCE calls it each time it allocates an object
        // of the cache from its pool. In both cases nothing else accesses
        // the object, and the object has the size and alignment of `T`. An
        // object is only handed out in a pinned `SBox`, and the slab
        // allocator does not move an object or release its memory while it
        // is allocated, so the `T` is not moved, and it is not used after
        // its memory is released. This meets the safety requirements of
        // `constructor`.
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
        // `kmem_cache_destroy` is called in `Drop`. The cache is created with
        // the size and alignment of `T` and without `SLAB_TYPESAFE_BY_RCU`.
        // It has a constructor if and only if the lifecycle of `T` is
        // `Constructed`. In that case:
        // - The constructor initializes each object with `T::init`.
        // - The slab allocator does not modify a free object of a cache that
        //   has a constructor and no custom free pointer offset.
        // - An object is only freed to this cache when an `SBox` is dropped,
        //   which initializes the object with `T::init` again first.
        // An object is thus a valid `T` in the constructed state when it is
        // allocated, and it is in the constructed state when it is freed. The
        // cache thus upholds the invariants of `KMemCache<T>`.
        Ok(Arc::new(
            Self {
                cache: NonNull::new(ptr.cast()).ok_or(ENOMEM)?,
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
            cache: self.into(),
            dropped: false,
            _p: PhantomData,
        })
    }

    #[inline]
    fn as_raw(&self) -> *mut bindings::kmem_cache {
        self.cache.as_ptr().cast()
    }
}

impl<T: KMemCacheInit> Drop for KMemCacheHandle<T> {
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
/// This trait provides the initialization logic for the objects of a
/// [`KMemCache`], and it selects their [`Lifecycle`], which decides when the
/// initializer runs. See [`InitOnAlloc`] and [`Constructed`].
///
/// An object is initialized in place in the memory of the cache, and it is
/// pinned there until it is dropped. The initializer can thus be a pinned
/// initializer, and the object can rely on its address being stable, for
/// instance to contain a self-referential C structure.
///
/// # Implementation
///
/// Implementers must provide [`init`](KMemCacheInit::init), which returns an
/// infallible pinned initializer for the type, and select a
/// [`Lifecycle`](KMemCacheInit::Lifecycle). An [`Init`] is also a
/// [`PinInit`], so types that do not need pinning can return the result of
/// [`init!`].
///
/// # Examples
///
/// ```
/// use kernel::alloc::sheaf::{InitOnAlloc, KMemCacheInit};
/// use kernel::prelude::*;
///
/// struct MyData {
///     counter: u32,
///     name: [u8; 16],
/// }
///
/// impl KMemCacheInit for MyData {
///     type Lifecycle = InitOnAlloc;
///
///     fn init() -> impl PinInit<MyData> {
///         init!(MyData {
///             counter: 0,
///             name: [0; 16],
///         })
///     }
/// }
/// ```
pub trait KMemCacheInit: Sized {
    /// The lifecycle of the objects, [`InitOnAlloc`] or [`Constructed`].
    ///
    /// Use [`InitOnAlloc`] unless the objects have to stay initialized while they are free in
    /// the cache. [`Constructed`] requires that the type implements the unsafe trait
    /// [`ConstructedObject`].
    type Lifecycle: Lifecycle<Self>;

    /// Returns an initializer for creating new objects of this type.
    ///
    /// With the [`InitOnAlloc`] lifecycle, the initializer is applied to an object when it is
    /// allocated from a sheaf via [`Sheaf::alloc`]. With the [`Constructed`] lifecycle, it is
    /// applied each time after an object is dropped. For a cache that is created with
    /// [`KMemCacheHandle::new`], it is also applied when the slab allocator adds the memory of
    /// an object to the cache. The initializer should set all fields to their default or
    /// initial values.
    fn init() -> impl PinInit<Self, Infallible>;
}

/// The lifecycle of the objects of a cache.
///
/// The lifecycle decides when the objects of a cache are initialized with
/// [`KMemCacheInit::init`]. The type of the objects selects it with
/// [`KMemCacheInit::Lifecycle`]. The lifecycle is thus known when the code is
/// compiled.
///
/// This trait is implemented by [`InitOnAlloc`] and [`Constructed`]. It
/// cannot be implemented by other types.
pub trait Lifecycle<T>: private::LifecycleOps<T> {}

/// Lifecycle of objects that are initialized when they are allocated.
///
/// [`Sheaf::alloc`] initializes an object with [`KMemCacheInit::init`], and
/// the object is dropped when its [`SBox`] is dropped. A free object in the
/// cache is uninitialized memory. This is the lifecycle to use for most
/// types.
///
/// A cache that is created with [`KMemCacheHandle::new`] for objects with
/// this lifecycle has no constructor.
pub enum InitOnAlloc {}

impl<T: KMemCacheInit> Lifecycle<T> for InitOnAlloc {}

/// Lifecycle of objects that are always initialized while they are in the
/// cache.
///
/// The cache has a constructor. The slab allocator runs it for each object
/// when it adds memory to the cache, and it does not modify an object while
/// the object is free. The exception is a C cache that is created with a
/// free pointer offset (`freeptr_offset`), where the slab allocator stores
/// its free pointer inside a free object. [`Sheaf::alloc`] hands out an
/// object as it is, without initializing it. When an [`SBox`] is dropped,
/// the object is dropped and then initialized again with
/// [`KMemCacheInit::init`], so that the next user of the object finds it in
/// the constructed state.
///
/// A cache that is created with [`KMemCacheHandle::new`] for objects with
/// this lifecycle has a constructor that runs [`KMemCacheInit::init`]. A
/// cache that is created by C code needs a constructor of its own, see
/// [`KMemCache::from_raw`].
///
/// Use this lifecycle for the objects of a C cache that has a constructor, or
/// to keep the initialization of an object out of [`Sheaf::alloc`]. Note
/// that:
///
/// - The initializer runs each time an object is freed. For a cache that is
///   created with [`KMemCacheHandle::new`], it also runs once for each object
///   when memory is added to the cache.
/// - The slab allocator has no destructor. It releases the memory of free
///   objects without dropping them. The type has to implement the unsafe
///   trait [`ConstructedObject`] to assert that this is fine.
/// - A cache with a constructor is not merged with other caches, and by
///   default the slab allocator stores its free pointer outside of the
///   objects, which can make each object larger.
///
/// # Examples
///
/// ```
/// use kernel::alloc::sheaf::{
///     Constructed,
///     ConstructedObject,
///     KMemCacheHandle,
///     KMemCacheInit, //
/// };
/// use kernel::prelude::*;
///
/// struct Counter {
///     value: u32,
/// }
///
/// // SAFETY: A `Counter` owns no resources and nothing refers to it, so it
/// // can be freed without being dropped. The initializer does not sleep.
/// unsafe impl ConstructedObject for Counter {}
///
/// impl KMemCacheInit for Counter {
///     type Lifecycle = Constructed;
///
///     fn init() -> impl PinInit<Counter> {
///         init!(Counter { value: 7 })
///     }
/// }
///
/// let cache = KMemCacheHandle::<Counter>::new(c"counter_cache", 0)?;
/// let mut sheaf = cache.as_arc_borrow().sheaf(2, GFP_KERNEL)?;
///
/// // The constructor of the cache has initialized the object.
/// let mut counter = sheaf.alloc().ok_or(ENOMEM)?;
/// assert_eq!(counter.value, 7);
///
/// // The object is initialized again when it is dropped, so the change
/// // below is not visible to the next user of the object.
/// counter.value = 99;
/// drop(counter);
///
/// let counter = sheaf.alloc().ok_or(ENOMEM)?;
/// assert_eq!(counter.value, 7);
/// drop(counter);
///
/// sheaf.return_refill(GFP_KERNEL);
/// # Ok::<(), Error>(())
/// ```
pub enum Constructed {}

impl<T: KMemCacheInit + ConstructedObject> Lifecycle<T> for Constructed {}

/// Types whose objects can have the [`Constructed`] lifecycle.
///
/// An object with the [`Constructed`] lifecycle is initialized in one context
/// and may be allocated in another, so the type has to be [`Send`].
///
/// # Safety
///
/// - A value in the state that [`KMemCacheInit::init`] leaves it in must be
///   safe to free without dropping it, although the value is pinned. The slab
///   allocator releases the memory of the free objects of a cache without
///   running a destructor, for instance when the cache is destroyed.
/// - [`KMemCacheInit::init`] must not sleep. It runs when an [`SBox`] is
///   dropped. For a cache that is created with [`KMemCacheHandle::new`], it
///   also runs when the slab allocator adds memory to the cache, which can
///   happen when a sheaf is created, refilled, returned or dropped, and in
///   [`Sheaf::alloc`] for an allocation that KFENCE samples.
pub unsafe trait ConstructedObject: Send {}

/// The type of the constructor of a C `kmem_cache`.
type RawConstructor = unsafe extern "C" fn(*mut c_void);

/// The constructor of a cache that is created through this abstraction for
/// objects with the [`Constructed`] lifecycle.
///
/// # Safety
///
/// - `object` must point to memory with the size and alignment of `T` that
///   nothing else accesses.
/// - The memory must be an object of a slab cache. The `T` that this function
///   initializes must not be moved, and it must not be used as a `T` after
///   the memory of the object is released. The memory of an object in a slab
///   is released when the slab is freed to the page allocator, and the memory
///   of an object from the KFENCE pool when the object is freed.
unsafe extern "C" fn constructor<T: KMemCacheInit + ConstructedObject>(object: *mut c_void) {
    // SAFETY: By the safety requirements of this function, `object` points to
    // uninitialized memory for a `T`, and the `T` does not move. The `T` is
    // either dropped in `SBox::drop`, after it is allocated, or its memory is
    // released by the slab allocator without dropping it. The safety
    // requirements of `ConstructedObject` allow this for a `T` in the state
    // that `T::init` leaves it in.
    unsafe { pin_init::raw_init(object.cast::<T>(), T::init()) };
}

mod private {
    pub trait Sealed {}

    impl Sealed for super::Static {}
    impl Sealed for super::Dynamic {}

    /// The operations of a `Lifecycle`.
    ///
    /// `Lifecycle` has this trait as a supertrait. The trait cannot be named
    /// outside of the `sheaf` module, which seals `Lifecycle` and keeps the
    /// operations private. The trait is generic over the type of the objects,
    /// so that the bounds on the implementations below cannot be bypassed by
    /// implementing `Lifecycle<T>` for a local type `T`.
    pub trait LifecycleOps<T> {
        /// The constructor that a cache is created with in
        /// `KMemCacheHandle::new`.
        const CONSTRUCTOR: Option<super::RawConstructor>;

        /// Makes an object that was allocated from a cache a valid `T`.
        ///
        /// # Safety
        ///
        /// - `object` must point to an object that was just allocated from a
        ///   cache that upholds the invariants of `KMemCache<T>`, and nothing
        ///   else may access the object.
        /// - The `T` must not be moved, and it must be passed to `on_free`
        ///   before the object is freed.
        unsafe fn on_alloc(object: *mut T);

        /// Drops the `T` in an object and prepares the object for being
        /// freed to its cache.
        ///
        /// # Safety
        ///
        /// - `object` must point to a valid `T` in an object of a cache that
        ///   upholds the invariants of `KMemCache<T>`, and nothing else may
        ///   access the object.
        /// - The `T` must not have been moved since it was initialized.
        /// - The caller must free the object to its cache after the call,
        ///   without using it as a `T`.
        unsafe fn on_free(object: *mut T);
    }

    impl<T: super::KMemCacheInit> LifecycleOps<T> for super::InitOnAlloc {
        const CONSTRUCTOR: Option<super::RawConstructor> = None;

        #[inline]
        unsafe fn on_alloc(object: *mut T) {
            // SAFETY: By the safety requirements of this function, `object`
            // points to memory for a `T` that nothing else accesses, and the
            // `T` does not move until it is dropped in `on_free`. The memory
            // does not hold a `T` that has to be dropped, as an object with
            // this lifecycle is dropped before it is freed.
            unsafe { pin_init::raw_init(object, T::init()) };
        }

        #[inline]
        unsafe fn on_free(object: *mut T) {
            // SAFETY: By the safety requirements of this function, `object`
            // points to a valid `T` that nothing else accesses, and the `T`
            // is not used again.
            unsafe { core::ptr::drop_in_place(object) };
        }
    }

    impl<T> LifecycleOps<T> for super::Constructed
    where
        T: super::KMemCacheInit + super::ConstructedObject,
    {
        const CONSTRUCTOR: Option<super::RawConstructor> = Some(super::constructor::<T>);

        #[inline]
        unsafe fn on_alloc(_object: *mut T) {
            // The object is a valid `T` already, by the invariants of
            // `KMemCache<T>` for objects with this lifecycle.
        }

        #[inline]
        unsafe fn on_free(object: *mut T) {
            // SAFETY: By the safety requirements of this function, `object`
            // points to a valid `T` that nothing else accesses, and the `T`
            // is not used again.
            unsafe { core::ptr::drop_in_place(object) };

            // SAFETY: `object` points to memory for a `T` that nothing else
            // accesses, and that is uninitialized after the drop above. The
            // new `T` does not move, as it stays in its slab object. It is
            // either dropped in a later call of this function, after it is
            // allocated again, or its memory is released by the slab
            // allocator without dropping it. The safety requirements of
            // `ConstructedObject` allow this for a `T` in the state that
            // `T::init` leaves it in.
            unsafe { pin_init::raw_init(object, T::init()) };
        }
    }
}

/// The mode of a cache, static or dynamic.
///
/// The mode is a type parameter of [`Sheaf`] and [`SBox`]. It selects the
/// type of the reference that a sheaf and an allocation hold to the cache
/// they belong to. The mode is thus known when the code is compiled, and no
/// code for dynamic caches is generated for users of static caches.
///
/// This trait is implemented by [`Static`] and [`Dynamic`]. It cannot be
/// implemented by other types.
pub trait CacheMode<T: KMemCacheInit>: private::Sealed {
    /// The reference to the cache that is held by a [`Sheaf`] and by an
    /// [`SBox`] of this mode.
    type CacheRef: Clone;

    /// Returns a pointer to the C cache that `cache` refers to.
    ///
    /// [`Sheaf`] and [`SBox`] use this function to pass the cache to the slab
    /// allocator. It is not meant to be used outside of this module.
    fn as_raw(cache: &Self::CacheRef) -> *mut bindings::kmem_cache;
}

/// Marker type for sheaves from static caches.
///
/// Used as a type parameter for [`Sheaf`] to indicate the sheaf was created
/// from a `&'static KMemCache<T>`.
pub enum Static {}

impl<T: KMemCacheInit + 'static> CacheMode<T> for Static {
    /// A static cache is never destroyed, so a plain reference is enough.
    type CacheRef = &'static KMemCache<T>;

    #[inline]
    fn as_raw(cache: &Self::CacheRef) -> *mut bindings::kmem_cache {
        KMemCache::as_raw(cache)
    }
}

/// Marker type for sheaves from dynamic caches.
///
/// Used as a type parameter for [`Sheaf`] to indicate the sheaf was created
/// from a [`KMemCacheHandle`] via [`ArcBorrow`].
pub enum Dynamic {}

impl<T: KMemCacheInit> CacheMode<T> for Dynamic {
    /// A dynamic cache is destroyed when the last reference to its handle is
    /// dropped, so sheaves and allocations each hold a reference.
    type CacheRef = Arc<KMemCacheHandle<T>>;

    #[inline]
    fn as_raw(cache: &Self::CacheRef) -> *mut bindings::kmem_cache {
        KMemCacheHandle::as_raw(cache)
    }
}

/// A sheaf from a static cache.
///
/// This is a [`Sheaf`] backed by a `&'static KMemCache<T>`. A static cache is
/// never destroyed, so the lifetime of the sheaf is `'static` and the alias
/// has no lifetime parameter.
pub type StaticSheaf<T> = Sheaf<'static, T, Static>;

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
/// Allocating from a sheaf is cheap. A sheaf is owned by its user, so
/// [`Sheaf::alloc`] takes an object from the array of the sheaf without
/// taking the per-CPU lock of the cache, whereas an allocation directly from
/// the cache takes that lock. Note that each [`SBox`] allocated from a
/// [`DynamicSheaf`] holds a reference to the [`KMemCacheHandle`] the sheaf
/// was created from, to keep the cache alive until the object is freed.
/// [`Sheaf::alloc`] thus increments the reference count of the handle, and
/// dropping the [`SBox`] decrements it. Both are atomic operations on a
/// counter that is shared by all users of the cache.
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
/// - `A`: The [`CacheMode`], either [`Static`] or [`Dynamic`], indicating
///   whether the backing cache is a static reference or a reference-counted
///   handle.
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
/// Interrupt context is an exception. A sheaf must not be created, refilled,
/// returned or dropped there, see the `# Context` section of the
/// [module documentation](self).
///
/// # Invariants
///
/// - `sheaf` is a valid pointer to a `slab_sheaf` obtained from
///   `kmem_cache_prefill_sheaf`.
/// - `cache` refers to the cache from which this sheaf was created.
/// - `dropped` tracks whether the sheaf has been explicitly returned.
pub struct Sheaf<'a, T: KMemCacheInit, A: CacheMode<T>> {
    sheaf: NonNull<bindings::slab_sheaf>,
    cache: A::CacheRef,
    dropped: bool,
    _p: PhantomData<&'a KMemCache<T>>,
}

// SAFETY: A prefilled sheaf is exclusively owned by the caller and has no
// affinity to the CPU or thread that created it: `kmem_cache_alloc_from_sheaf`
// does not touch percpu state, and `kmem_cache_return_sheaf` reattaches the
// sheaf to the CPU that is current at return time. Thus the sheaf may be sent
// to another thread if the objects it manages can.
unsafe impl<T: KMemCacheInit + Send, A: CacheMode<T>> Send for Sheaf<'_, T, A> {}

// NOTE: `Sheaf` is deliberately not `Sync`. The C side mutates sheaf state
// without synchronization, relying on the caller's exclusive ownership. The
// mutable receivers of the methods on `Sheaf` enforce this exclusivity.

impl<'a, T: KMemCacheInit, A: CacheMode<T>> Sheaf<'a, T, A> {
    #[inline]
    fn as_raw(&self) -> *mut bindings::slab_sheaf {
        self.sheaf.as_ptr()
    }

    #[inline]
    fn cache_raw(&self) -> *mut bindings::kmem_cache {
        A::as_raw(&self.cache)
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
        // SAFETY: `self.cache_raw()` and `self.as_raw()` return valid
        // pointers to the cache and sheaf respectively.
        unsafe {
            bindings::kmem_cache_return_sheaf(self.cache_raw(), flags.as_raw(), self.as_raw())
        };
        drop(self);
    }

    /// Refills the sheaf to at least the specified size.
    ///
    /// Replenishes the sheaf by preallocating objects until it contains at
    /// least `size` objects. If the sheaf already contains `size` or more
    /// objects, this is a no-op. In practice, the sheaf is refilled to its
    /// full capacity. If `size` exceeds the cache's `sheaf_capacity`, the
    /// sheaf may be replaced with a larger one.
    ///
    /// The allocation flags `flags` control how memory is obtained.
    ///
    /// This function must not be called in interrupt context. See the
    /// `# Context` section of the [module documentation](self).
    ///
    /// # Errors
    ///
    /// Returns [`ENOMEM`] if the objects could not be allocated. The sheaf is
    /// then not replaced, but some objects may have been added to it. Returns
    /// [`EINVAL`] if `size` does not fit in a `u32`.
    #[inline]
    pub fn refill(&mut self, size: usize, flags: kernel::alloc::Flags) -> Result {
        // SAFETY: `self.cache_raw()` returns a valid cache pointer, and
        // `&raw mut self.sheaf` points to a pointer to a valid sheaf per the
        // type invariants.
        //
        // INVARIANT: `kmem_cache_refill_sheaf` leaves `self.sheaf` as it is,
        // or it returns the old sheaf to the cache and stores a pointer to a
        // new sheaf of the same cache in `self.sheaf`. The new pointer is not
        // null, and the new sheaf is obtained from `kmem_cache_prefill_sheaf`.
        // The sheaf is not replaced when the function fails.
        kernel::error::to_result(unsafe {
            bindings::kmem_cache_refill_sheaf(
                self.cache_raw(),
                flags.as_raw(),
                (&raw mut (self.sheaf)).cast(),
                size.try_into()?,
            )
        })
    }

    /// Allocates an object from the sheaf.
    ///
    /// Returns a new pinned [`SBox`] containing an initialized object, or
    /// [`None`] if the sheaf is depleted. Allocations are guaranteed to
    /// succeed as long as the sheaf contains pre-allocated objects.
    ///
    /// The `gfp` flags passed to `kmem_cache_alloc_from_sheaf` are set to zero,
    /// meaning no additional flags like `__GFP_ZERO` or `__GFP_ACCOUNT` are
    /// applied.
    ///
    /// If the [lifecycle](KMemCacheInit::Lifecycle) of `T` is
    /// [`InitOnAlloc`], the returned `T` is initialized as part of this
    /// function. If it is [`Constructed`], the `T` is initialized already,
    /// and this function does not initialize it again.
    #[inline]
    pub fn alloc(&mut self) -> Option<Pin<SBox<T, A>>> {
        // SAFETY: `self.cache_raw()` and `self.as_raw()` return valid
        // pointers. The function returns NULL when the sheaf is empty.
        let ptr =
            unsafe { bindings::kmem_cache_alloc_from_sheaf(self.cache_raw(), 0, self.as_raw()) };

        let ptr = NonNull::new(ptr.cast::<T>())?;

        // SAFETY:
        // - `ptr` points to an object that was just returned by the cache,
        //   which upholds the invariants of `KMemCache<T>`. By these
        //   invariants, the cache is not created with
        //   `SLAB_TYPESAFE_BY_RCU`, so nothing else accesses this memory.
        // - The object does not move until it is dropped. It stays in the
        //   slab object that `ptr` points to, and it is only accessible
        //   through the pinned `SBox` returned below, which passes it to
        //   `on_free` when it is dropped.
        unsafe { <T::Lifecycle as private::LifecycleOps<T>>::on_alloc(ptr.as_ptr()) };

        // INVARIANT: `ptr` was returned by `kmem_cache_alloc_from_sheaf`
        // and points to a valid `T` after the call above. `cache` is the
        // cache from which this object was allocated. The object remains
        // valid until freed in `Drop`.
        let object = SBox {
            ptr,
            cache: self.cache.clone(),
        };

        // SAFETY: The object is stored in a slab object, not in the `SBox`
        // itself, so moving the `SBox` does not move the object. `SBox` never
        // moves the object out of the slab object, and drops it in place
        // before the memory is freed.
        Some(unsafe { Pin::new_unchecked(object) })
    }
}

impl<'a, T: KMemCacheInit, A: CacheMode<T>> Drop for Sheaf<'a, T, A> {
    #[inline]
    fn drop(&mut self) {
        if !self.dropped {
            // SAFETY: `self.cache_raw()` and `self.as_raw()` return valid
            // pointers. Using `GFP_NOWAIT` because the drop may occur in a
            // context where sleeping is not permitted.
            unsafe {
                bindings::kmem_cache_return_sheaf(
                    self.cache_raw(),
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
/// [`Sheaf::alloc`] and dropped when the `SBox` is dropped. If the
/// [lifecycle](KMemCacheInit::Lifecycle) of `T` is [`Constructed`], the `T`
/// is initialized before it is allocated, and its slab object is initialized
/// again after the `T` is dropped.
///
/// The object is initialized in place in its slab object, and it stays there
/// until it is dropped. [`Sheaf::alloc`] thus returns a `Pin<SBox<T, A>>`, and
/// `T` can rely on the pinning guarantees. Mutable access to the object is
/// through `Pin<&mut T>`, unless `T` is [`Unpin`].
///
/// An `SBox` allocated from a [`KMemCacheHandle`] backed sheaf holds a
/// reference to the handle. Dropping the `SBox` may thus drop the last
/// reference to the handle and destroy the cache, which may sleep. See the
/// `# Context` section of [`KMemCacheHandle`].
///
/// # Type parameters
///
/// - `T`: The type of the contained object.
/// - `A`: The [`CacheMode`], either [`Static`] or [`Dynamic`], of the
///   [`Sheaf`] the object was allocated from.
///
/// # Invariants
///
/// - `ptr` points to a valid, initialized object of type `T`.
/// - `cache` refers to the cache from which this object was allocated.
/// - The object remains valid for the lifetime of the `SBox`.
pub struct SBox<T: KMemCacheInit, A: CacheMode<T>> {
    ptr: NonNull<T>,
    cache: A::CacheRef,
}

// SAFETY: `SBox<T, A>` owns a `T`. Sheaf allocated objects are ordinary slab
// objects that may be freed from any thread, so an `SBox<T, A>` may be sent
// to another thread if `T` can.
unsafe impl<T: KMemCacheInit + Send, A: CacheMode<T>> Send for SBox<T, A> {}

// SAFETY: `SBox<T, A>` has no interior mutability, so sharing `&SBox<T, A>`
// between threads only shares `&T`.
unsafe impl<T: KMemCacheInit + Sync, A: CacheMode<T>> Sync for SBox<T, A> {}

impl<T: KMemCacheInit + 'static> SBox<T, Static> {
    /// Consumes the `SBox` and returns the raw pointer to the contained value.
    ///
    /// The caller becomes responsible for freeing the memory. The object is not
    /// dropped and remains initialized and pinned. Use [`from_raw`] to
    /// reconstruct an `SBox` from the pointer.
    ///
    /// This is an associated function, so that it does not shadow a method
    /// of `T`. Call it as `SBox::into_raw(this)`.
    ///
    /// This function is only available for objects allocated from a static
    /// cache. An object from a [`KMemCacheHandle`] holds a reference to the
    /// handle, which would be leaked.
    ///
    /// [`from_raw`]: SBox::from_raw
    #[inline]
    pub fn into_raw(this: Pin<Self>) -> *mut T {
        // SAFETY: The object is not moved. Only the pointer to it is read
        // from the `SBox` below.
        let this = unsafe { Pin::into_inner_unchecked(this) };
        let ptr = this.ptr.as_ptr();
        // The reference to the cache is a `&'static KMemCache<T>`, which does
        // not own any resources, so nothing is leaked.
        core::mem::forget(this);
        ptr
    }

    /// Reconstructs a pinned `SBox` from a raw pointer and cache.
    ///
    /// This is intended for use with objects that were previously converted to
    /// raw pointers via [`into_raw`], typically for passing through C code.
    ///
    /// [`into_raw`]: SBox::into_raw
    ///
    /// # Safety
    ///
    /// - `value` must be a valid pointer to an initialized `T` that was
    ///   allocated from `cache`.
    /// - The caller must ensure that no other `SBox` or reference exists for
    ///   `value`.
    /// - The pinning guarantees of the object must have been upheld since it
    ///   was allocated. In particular, the object must not have been moved.
    #[inline]
    pub unsafe fn from_raw(cache: &'static KMemCache<T>, value: *mut T) -> Pin<Self> {
        // INVARIANT: The caller guarantees `value` points to a valid,
        // initialized `T` allocated from `cache`.
        let object = Self {
            // SAFETY: By function safety requirements, `value` is not null.
            ptr: unsafe { NonNull::new_unchecked(value) },
            cache,
        };

        // SAFETY: The object is stored in a slab object, not in the `SBox`
        // itself, so moving the `SBox` does not move the object. `SBox` never
        // moves the object out of the slab object, and drops it in place
        // before the memory is freed. By the function safety requirements,
        // the object was not moved before either.
        unsafe { Pin::new_unchecked(object) }
    }
}

impl<T: KMemCacheInit, A: CacheMode<T>> Deref for SBox<T, A> {
    type Target = T;

    #[inline]
    fn deref(&self) -> &Self::Target {
        // SAFETY: `ptr` is valid and properly aligned per the type invariants.
        unsafe { self.ptr.as_ref() }
    }
}

impl<T: KMemCacheInit, A: CacheMode<T>> DerefMut for SBox<T, A> {
    #[inline]
    fn deref_mut(&mut self) -> &mut Self::Target {
        // SAFETY: `ptr` is valid and properly aligned per the type invariants,
        // and we have exclusive access via `&mut self`.
        unsafe { self.ptr.as_mut() }
    }
}

impl<T: KMemCacheInit, A: CacheMode<T>> Drop for SBox<T, A> {
    #[inline]
    fn drop(&mut self) {
        // SAFETY: By the type invariants, `ptr` points to a valid `T` in an
        // object that was allocated from `cache`, and this `SBox` owns it.
        // The `T` was not moved, as an `SBox` is only handed out pinned. The
        // object is freed below and not used again.
        unsafe { <T::Lifecycle as private::LifecycleOps<T>>::on_free(self.ptr.as_ptr()) };

        // SAFETY: `self.ptr` was allocated from `self.cache` via
        // `kmem_cache_alloc_from_sheaf` and is valid. If the cache has a
        // constructor, the object is in the constructed state, by the type
        // invariants of `KMemCache`.
        unsafe {
            bindings::kmem_cache_free(A::as_raw(&self.cache), self.ptr.as_ptr().cast());
        }
    }
}
