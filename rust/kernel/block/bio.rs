// SPDX-License-Identifier: GPL-2.0

//! Types for working with the C `struct bio`.
//!
//! C header: [`include/linux/bio.h`](srctree/include/linux/bio.h)
//! C header: [`include/linux/blk_types.h`](srctree/include/linux/blk_types.h)

use crate::{
    bindings,
    page::Page,
    prelude::*,
    types::Opaque, //
};
use core::{
    marker::PhantomData,
    ptr, //
};

/// A wrapper around a C [`struct bio`].
///
/// # Invariants
///
/// `self.0` is a valid `struct bio` that is part of a request owned by the
/// driver. Neither the bio nor its data pages are released while a `&Bio` is
/// alive.
///
/// [`struct bio`]: srctree/include/linux/blk_types.h
#[repr(transparent)]
pub struct Bio(Opaque<bindings::bio>);

impl Bio {
    /// Create a reference to a [`Bio`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must point to a valid `struct bio` that stays valid, and is not
    /// modified by anyone but the holder of the returned reference, for the
    /// duration of `'a`.
    pub(crate) unsafe fn from_raw<'a>(ptr: *mut bindings::bio) -> &'a Self {
        // SAFETY: `Bio` is `repr(transparent)` over `bindings::bio`, and the
        // safety requirements of this function make the reference valid.
        unsafe { &*ptr.cast::<Self>() }
    }

    fn raw(&self) -> *mut bindings::bio {
        self.0.get()
    }

    /// Return the start sector of the bio.
    pub fn sector(&self) -> u64 {
        // SAFETY: By the type invariant `self.raw()` is valid. Taking the field
        // by value avoids creating a reference into the packed `bi_iter`.
        let iter = unsafe { (*self.raw()).bi_iter };
        iter.bi_sector
    }

    /// Return the remaining size of the bio in bytes.
    pub fn size(&self) -> u32 {
        // SAFETY: By the type invariant `self.raw()` is valid.
        let iter = unsafe { (*self.raw()).bi_iter };
        iter.bi_size
    }

    /// Return an iterator over the single-page segments of this bio.
    ///
    /// This is the equivalent of the C `bio_for_each_segment()` macro.
    pub fn segment_iter(&self) -> SegmentIter<'_> {
        SegmentIter {
            bio: self,
            // SAFETY: By the type invariant `self.raw()` is valid.
            iter: unsafe { (*self.raw()).bi_iter },
        }
    }

    /// Return the next bio in the chain, if any.
    pub(crate) fn next(&self) -> Option<&Self> {
        // SAFETY: By the type invariant `self.raw()` is valid.
        let next = unsafe { (*self.raw()).bi_next };
        if next.is_null() {
            None
        } else {
            // SAFETY: Bios chained to a request owned by the driver are valid
            // for as long as the request is owned by the driver, which by the
            // type invariant outlives `&self`.
            Some(unsafe { Self::from_raw(next) })
        }
    }
}

/// An iterator over the [`Bio`]s of a request.
///
/// Created by [`Request::bio_iter`](super::mq::Request::bio_iter).
pub struct BioIter<'a> {
    pub(crate) bio: Option<&'a Bio>,
}

impl<'a> Iterator for BioIter<'a> {
    type Item = &'a Bio;

    fn next(&mut self) -> Option<&'a Bio> {
        let current = self.bio?;
        self.bio = current.next();
        Some(current)
    }
}

/// An iterator over the single-page segments of a [`Bio`].
pub struct SegmentIter<'a> {
    bio: &'a Bio,
    iter: bindings::bvec_iter,
}

impl<'a> Iterator for SegmentIter<'a> {
    type Item = Segment<'a>;

    fn next(&mut self) -> Option<Segment<'a>> {
        if self.iter.bi_size == 0 {
            return None;
        }

        let sector = self.iter.bi_sector;

        // SAFETY: By the type invariant of `Bio`, `self.bio.raw()` is valid,
        // and `self.iter` is a copy of its `bi_iter` that was only advanced
        // through `bio_advance_iter_single`, so it is within bounds.
        let bvec = unsafe { bindings::bio_iter_iovec(self.bio.raw(), &self.iter) };

        // SAFETY: As above. `bvec.bv_len` is at most `self.iter.bi_size`.
        unsafe { bindings::bio_advance_iter_single(self.bio.raw(), &mut self.iter, bvec.bv_len) };

        // INVARIANT: `bio_iter_iovec` returns a segment that does not cross a
        // page boundary and that lies within the data buffer of the bio.
        Some(Segment {
            bvec,
            sector,
            _p: PhantomData,
        })
    }
}

/// A single-page segment of the data buffer of a [`Bio`].
///
/// # Invariants
///
/// - `bvec.bv_page` is a valid page for the lifetime `'a`.
/// - `bvec.bv_offset + bvec.bv_len <= PAGE_SIZE`.
pub struct Segment<'a> {
    bvec: bindings::bio_vec,
    sector: u64,
    _p: PhantomData<&'a Bio>,
}

impl Segment<'_> {
    /// Return the length of the segment in bytes.
    pub fn len(&self) -> usize {
        self.bvec.bv_len as usize
    }

    /// Return `true` if the segment is empty.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Return the device sector this segment starts at.
    pub fn sector(&self) -> u64 {
        self.sector
    }

    /// Map the segment and call `f` with a pointer to byte `off` of the
    /// segment, after checking that `off..off + len` is within the segment.
    fn with_mapped(&self, off: usize, len: usize, f: impl FnOnce(*mut u8) -> Result) -> Result {
        match off.checked_add(len) {
            Some(end) if end <= self.len() => {}
            _ => return Err(EINVAL),
        }

        // SAFETY: By the type invariant, `bv_page` is a valid page.
        let mapped = unsafe { bindings::kmap_local_page(self.bvec.bv_page) };
        let addr = mapped.cast::<u8>();

        // SAFETY: By the type invariant and the check above,
        // `bv_offset + off + len <= PAGE_SIZE`, so the result is within the
        // mapped page.
        let res = f(unsafe { addr.add(self.bvec.bv_offset as usize + off) });

        // SAFETY: `mapped` was returned by the `kmap_local_page` call above,
        // and any mapping created by `f` has already been released, so
        // mappings are released in reverse order.
        unsafe { bindings::kunmap_local(mapped) };

        res
    }

    /// Copy `len` bytes starting at byte `off` of this segment into `dst`
    /// starting at `dst_off`.
    ///
    /// Returns [`EINVAL`] if either range is out of bounds.
    ///
    /// # Safety
    ///
    /// The caller must ensure that this call does not race with a read or
    /// write of the same range of `dst`.
    pub unsafe fn copy_to_page(
        &self,
        off: usize,
        dst: &Page,
        dst_off: usize,
        len: usize,
    ) -> Result {
        self.with_mapped(off, len, |src| {
            // SAFETY: `src` is valid for reading `len` bytes, and the caller
            // guarantees there is no racing access to `dst`.
            unsafe { dst.write_raw(src, dst_off, len) }
        })
    }

    /// Copy `len` bytes from `src` starting at `src_off` into this segment
    /// starting at byte `off`.
    ///
    /// Returns [`EINVAL`] if either range is out of bounds.
    ///
    /// # Safety
    ///
    /// The caller must ensure that this call does not race with a write to the
    /// same range of `src`.
    pub unsafe fn copy_from_page(
        &self,
        off: usize,
        src: &Page,
        src_off: usize,
        len: usize,
    ) -> Result {
        self.with_mapped(off, len, |dst| {
            // SAFETY: `dst` is valid for writing `len` bytes. The data buffer
            // of the bio is owned by the driver while the request is in
            // flight. The caller guarantees there is no racing write to `src`.
            unsafe { src.read_raw(dst, src_off, len) }
        })
    }

    /// Fill `len` bytes starting at byte `off` of this segment with zeroes.
    ///
    /// Returns [`EINVAL`] if the range is out of bounds.
    pub fn zero(&self, off: usize, len: usize) -> Result {
        self.with_mapped(off, len, |dst| {
            // SAFETY: `dst` is valid for writing `len` bytes. The data buffer
            // of the bio is owned by the driver while the request is in
            // flight.
            unsafe { ptr::write_bytes(dst, 0, len) };
            Ok(())
        })
    }
}
