// SPDX-License-Identifier: GPL-2.0

//! XArray abstraction.
//!
//! C header: [`include/linux/xarray.h`](srctree/include/linux/xarray.h)

use core::{
    convert::Infallible,
    iter,
    marker::PhantomData,
    pin::Pin,
    ptr::{
        null_mut,
        NonNull, //
    },
};
pub use entry::{
    Entry,
    OccupiedEntry,
    VacantEntry, //
};
use kernel::{
    alloc::{
        self,
        sheaf::{
            Constructed,
            ConstructedObject,
            KMemCache,
            KMemCacheInit,
            SBox,
            Static,
            StaticSheaf, //
        }, //
    },
    bindings,
    build_assert::build_assert,
    error::{
        code::*,
        to_result,
        Error,
        Result, //
    },
    ffi::c_void,
    fmt,
    str::{
        CStr,
        CStrExt, //
    },
    sync::LockClassKey,
    types::{
        ForeignOwnable,
        NotThreadSafe,
        Opaque, //
    }, //
};
use pin_init::{
    pin_data,
    pin_init,
    pinned_drop,
    PinInit, //
};

/// Creates a [`XArray`] initialiser with the given name and a newly-created lock class.
///
/// It uses the name if one is given, otherwise it generates one based on the file name and line
/// number.
#[macro_export]
macro_rules! new_xarray {
    ($kind:expr $(, $name:literal)? $(,)?) => {
        $crate::xarray::XArray::new(
            $kind, $crate::optional_name!($($name)?), $crate::static_lock_class!())
    };
}
pub use new_xarray;

/// Sheaf of preallocated [`XArray`] nodes.
///
/// A sheaf is created from [`xarray_kmem_cache`]. See [`MAX_NODES_PER_INSERT`] for the number
/// of nodes that an insertion needs.
pub type XArraySheaf = StaticSheaf<XArrayNode>;

/// The maximum height of the tree of an [`XArray`].
///
/// A node of the tree resolves `XA_CHUNK_SHIFT` bits of an index.
const MAX_HEIGHT: usize = (usize::BITS as usize).div_ceil(bindings::XA_CHUNK_SHIFT);

/// The maximum number of nodes that the insertion of one entry into an [`XArray`] allocates.
///
/// An insertion that finds this number of nodes in its [`XArraySheaf`] does not fail with
/// [`ENOMEM`]. Nodes that the insertion does not use stay in the sheaf.
///
/// The worst case is an insertion at index [`usize::MAX`] into an array whose only entry is at
/// index 0. The tree first grows to the maximum height, which takes one node for each level.
/// Then the path to the new index is built, which takes one node for each level below the
/// root.
///
/// # Examples
///
/// ```
/// use kernel::xarray::{
///     new_xarray,
///     xarray_kmem_cache,
///     AllocKind,
///     MAX_NODES_PER_INSERT, //
/// };
///
/// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
/// let value = KBox::new(0x1337u32, GFP_KERNEL)?;
///
/// // Allocate the nodes before taking the lock.
/// let mut sheaf = xarray_kmem_cache().sheaf(MAX_NODES_PER_INSERT, GFP_KERNEL)?;
///
/// let mut guard = xa.lock();
/// guard.insert_entry(usize::MAX, value, Some(&mut sheaf))?;
/// assert_eq!(guard.get(usize::MAX).copied(), Some(0x1337));
/// drop(guard);
///
/// // Return the nodes that were not used.
/// sheaf.return_refill(GFP_KERNEL);
/// # Ok::<(), kernel::error::Error>(())
/// ```
pub const MAX_NODES_PER_INSERT: usize = 2 * MAX_HEIGHT - 1;

/// Returns a reference to the global XArray node cache.
///
/// This provides access to the kernel's `radix_tree_node_cachep`, which is the
/// slab cache used for allocating internal XArray nodes. This cache can be used
/// to create sheaves for preallocating XArray nodes.
#[inline]
pub fn xarray_kmem_cache() -> &'static KMemCache<XArrayNode> {
    // SAFETY:
    // - `radix_tree_init` sets `radix_tree_node_cachep` early during boot,
    //   before any code that can call this function runs, and nothing writes
    //   to it afterwards. It points to a valid `kmem_cache` that is never
    //   destroyed.
    // - The cache is configured for `xa_node` objects which match our
    //   `XArrayNode` type.
    // - The cache is not created with `SLAB_TYPESAFE_BY_RCU`.
    // - The constructor of the cache is `radix_tree_node_ctor`. A node is in
    //   the constructed state when it is allocated, and it still is when it
    //   is freed: `XArrayNode::init` does not write to a node, safe code can
    //   neither modify nor move a node, and the C code either consumes a
    //   node that it gets through `xa_alloc` or leaves it unchanged.
    //   `XArrayState::insert` clears `parent`, which is not part of the
    //   constructed state, as the C code frees a node without clearing it.
    // - The lifecycle of `XArrayNode` is `Constructed`. The constructor
    //   initializes a node, and the C code frees a node in the constructed
    //   state. `XArrayNode` wraps an `Opaque<xa_node>`, so a node that is
    //   allocated from the cache is a valid `XArrayNode`.
    unsafe { KMemCache::from_raw(bindings::radix_tree_node_cachep) }
}

/// A preallocated XArray node.
///
/// This represents a single preallocated internal node for an XArray.
///
/// This type is `#[repr(transparent)]` as it is cast to and from pointers to
/// the inner [`bindings::xa_node`].
///
/// A node is pinned. An initialized node is self-referential, because
/// `radix_tree_node_ctor` leaves `private_list` as an empty list that points to
/// itself, and the C code expects to find every node it gets from
/// `radix_tree_node_cachep` in this state.
///
/// The nodes in `radix_tree_node_cachep` are initialized by the constructor of
/// the cache, so the lifecycle of a node is [`Constructed`]. A node is not
/// initialized again when it is allocated from an [`XArraySheaf`].
///
/// An [`XArray`] frees its nodes to `radix_tree_node_cachep`, so every node
/// that it takes from an [`XArraySheaf`] has to come from that cache.
/// `radix_tree_node_cachep` is thus the only cache that may be passed to
/// [`KMemCache::from_raw`] to get a `KMemCache<XArrayNode>`. Use
/// [`xarray_kmem_cache`] to get a reference to it.
#[pin_data]
#[repr(transparent)]
pub struct XArrayNode {
    #[pin]
    node: Opaque<bindings::xa_node>,
}

// SAFETY: A preallocated `xa_node` is opaque storage for the C XArray
// implementation, which moves nodes between CPUs freely. It is not tied to
// the thread that allocated it.
unsafe impl Send for XArrayNode {}

// SAFETY:
// - An `XArrayNode` has no destructor and owns no resources, and nothing
//   refers to a node that is free. A node can thus be freed without being
//   dropped.
// - `XArrayNode::init` does not do anything, so it does not sleep.
unsafe impl ConstructedObject for XArrayNode {}

impl KMemCacheInit for XArrayNode {
    type Lifecycle = Constructed;

    /// Returns an initializer that does not write to the node.
    ///
    /// The constructor of `radix_tree_node_cachep` initializes a node, not this initializer.
    /// The initializer runs when a node is about to be freed, after the `XArrayNode` is
    /// dropped. The node is in the constructed state then, see [`xarray_kmem_cache`], so there
    /// is nothing to do.
    ///
    /// A node is thus only initialized if it comes from [`xarray_kmem_cache`]. The nodes of a
    /// cache that is created with `KMemCacheHandle::new` are left uninitialized. An
    /// `XArrayNode` wraps an [`Opaque`], so this is valid, and such a node cannot be used for
    /// anything, as the [`XArray`] API only takes nodes from an [`XArraySheaf`].
    #[inline]
    fn init() -> impl PinInit<Self, Infallible> {
        pin_init!(Self {
            // The closure must not write to the node. Do not use `Opaque::uninit` here, which
            // would mark the memory of the node as uninitialized.
            node <- Opaque::ffi_init(|_node: *mut bindings::xa_node| {}),
        })
    }
}

/// An array which efficiently maps sparse integer indices to owned objects.
///
/// This is similar to a [`crate::alloc::kvec::Vec<Option<T>>`], but more efficient when there are
/// holes in the index space, and can be efficiently grown.
///
/// # Invariants
///
/// `self.xa` is always an initialized and valid [`bindings::xarray`] whose entries are either
/// `XA_ZERO_ENTRY` or came from `T::into_foreign`.
///
/// # Examples
///
/// ```rust
/// use kernel::alloc::KBox;
/// use kernel::xarray::{new_xarray, AllocKind, XArray};
///
/// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc1), GFP_KERNEL)?;
///
/// let dead = KBox::new(0xdead, GFP_KERNEL)?;
/// let beef = KBox::new(0xbeef, GFP_KERNEL)?;
///
/// let mut guard = xa.lock();
///
/// assert_eq!(guard.get(0), None);
///
/// assert_eq!(guard.store(0, dead, GFP_KERNEL)?.as_deref(), None);
/// assert_eq!(guard.get(0).copied(), Some(0xdead));
///
/// *guard.get_mut(0).unwrap() = 0xffff;
/// assert_eq!(guard.get(0).copied(), Some(0xffff));
///
/// assert_eq!(
///     guard.store(0, beef, GFP_KERNEL)?.as_deref().copied(),
///     Some(0xffff)
/// );
/// assert_eq!(guard.get(0).copied(), Some(0xbeef));
///
/// guard.remove(0);
/// assert_eq!(guard.get(0), None);
///
/// # Ok::<(), Error>(())
/// ```
#[pin_data(PinnedDrop)]
pub struct XArray<T: ForeignOwnable> {
    #[pin]
    xa: Opaque<bindings::xarray>,
    _p: PhantomData<T>,
}

#[pinned_drop]
impl<T: ForeignOwnable> PinnedDrop for XArray<T> {
    fn drop(self: Pin<&mut Self>) {
        self.iter().for_each(|ptr| {
            let ptr = ptr.as_ptr();
            // SAFETY: `ptr` came from `T::into_foreign`.
            //
            // INVARIANT: we own the only reference to the array which is being dropped so the
            // broken invariant is not observable on function exit.
            drop(unsafe { T::from_foreign(ptr) })
        });

        // SAFETY: `self.xa` is always valid by the type invariant.
        unsafe { bindings::xa_destroy(self.xa.get()) };
    }
}

/// Flags passed to [`XArray::new`] to configure the array's allocation tracking behavior.
pub enum AllocKind {
    /// Consider the first element to be at index 0.
    Alloc,
    /// Consider the first element to be at index 1.
    Alloc1,
}

impl<T: ForeignOwnable> XArray<T> {
    /// Creates a new initializer for this type.
    pub fn new(
        kind: AllocKind,
        name: &'static CStr,
        key: Pin<&'static LockClassKey>,
    ) -> impl PinInit<Self> {
        let flags = match kind {
            AllocKind::Alloc => bindings::XA_FLAGS_ALLOC,
            AllocKind::Alloc1 => bindings::XA_FLAGS_ALLOC1,
        };
        pin_init!(Self {
            // SAFETY: `xa` is valid while the closure is called.
            //
            // INVARIANT: `xa` is initialized here to an empty, valid [`bindings::xarray`].
            xa <- Opaque::ffi_init(|xa| unsafe {
                bindings::xa_init_flags_with_key(xa, flags, name.as_char_ptr(), key.as_ptr())
            }),
            _p: PhantomData,
        })
    }

    fn iter(&self) -> impl Iterator<Item = NonNull<c_void>> + '_ {
        let mut index = 0;

        // SAFETY: `self.xa` is always valid by the type invariant.
        iter::once(unsafe {
            bindings::xa_find(self.xa.get(), &mut index, usize::MAX, bindings::XA_PRESENT)
        })
        .chain(iter::from_fn(move || {
            // SAFETY: `self.xa` is always valid by the type invariant.
            Some(unsafe {
                bindings::xa_find_after(self.xa.get(), &mut index, usize::MAX, bindings::XA_PRESENT)
            })
        }))
        .map_while(|ptr| NonNull::new(ptr.cast()))
    }

    /// Attempts to lock the [`XArray`] for exclusive access.
    pub fn try_lock(&self) -> Option<Guard<'_, T>> {
        // SAFETY: `self.xa` is always valid by the type invariant.
        if (unsafe { bindings::xa_trylock(self.xa.get()) } != 0) {
            Some(Guard {
                xa: self,
                _not_send: NotThreadSafe,
            })
        } else {
            None
        }
    }

    /// Locks the [`XArray`] for exclusive access.
    pub fn lock(&self) -> Guard<'_, T> {
        // SAFETY: `self.xa` is always valid by the type invariant.
        unsafe { bindings::xa_lock(self.xa.get()) };

        Guard {
            xa: self,
            _not_send: NotThreadSafe,
        }
    }
}

/// A lock guard.
///
/// The lock is unlocked when the guard goes out of scope.
///
/// # Temporary lock drops
///
/// Unlike a typical Rust lock guard, holding a `Guard` does not guarantee
/// continuous mutual exclusion for its entire lifetime: [`store`] may drop and
/// reacquire the lock to allocate memory when called with blocking allocation
/// flags. Other threads may lock and modify the array in that window, so a
/// sequence of operations on the guard that spans such a call is not atomic.
///
/// To modify the array without dropping the lock, use the entry API with
/// preallocated memory, see [`entry`] and [`insert_entry`].
///
/// [`store`]: Guard::store
/// [`entry`]: Guard::entry
/// [`insert_entry`]: Guard::insert_entry
#[must_use = "the lock unlocks immediately when the guard is unused"]
pub struct Guard<'a, T: ForeignOwnable> {
    xa: &'a XArray<T>,
    _not_send: NotThreadSafe,
}

impl<T: ForeignOwnable> Drop for Guard<'_, T> {
    fn drop(&mut self) {
        // SAFETY:
        // - `self.xa.xa` is always valid by the type invariant.
        // - The caller holds the lock, so it is safe to unlock it.
        unsafe { bindings::xa_unlock(self.xa.xa.get()) };
    }
}

/// The error returned when a value could not be stored in an [`XArray`].
///
/// Contains the underlying error and the value that was not stored.
pub struct StoreError<T> {
    /// The error that occurred.
    pub error: Error,
    /// The value that was not stored.
    pub value: T,
}

impl<T> fmt::Debug for StoreError<T> {
    #[inline]
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("StoreError")
            .field("error", &self.error)
            .finish()
    }
}

impl<T> From<StoreError<T>> for Error {
    #[inline]
    fn from(value: StoreError<T>) -> Self {
        value.error
    }
}

impl<'a, T: ForeignOwnable> Guard<'a, T> {
    #[inline]
    fn load(&self, index: usize) -> Option<NonNull<c_void>> {
        XArrayState::new(self, index).load()
    }

    /// Provides a reference to the element at the given index.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc1), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// // Expanding an empty `Alloc1` array stores an internal zero entry at
    /// // index 0. It must not be visible through the API.
    /// guard.store(5, KBox::new(0xcafeu32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// assert_eq!(guard.get(0), None);
    /// assert_eq!(guard.find_next(0).map(|(i, v)| (i, *v)), Some((5, 0xcafe)));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn get(&self, index: usize) -> Option<T::Borrowed<'_>> {
        let ptr = self.load(index)?;
        // SAFETY: `ptr` came from `T::into_foreign`.
        Some(unsafe { T::borrow(ptr.as_ptr()) })
    }

    /// Provides a mutable reference to the element at the given index.
    #[inline]
    pub fn get_mut(&mut self, index: usize) -> Option<T::BorrowedMut<'_>> {
        let ptr = self.load(index)?;
        // SAFETY: `ptr` came from `T::into_foreign`.
        Some(unsafe { T::borrow_mut(ptr.as_ptr()) })
    }

    /// Gets an entry for the specified index, which can be vacant or occupied.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// assert!(guard.get(42).is_none());
    ///
    /// match guard.entry(42) {
    ///     Entry::Vacant(entry) => {
    ///         entry.insert(KBox::new(0x1337u32, GFP_ATOMIC)?, None)?;
    ///     }
    ///     Entry::Occupied(_) => unreachable!("We did not insert an entry yet"),
    /// }
    ///
    /// assert_eq!(guard.get(42), Some(&0x1337));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn entry<'b>(&'b mut self, index: usize) -> Entry<'a, 'b, T> {
        // Keep the walked state in the entry, so that operations on the entry
        // do not walk the tree again.
        let mut state = XArrayState::new(self, index);
        match state.load() {
            None => Entry::Vacant(VacantEntry::new(state)),
            // SAFETY: `load` found `ptr` in the slot at the index of `state`. It does not return
            // zero entries, so `ptr` came from `T::into_foreign` by the type invariant of
            // `XArray`.
            Some(ptr) => Entry::Occupied(unsafe { OccupiedEntry::new(state, ptr) }),
        }
    }

    #[inline]
    fn load_next(&self, index: usize) -> Option<(usize, NonNull<c_void>)> {
        XArrayState::new(self, index).load_next(usize::MAX)
    }

    /// Finds the next element starting from the given index.
    ///
    /// The search includes `index`. If there is an element at `index`, it is
    /// the element that is returned.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(10, KBox::new(10u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// guard.store(20, KBox::new(20u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// assert_eq!(guard.find_next(5), Some((10, &10)));
    /// assert_eq!(guard.find_next(11), Some((20, &20)));
    ///
    /// // The search includes the given index.
    /// assert_eq!(guard.find_next(10), Some((10, &10)));
    ///
    /// // There is no element at or after index 21.
    /// assert_eq!(guard.find_next(21), None);
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn find_next(&self, index: usize) -> Option<(usize, T::Borrowed<'_>)> {
        self.load_next(index)
            // SAFETY: `ptr` came from `T::into_foreign`.
            .map(|(index, ptr)| (index, unsafe { T::borrow(ptr.as_ptr()) }))
    }

    /// Finds the next element starting from the given index, returning a mutable reference.
    ///
    /// The search includes `index`. If there is an element at `index`, it is
    /// the element that is returned.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(10, KBox::new(10u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// guard.store(20, KBox::new(20u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Some((found_index, mut_value)) = guard.find_next_mut(5) {
    ///     assert_eq!(found_index, 10);
    ///     *mut_value = 0x99;
    /// }
    ///
    /// assert_eq!(guard.get(10).copied(), Some(0x99));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn find_next_mut(&mut self, index: usize) -> Option<(usize, T::BorrowedMut<'_>)> {
        self.load_next(index)
            // SAFETY: `ptr` came from `T::into_foreign`.
            .map(move |(index, ptr)| (index, unsafe { T::borrow_mut(ptr.as_ptr()) }))
    }

    /// Finds the next occupied entry starting from the given index.
    ///
    /// The search includes `index`. If the entry at `index` is occupied, it
    /// is the entry that is returned.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(10, KBox::new(10u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// guard.store(20, KBox::new(20u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Some(entry) = guard.find_next_entry(5) {
    ///     assert_eq!(entry.index(), 10);
    ///     let value = entry.remove();
    ///     assert_eq!(*value, 10);
    /// }
    ///
    /// assert_eq!(guard.get(10), None);
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn find_next_entry<'b>(&'b mut self, index: usize) -> Option<OccupiedEntry<'a, 'b, T>> {
        let mut state = XArrayState::new(self, index);
        let (_, ptr) = state.load_next(usize::MAX)?;

        // SAFETY: `load_next` found `ptr` in a slot and left `state` at the index of that slot.
        // It does not return zero entries, so `ptr` came from `T::into_foreign` by the type
        // invariant of `XArray`.
        Some(unsafe { OccupiedEntry::new(state, ptr) })
    }

    /// Finds the next occupied entry starting at the given index, wrapping around.
    ///
    /// Searches for an entry starting at `index` up to the maximum index. If no entry
    /// is found, wraps around and searches from index 0 up to `index`.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(100, KBox::new(42u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// let entry = guard.find_next_entry_circular(101);
    /// assert_eq!(entry.map(|e| e.index()), Some(100));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn find_next_entry_circular<'b>(
        &'b mut self,
        index: usize,
    ) -> Option<OccupiedEntry<'a, 'b, T>> {
        let mut state = XArrayState::new(self, index);

        let (_, ptr) = state.load_next(usize::MAX).or_else(|| {
            state.restart_at(0);
            state.load_next(index)
        })?;

        // SAFETY: `load_next` found `ptr` in a slot and left `state` at the index of that slot.
        // It does not return zero entries, so `ptr` came from `T::into_foreign` by the type
        // invariant of `XArray`.
        Some(unsafe { OccupiedEntry::new(state, ptr) })
    }

    /// Removes and returns the element at the given index.
    pub fn remove(&mut self, index: usize) -> Option<T> {
        // SAFETY:
        // - `self.xa.xa` is always valid by the type invariant.
        // - The caller holds the lock.
        let ptr = unsafe { bindings::__xa_erase(self.xa.xa.get(), index) }.cast();
        // SAFETY:
        // - `ptr` is either NULL or came from `T::into_foreign`.
        // - `&mut self` guarantees that the lifetimes of [`T::Borrowed`] and [`T::BorrowedMut`]
        // borrowed from `self` have ended.
        unsafe { T::try_from_foreign(ptr) }
    }

    /// Stores an element at the given index.
    ///
    /// If `gfp` contains blocking allocation flags, this method may drop the
    /// lock to allocate memory and reacquire it afterwards. Other threads may
    /// lock and modify the array in that window, so callers must not rely on
    /// this method being atomic with respect to other operations on the
    /// guard.
    ///
    /// To store without dropping the lock, use the entry API with
    /// preallocated memory. [`Guard::entry`] returns an [`Entry`] that can
    /// store to a vacant index as well as to an occupied one.
    /// [`Guard::insert_entry`] only stores to a vacant index, and fails with
    /// [`EBUSY`] if the index is occupied.
    ///
    /// On success, returns the element which was previously at the given index.
    ///
    /// On failure, returns the element which was attempted to be stored.
    pub fn store(
        &mut self,
        index: usize,
        value: T,
        gfp: alloc::Flags,
    ) -> Result<Option<T>, StoreError<T>> {
        build_assert!(
            T::FOREIGN_ALIGN >= 4,
            "pointers stored in XArray must be 4-byte aligned"
        );
        let new = value.into_foreign();

        let old = {
            let new = new.cast();
            // SAFETY:
            // - `self.xa.xa` is always valid by the type invariant.
            // - The caller holds the lock.
            //
            // INVARIANT: `new` came from `T::into_foreign`.
            unsafe { bindings::__xa_store(self.xa.xa.get(), index, new, gfp.as_raw()) }
        };

        // SAFETY: `__xa_store` returns the old entry at this index on success or `xa_err` if an
        // error happened.
        let errno = unsafe { bindings::xa_err(old) };
        if errno != 0 {
            // SAFETY: `new` came from `T::into_foreign` and `__xa_store` does not take
            // ownership of the value on error.
            let value = unsafe { T::from_foreign(new) };
            Err(StoreError {
                value,
                error: Error::from_errno(errno),
            })
        } else {
            let old = old.cast();
            // SAFETY: `ptr` is either NULL or came from `T::into_foreign`.
            //
            // NB: `XA_ZERO_ENTRY` is never returned by functions belonging to the Normal XArray
            // API; such entries present as `NULL`.
            Ok(unsafe { T::try_from_foreign(old) })
        }
    }

    /// Inserts a value and returns an occupied entry for further operations.
    ///
    /// - This method will fail with [`EBUSY`] if a value is already present
    ///   at `index`.
    /// - This method will fail with [`ENOMEM`] if nodes on the path to `index`
    ///   have to be allocated, the `GFP_NOWAIT` allocation of a node fails,
    ///   and no node is available via the `preload` argument.
    /// - This method will not drop the XArray lock.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// assert_eq!(guard.get(42), None);
    ///
    /// let value = KBox::new(0x1337u32, GFP_ATOMIC)?;
    /// let entry = guard.insert_entry(42, value, None)?;
    /// let borrowed = entry.into_mut();
    /// assert_eq!(borrowed, &0x1337);
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn insert_entry<'b>(
        &'b mut self,
        index: usize,
        value: T,
        preload: Option<&mut XArraySheaf>,
    ) -> Result<OccupiedEntry<'a, 'b, T>, StoreError<T>> {
        match self.entry(index) {
            Entry::Vacant(entry) => entry.insert_entry(value, preload),
            Entry::Occupied(_) => Err(StoreError {
                error: EBUSY,
                value,
            }),
        }
    }
}

/// Internal state for XArray iteration and entry operations.
///
/// `R` is the borrow held on the guard: either `&Guard` for read-only callers
/// or `&mut Guard` for entry-style APIs that need to surrender the borrow back
/// via [`XArrayState::into_guard`].
///
/// # Invariants
///
/// - `state` is always a valid `bindings::xa_state`.
/// - `state.xa` aliases the xarray reachable through `guard`.
/// - `state.xa_alloc` is null, except while `XArrayState::insert` runs. The state thus owns no
///   memory, and it has no destructor.
pub(crate) struct XArrayState<R> {
    guard: R,
    state: bindings::xa_state,
}

/// Frees the preallocated node in `xa_alloc`, if there is one.
#[inline]
fn free_xa_alloc(state: &mut bindings::xa_state) {
    if !state.xa_alloc.is_null() {
        // SAFETY:
        // - `xa_alloc` is only set via `SBox::into_raw()` in `insert()` where
        //   the node comes from an `XArraySheaf`. An `XArraySheaf` is a sheaf
        //   of `radix_tree_node_cachep`, see the documentation of
        //   `XArrayNode`.
        // - `xa_alloc` points to a valid, initialized `XArrayNode`, which
        //   was not moved since it was allocated.
        // - The caller has exclusive ownership of `xa_alloc`, and no other
        //   `SBox` or reference exists for this value.
        drop(unsafe {
            SBox::<XArrayNode, Static>::from_raw(xarray_kmem_cache(), state.xa_alloc.cast())
        });
        state.xa_alloc = null_mut();
    }
}

impl<'a, R, T> XArrayState<R>
where
    T: ForeignOwnable + 'a,
    R: core::ops::Deref<Target = Guard<'a, T>>,
{
    #[inline]
    fn new(guard: R, index: usize) -> Self {
        let xa_ptr = guard.xa.xa.get();
        // INVARIANT: `state` is initialized to a valid `xa_state` whose `xa` field aliases the
        // xarray reachable through `guard`, and whose `xa_alloc` field is null.
        Self {
            guard,
            state: bindings::xa_state {
                xa: xa_ptr,
                xa_index: index,
                xa_shift: 0,
                xa_sibs: 0,
                xa_offset: 0,
                xa_pad: 0,
                xa_node: bindings::XAS_RESTART as *mut bindings::xa_node,
                xa_alloc: null_mut(),
                xa_update: None,
                xa_lru: null_mut(),
            },
        }
    }

    #[inline]
    fn load(&mut self) -> Option<NonNull<c_void>> {
        // SAFETY: `self.state` is a valid `xa_state` by the type invariant. By the same
        // invariant, `self.state.xa` aliases the xarray reachable through `self.guard`, whose
        // lock we hold.
        let ptr = unsafe { bindings::xas_load(&raw mut self.state) };

        // Unlike the normal API, `xas_load` does not filter out internal entries. Arrays
        // created with [`AllocKind::Alloc1`] store `XA_ZERO_ENTRY` at index 0 when they are
        // expanded from empty, so convert zero entries to `NULL` like `xa_load` does. Retry
        // entries cannot be observed here because they require concurrent modification of the
        // array, and we hold the lock.
        //
        // SAFETY: `xa_zero_to_null` only inspects the value of `ptr`.
        NonNull::new(unsafe { bindings::xa_zero_to_null(ptr) }.cast())
    }

    fn load_next(&mut self, max: usize) -> Option<(usize, NonNull<c_void>)> {
        loop {
            // SAFETY: `self.state` is a valid `xa_state` by the type invariant. By the same
            // invariant, `self.state.xa` aliases the xarray reachable through `self.guard`,
            // whose lock we hold.
            let ptr = unsafe { bindings::xas_find(&raw mut self.state, max) };
            if ptr.is_null() {
                break None;
            }

            // Unlike the normal API, `xas_find` does not filter out internal entries. Arrays
            // created with [`AllocKind::Alloc1`] store `XA_ZERO_ENTRY` at index 0 when they
            // are expanded from empty. Skip zero entries and continue the search, like the
            // `xas_retry` loop in `xa_find` does. Retry entries cannot be observed here
            // because they require concurrent modification of the array, and we hold the
            // lock.
            //
            // SAFETY: `xa_zero_to_null` only inspects the value of `ptr`.
            if let Some(ptr) = NonNull::new(unsafe { bindings::xa_zero_to_null(ptr) }) {
                break Some((self.state.xa_index, ptr));
            }
        }
    }

    #[inline]
    fn status(&self) -> Result {
        // SAFETY: `self.state` is a valid `xa_state` by the type invariant.
        to_result(unsafe { bindings::xas_error(&self.state) })
    }

    /// Resets the state so the next operation walks the tree from the root,
    /// starting at `index`.
    #[inline]
    fn restart_at(&mut self, index: usize) {
        self.state.xa_index = index;
        self.state.xa_node = bindings::XAS_RESTART as *mut bindings::xa_node;
    }
}

// Operations that modify the array require exclusive access to the guard, so
// they are only implemented for `XArrayState<&mut Guard>`.
impl<'a, 'b, T: ForeignOwnable> XArrayState<&'b mut Guard<'a, T>> {
    /// Stores `new` at the index of this state, returning the previous entry.
    ///
    /// The slot at the index of this state must be occupied. Storing to an
    /// occupied slot is a simple pointer swap that cannot fail, by design of
    /// the xarray data structure.
    ///
    /// The previous entry is returned as it was stored. An occupied slot
    /// holds an entry that came from `T::into_foreign`, so the previous entry
    /// is not a zero entry.
    #[inline]
    fn replace(&mut self, new: *mut c_void) -> *mut c_void {
        // SAFETY: `self.state` is a valid `xa_state` by the type invariant. By the same
        // invariant, `self.state.xa` aliases the xarray reachable through `self.guard`, whose
        // lock we hold.
        let old = unsafe { bindings::xas_store(&raw mut self.state, new) };

        // NOTE: Storing to an occupied slot never fails. This is by design of
        // the xarray data structure. If a slot is occupied, a store is a
        // simple pointer swap.
        debug_assert!(self.status().is_ok());

        old
    }

    fn insert(
        &mut self,
        value: T,
        mut preload: Option<&mut XArraySheaf>,
    ) -> Result<*mut c_void, StoreError<T>> {
        build_assert!(
            T::FOREIGN_ALIGN >= 4,
            "pointers stored in XArray must be 4-byte aligned"
        );
        let new = T::into_foreign(value).cast();

        let result = loop {
            // SAFETY: `self.state` is a valid `xa_state` by the type invariant. By the same
            // invariant, `self.state.xa` aliases the xarray reachable through `self.guard`,
            // whose lock we hold. `new` came from `T::into_foreign`.
            let old = unsafe { bindings::xas_store(&mut self.state, new) };

            // NOTE: An insertion is only valid for a vacant slot, which holds `NULL` or a
            // zero entry. A store to an occupied slot would overwrite the value in the slot
            // without dropping it. A store that fails returns `NULL`.
            //
            // SAFETY: `xa_zero_to_null` only inspects the value of `old`.
            debug_assert!(unsafe { bindings::xa_zero_to_null(old) }.is_null());

            // All arrays created by this abstraction have `XA_FLAGS_TRACK_FREE` set, so the
            // free mark must be cleared for a newly occupied index, as `__xa_store` does.
            // This is a no-op if the store above failed.
            //
            // SAFETY: `self.state` is a valid `xa_state` by the type invariant, and we hold
            // the lock on the xarray it refers to.
            unsafe { bindings::xas_clear_mark(&self.state, bindings::XA_FREE_MARK) };

            match self.status() {
                Ok(()) => break Ok(new),
                Err(ENOMEM) => {
                    debug_assert!(self.state.xa_alloc.is_null());
                    let node = match preload.as_mut().map(|sheaf| sheaf.alloc().ok_or(ENOMEM)) {
                        None => break Err(ENOMEM),
                        Some(Err(e)) => break Err(e),
                        Some(Ok(node)) => node,
                    };

                    let node = SBox::into_raw(node).cast::<bindings::xa_node>();

                    // The node is in the constructed state, as the lifecycle of `XArrayNode` is
                    // `Constructed`. This does not cover `parent`: the C code frees a node
                    // without clearing it, and it links the nodes in `xa_alloc` through it.
                    // Clear it, as `xas_nomem` does.
                    //
                    // SAFETY: `node` points to a valid `xa_node` that we have exclusive access
                    // to.
                    unsafe { (*node).parent = null_mut() };

                    self.state.xa_alloc = node;

                    // On allocation failure, `xas_store` leaves `XA_ERROR(-ENOMEM)` in
                    // `self.state.xa_node`, which makes further operations on the state fail
                    // immediately without consuming `xa_alloc`. Reset the state so the retry
                    // walks the tree again, as `xas_nomem` does.
                    self.restart_at(self.state.xa_index);
                    continue;
                }
                Err(e) => break Err(e),
            }
        };

        // A store takes the node out of `xa_alloc` when it uses it. Free a node that was not
        // used, so that the state does not own a node when this function returns.
        //
        // INVARIANT: `xa_alloc` is null after this call.
        free_xa_alloc(&mut self.state);

        result.map_err(|error| {
            // SAFETY: `new` came from `T::into_foreign` and `xas_store` does not take
            // ownership of the value on error.
            let value = unsafe { T::from_foreign(new) };
            StoreError { value, error }
        })
    }

    /// Consumes `self` and returns the inner `&mut Guard`.
    #[inline]
    pub(crate) fn into_guard(self) -> &'b mut Guard<'a, T> {
        self.guard
    }
}

mod entry;

// SAFETY: `XArray<T>` has no shared mutable state so it is `Send` iff `T` is `Send`.
unsafe impl<T: ForeignOwnable + Send> Send for XArray<T> {}

// SAFETY: `XArray<T>` serialises the interior mutability it provides so it is `Sync` iff `T` is
// `Send`.
unsafe impl<T: ForeignOwnable + Send> Sync for XArray<T> {}
