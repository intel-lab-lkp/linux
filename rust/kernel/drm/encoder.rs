// SPDX-License-Identifier: GPL-2.0

//! DRM encoder abstractions.
//!
//! C header: [`include/drm/drm_encoder.h`](srctree/include/drm/drm_encoder.h)

use crate::{bindings, types::Opaque};

/// A DRM encoder
///
/// # Invariants
///
/// The inner pointer is always a valid, non-null pointer to a `struct drm_encoder`.
#[repr(transparent)]
pub struct Encoder(Opaque<bindings::drm_encoder>);

impl Encoder {
    /// Creates a reference to a [`Encoder`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must be a valid, non-null pointer to a `struct drm_encoder` that
    /// remains valid for at least the lifetime `'a`.
    pub unsafe fn from_raw<'a>(ptr: *mut bindings::drm_encoder) -> &'a Self {
        // SAFETY: Caller guarantees `ptr` is valid and lives for `'a`.
        unsafe { &*ptr.cast() }
    }

    /// Returns the raw pointer to the underlying `struct drm_encoder`.
    pub fn as_raw(&self) -> *mut bindings::drm_encoder {
        self.0.get()
    }
}
