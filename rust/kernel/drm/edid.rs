// SPDX-License-Identifier: GPL-2.0

//! DRM EDID abstraction.
//!
//! C header: [`include/drm/drm_edid.h`](srctree/include/drm/drm_edid.h)

use crate::{
    bindings,
    drm::connector::Connector,
    error::Result,
    ffi::{c_int, c_uint, c_void},
    i2c,
};
use core::ptr::NonNull;

/// Transport for reading EDID blocks, passed to [`Edid::read_custom`].
pub trait EdidReadBlocks {
    /// Reads `buf.len()` bytes from EDID `block` number `block` into `buf`.
    fn read_block(&mut self, buf: &mut [u8], block: u32) -> Result;
}

/// An EDID (`struct drm_edid`)
///
/// # Invariants
///
/// The inner pointer is always a valid, non-null pointer to an owned
/// `struct drm_edid`.
pub struct Edid(NonNull<bindings::drm_edid>);

impl Edid {
    /// Creates an owned instance from a raw pointer returned by the C EDID
    /// API, taking over its ownership. Returns `None` if `ptr` is NULL.
    pub(crate) fn from_raw_owned(ptr: *const bindings::drm_edid) -> Option<Self> {
        NonNull::new(ptr.cast_mut()).map(Self)
    }

    /// Returns the raw pointer to the inner `struct drm_edid`, giving up
    /// ownership of the EDID.
    ///
    /// The caller is responsible for freeing the returned EDID, e.g. via
    /// `drm_edid_free()`.
    pub(crate) fn into_raw(self) -> *const bindings::drm_edid {
        let ptr = self.0.as_ptr();
        core::mem::forget(self);
        ptr
    }

    /// Read EDID using the given I2C adapter.
    ///
    /// The EDID may be overridden using debugfs override_edid or firmware EDID,
    /// in this priority order. Having either of them bypasses actual EDID reads.
    pub fn read_ddc(connector: &Connector, ddc: &i2c::I2cAdapter) -> Option<Self> {
        // SAFETY: `connector.as_raw()` and `ddc.as_raw()` are valid pointers
        // by their type invariants. On success, ownership of the returned
        // EDID is transferred to us; on failure, NULL is returned.
        let ptr = unsafe { bindings::drm_edid_read_ddc(connector.as_raw(), ddc.as_raw()) };
        Self::from_raw_owned(ptr)
    }

    /// When the I2C adapter connected to the DDC bus is hidden behind a device that
    /// exposes a different interface to read EDID blocks this function can be used
    /// to get EDID data using a custom block read function.
    ///
    /// As in the general case the DDC bus is accessible by the kernel at the I2C
    /// level, drivers must make all reasonable efforts to expose it as an I2C
    /// adapter instead of abusing this function.
    ///
    /// The EDID may be overridden using debugfs override_edid or firmware EDID,
    /// in this priority order. Having either of them bypasses actual EDID reads.
    pub fn read_custom<R: EdidReadBlocks>(connector: &Connector, reader: &mut R) -> Option<Self> {
        // SAFETY: `reader` is valid for the duration of the call.
        // `drm_edid_read_custom()` invokes `read_block` synchronously and
        // does not retain the context. Ownership of the returned EDID is
        // transferred to us on success.
        let ptr = unsafe {
            bindings::drm_edid_read_custom(
                connector.as_raw(),
                Some(read_block_trampoline::<R>),
                reader as *mut R as *mut c_void,
            )
        };
        Self::from_raw_owned(ptr)
    }
}

impl Drop for Edid {
    fn drop(&mut self) {
        // SAFETY: per the invariants, we own `self.0`.
        unsafe { bindings::drm_edid_free(self.0.as_ptr()) };
    }
}

unsafe extern "C" fn read_block_trampoline<R: EdidReadBlocks>(
    ctx: *mut c_void,
    buf: *mut u8,
    block: c_uint,
    len: usize,
) -> c_int {
    // SAFETY: `ctx` is the `&mut R` we passed in, valid for this synchronous
    // call; `buf` is writable for `len` bytes per the C contract.
    let reader = unsafe { &mut *(ctx as *mut R) };
    let slice = unsafe { core::slice::from_raw_parts_mut(buf, len) };
    match reader.read_block(slice, block) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}
