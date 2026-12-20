// SPDX-License-Identifier: GPL-2.0

use super::{
    Guard,
    StoreError,
    XArraySheaf,
    XArrayState, //
};
use core::ptr::NonNull;
use kernel::{
    build_assert::build_assert,
    prelude::*,
    types::ForeignOwnable, //
};

/// Represents either a vacant or occupied entry in an XArray.
pub enum Entry<'a, 'b, T: ForeignOwnable> {
    /// A vacant entry that can have a value inserted.
    Vacant(VacantEntry<'a, 'b, T>),
    /// An occupied entry containing a value.
    Occupied(OccupiedEntry<'a, 'b, T>),
}

impl<T: ForeignOwnable> Entry<'_, '_, T> {
    /// Returns `true` if this entry is occupied.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// let entry = guard.entry(42);
    /// assert_eq!(entry.is_occupied(), false);
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// let entry = guard.entry(42);
    /// assert_eq!(entry.is_occupied(), true);
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn is_occupied(&self) -> bool {
        matches!(self, Entry::Occupied(_))
    }
}

/// A view into a vacant entry in an XArray.
pub struct VacantEntry<'a, 'b, T: ForeignOwnable> {
    state: XArrayState<&'b mut Guard<'a, T>>,
}

impl<'a, 'b, T> VacantEntry<'a, 'b, T>
where
    T: ForeignOwnable,
{
    /// Creates a vacant entry from `state` that was walked to an empty index.
    ///
    /// Passing a `state` that was walked to an occupied index is a logic error. An insertion
    /// through the entry then overwrites the value at the index without dropping it, which leaks
    /// the value. This is not a memory safety issue, so this function is safe. The insertion
    /// asserts that the index is empty when debug assertions are enabled.
    #[inline]
    pub(crate) fn new(state: XArrayState<&'b mut Guard<'a, T>>) -> Self {
        Self { state }
    }

    /// Consumes the entry and returns a mutable reference to the underlying
    /// guard.
    ///
    /// This releases the borrow on the entry's slot but retains the lock
    /// guard so the caller can perform further operations on the array.
    #[inline]
    pub fn into_guard(self) -> &'b mut Guard<'a, T> {
        self.state.into_guard()
    }

    /// Inserts a value into this vacant entry.
    ///
    /// Returns a reference to the newly inserted value.
    ///
    /// - This method will fail if nodes on the path to the index represented
    ///   by this entry have to be allocated, the `GFP_NOWAIT` allocation of a
    ///   node fails, and no node is available via the `preload` argument.
    /// - This method will not drop the XArray lock.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// assert_eq!(guard.get(42), None);
    ///
    /// if let Entry::Vacant(entry) = guard.entry(42) {
    ///     let value = KBox::new(0x1337u32, GFP_ATOMIC)?;
    ///     let borrowed = entry.insert(value, None)?;
    ///     assert_eq!(*borrowed, 0x1337);
    /// }
    ///
    /// assert_eq!(guard.get(42).copied(), Some(0x1337));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn insert(
        mut self,
        value: T,
        preload: Option<&mut XArraySheaf>,
    ) -> Result<T::BorrowedMut<'b>, StoreError<T>> {
        let new = self.state.insert(value, preload)?;

        // SAFETY: `new` came from `T::into_foreign`. The entry has exclusive
        // ownership of `new` as it holds a mutable reference to `Guard`.
        Ok(unsafe { T::borrow_mut(new) })
    }

    /// Inserts a value and returns an occupied entry representing the newly inserted value.
    ///
    /// - This method will fail if nodes on the path to the index represented
    ///   by this entry have to be allocated, the `GFP_NOWAIT` allocation of a
    ///   node fails, and no node is available via the `preload` argument.
    /// - This method will not drop the XArray lock.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// assert_eq!(guard.get(42), None);
    ///
    /// if let Entry::Vacant(entry) = guard.entry(42) {
    ///     let value = KBox::new(0x1337u32, GFP_ATOMIC)?;
    ///     let occupied = entry.insert_entry(value, None)?;
    ///     assert_eq!(occupied.index(), 42);
    /// }
    ///
    /// assert_eq!(guard.get(42).copied(), Some(0x1337));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn insert_entry(
        mut self,
        value: T,
        preload: Option<&mut XArraySheaf>,
    ) -> Result<OccupiedEntry<'a, 'b, T>, StoreError<T>> {
        let new = self.state.insert(value, preload)?;

        // SAFETY: `new` came from `T::into_foreign` and is guaranteed non-null.
        let ptr = unsafe { NonNull::new_unchecked(new) };

        // SAFETY: `ptr` came from `T::into_foreign`, and `XArrayState::insert` stored it in the
        // slot at the index of `self.state`.
        Ok(unsafe { OccupiedEntry::new(self.state, ptr) })
    }

    /// Returns the index of this vacant entry.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, XArray, Entry}};
    /// let xa: Pin<KBox<XArray<KBox<u32>>>> =
    ///     KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// assert_eq!(guard.get(42), None);
    ///
    /// if let Entry::Vacant(entry) = guard.entry(42) {
    ///     assert_eq!(entry.index(), 42);
    /// }
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn index(&self) -> usize {
        self.state.state.xa_index
    }
}

/// A view into an occupied entry in an XArray.
///
/// # Invariants
///
/// - `ptr` came from `T::into_foreign`.
/// - The slot of the xarray at the index of `state` holds `ptr`.
pub struct OccupiedEntry<'a, 'b, T: ForeignOwnable> {
    state: XArrayState<&'b mut Guard<'a, T>>,
    ptr: NonNull<c_void>,
}

impl<'a, 'b, T> OccupiedEntry<'a, 'b, T>
where
    T: ForeignOwnable,
{
    /// Creates an occupied entry from `state` that was walked to an index whose slot holds `ptr`.
    ///
    /// # Safety
    ///
    /// - `ptr` must have come from `T::into_foreign`.
    /// - The slot of the xarray at the index of `state` must hold `ptr`.
    #[inline]
    pub(super) unsafe fn new(
        state: XArrayState<&'b mut Guard<'a, T>>,
        ptr: NonNull<c_void>,
    ) -> Self {
        // INVARIANT: By the safety requirements of this function, `ptr` came from
        // `T::into_foreign`, and the slot at the index of `state` holds it.
        Self { state, ptr }
    }

    /// Consumes the entry and returns a mutable reference to the underlying
    /// guard.
    ///
    /// This releases the borrow on the entry's slot but retains the lock
    /// guard so the caller can perform further operations on the array.
    #[inline]
    pub fn into_guard(self) -> &'b mut Guard<'a, T> {
        self.state.into_guard()
    }

    /// Removes the value from this occupied entry and returns it, consuming the entry.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    /// assert_eq!(guard.get(42).copied(), Some(0x1337));
    ///
    /// if let Entry::Occupied(entry) = guard.entry(42) {
    ///     let value = entry.remove();
    ///     assert_eq!(*value, 0x1337);
    /// }
    ///
    /// assert_eq!(guard.get(42), None);
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn remove(mut self) -> T {
        // The slot no longer holds `self.ptr` after this. The entry is consumed, so the type
        // invariants do not have to hold any longer.
        let ptr = self.state.replace(core::ptr::null_mut());

        // SAFETY:
        // - `ptr` is the entry that the slot held. By the type invariants, this is `self.ptr`,
        //   which came from `T::into_foreign`.
        // - As this method takes self by value, the lifetimes of any [`T::Borrowed`] and
        //   [`T::BorrowedMut`] we have created must have ended.
        unsafe { T::from_foreign(ptr.cast()) }
    }

    /// Returns the index of this occupied entry.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Entry::Occupied(entry) = guard.entry(42) {
    ///     assert_eq!(entry.index(), 42);
    /// }
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn index(&self) -> usize {
        self.state.state.xa_index
    }

    /// Replaces the value in this occupied entry and returns the old value.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Entry::Occupied(mut entry) = guard.entry(42) {
    ///     let new_value = KBox::new(0x9999u32, GFP_ATOMIC)?;
    ///     let old_value = entry.insert(new_value);
    ///     assert_eq!(*old_value, 0x1337);
    /// }
    ///
    /// assert_eq!(guard.get(42).copied(), Some(0x9999));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn insert(&mut self, value: T) -> T {
        build_assert!(
            T::FOREIGN_ALIGN >= 4,
            "pointers stored in XArray must be 4-byte aligned"
        );
        let new = T::into_foreign(value).cast();

        let old = self.state.replace(new);

        // INVARIANT: `new` came from `T::into_foreign`, and `replace` stored it in the slot at
        // the index of `self.state`.
        //
        // SAFETY: `new` came from `T::into_foreign` and is guaranteed non-null.
        self.ptr = unsafe { NonNull::new_unchecked(new) };

        // SAFETY:
        // - `old` is the entry that the slot held. By the type invariants, it came from
        //   `T::into_foreign`.
        // - As this method takes `self` by mutable reference, the lifetimes of any
        //   [`T::Borrowed`] and [`T::BorrowedMut`] we have created must have ended.
        unsafe { T::from_foreign(old) }
    }

    /// Converts this occupied entry into a mutable reference to the value in the slot represented
    /// by the entry.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Entry::Occupied(entry) = guard.entry(42) {
    ///     let value_ref = entry.into_mut();
    ///     *value_ref = 0x9999;
    /// }
    ///
    /// assert_eq!(guard.get(42).copied(), Some(0x9999));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn into_mut(self) -> T::BorrowedMut<'b> {
        // SAFETY: By the type invariants, `self.ptr` came from `T::into_foreign`.
        unsafe { T::borrow_mut(self.ptr.as_ptr()) }
    }

    /// Returns a reference to the value in the slot represented by the entry.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Entry::Occupied(entry) = guard.entry(42) {
    ///     assert_eq!(*entry.get(), 0x1337);
    /// }
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn get(&self) -> T::Borrowed<'_> {
        // SAFETY:
        // - By the type invariants, `self.ptr` came from `T::into_foreign`.
        // - The borrow lives at most as long as the shared borrow of `self`.
        //   `T::from_foreign` is only called by methods that take `self` by
        //   value or by mutable reference, so it cannot be called before the
        //   borrow ends.
        unsafe { T::borrow(self.ptr.as_ptr()) }
    }

    /// Returns a mutable reference to the value in the slot represented by the
    /// entry.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(0x1337u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Entry::Occupied(mut entry) = guard.entry(42) {
    ///     *entry.get_mut() = 0x9999;
    /// }
    ///
    /// assert_eq!(guard.get(42).copied(), Some(0x9999));
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn get_mut(&mut self) -> T::BorrowedMut<'_> {
        // SAFETY:
        // - By the type invariants, `self.ptr` came from `T::into_foreign`.
        // - The borrow lives at most as long as the mutable borrow of `self`,
        //   so it does not overlap with any other borrow created through the
        //   entry. `T::from_foreign` is only called by methods that take `self`
        //   by value or by mutable reference, so it cannot be called before
        //   the borrow ends.
        unsafe { T::borrow_mut(self.ptr.as_ptr()) }
    }

    /// Swaps the value in this entry with the provided value.
    ///
    /// After the call, `other` holds the value that was in the entry, and the
    /// entry holds the value that was in `other`.
    ///
    /// # Examples
    ///
    /// ```
    /// # use kernel::{prelude::*, xarray::{new_xarray, AllocKind, Entry}};
    /// let xa = KBox::pin_init(new_xarray!(AllocKind::Alloc), GFP_KERNEL)?;
    /// let mut guard = xa.lock();
    ///
    /// guard.store(42, KBox::new(100u32, GFP_ATOMIC)?, GFP_ATOMIC)?;
    ///
    /// if let Entry::Occupied(mut entry) = guard.entry(42) {
    ///     let mut other = 200u32;
    ///     entry.swap(&mut other);
    ///     assert_eq!(other, 100);
    ///     assert_eq!(*entry.get(), 200);
    /// }
    ///
    /// # Ok::<(), kernel::error::Error>(())
    /// ```
    #[inline]
    pub fn swap<'c, U: 'c>(&'c mut self, other: &mut U)
    where
        T: ForeignOwnable<BorrowedMut<'c> = &'c mut U>,
    {
        core::mem::swap(self.get_mut(), other);
    }
}
