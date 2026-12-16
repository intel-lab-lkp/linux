// SPDX-License-Identifier: GPL-2.0

//! DRM bridge abstractions.
//!
//! C header: [`include/drm/drm_bridge.h`](srctree/include/drm/drm_bridge.h)

use crate::{
    bindings,
    drm::{
        connector::{Connector, ConnectorStatus},
        edid::Edid,
        encoder::Encoder,
    },
    error::to_result,
    of,
    prelude::*,
    sync::aref::{ARef, AlwaysRefCounted},
    types::Opaque,
};
use core::ops::BitOr;
use core::ptr::{null_mut, NonNull};

/// Flags for [`Bridge::attach`].
#[derive(Clone, Copy)]
pub struct AttachFlags(bindings::drm_bridge_attach_flags);

impl AttachFlags {
    /// When this flag is set the bridge shall not create a drm_connector.
    pub const NO_CONNECTOR: Self =
        Self(bindings::drm_bridge_attach_flags_DRM_BRIDGE_ATTACH_NO_CONNECTOR);
}

impl BitOr for AttachFlags {
    type Output = Self;

    fn bitor(self, rhs: Self) -> Self::Output {
        Self(self.0 | rhs.0)
    }
}

/// A DRM bridge object.
///
/// Wraps `struct drm_bridge`. Instances are reference-counted via `drm_bridge_get()` and
/// `drm_bridge_put()`; use `ARef<Bridge>` to hold an owned reference.
///
/// # Invariants
///
/// The inner pointer is always a valid, non-null pointer to a `struct drm_bridge` with a
/// positive reference count.
#[repr(transparent)]
pub struct Bridge(Opaque<bindings::drm_bridge>);

impl Bridge {
    /// Creates a reference from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must be a valid, non-null `struct drm_bridge` pointer that remains
    /// valid for the lifetime `'a`.
    pub unsafe fn from_raw<'a>(ptr: *mut bindings::drm_bridge) -> &'a Self {
        // SAFETY: Caller guarantees `ptr` is valid and lives for `'a`.
        unsafe { &*ptr.cast() }
    }

    /// Returns the raw pointer to the underlying `struct drm_bridge`.
    pub fn as_raw(&self) -> *mut bindings::drm_bridge {
        self.0.get()
    }

    /// Called by a kms driver to link the bridge to an encoder's chain. The `previous`
    /// argument specifies the previous bridge in the chain. If `None`, the bridge is
    /// linked directly at the encoder's output. Otherwise it is linked at the
    /// previous bridge's output.
    ///
    /// If non-`None`, the previous bridge must already be attached by a call to this
    /// function.
    ///
    /// The bridge to be attached must have been previously added to the global
    /// bridge list with `drm_bridge_add()`.
    pub fn attach(
        &self,
        encoder: &Encoder,
        previous: Option<&Bridge>,
        flags: AttachFlags,
    ) -> Result {
        // SAFETY: `encoder.as_raw()`, `self.as_raw()` and the `previous` bridge
        // (if any) are valid pointers by their type invariants. On success,
        // `drm_bridge_attach()` takes its own reference on the attached bridge.
        to_result(unsafe {
            bindings::drm_bridge_attach(
                encoder.as_raw(),
                self.as_raw(),
                previous.map_or(null_mut(), |p| p.as_raw()),
                flags.0,
            )
        })
    }

    /// Fill all modes currently valid for the sink into the connector.
    ///
    /// If the bridge supports output modes retrieval, as reported by the
    /// DRM_BRIDGE_OP_MODES bridge ops flag, call &drm_bridge_funcs.get_modes to
    /// fill the connector with all valid modes and return the number of modes
    /// added. Otherwise return 0.
    pub fn get_modes(&self, connector: &Connector) -> Result<i32> {
        // SAFETY: `self.as_raw()` and `connector.as_raw()` are valid pointers
        // by their type invariants. The C function returns the number of modes
        // added, or a negative errno on failure.
        let ret = unsafe { bindings::drm_bridge_get_modes(self.as_raw(), connector.as_raw()) };
        if ret < 0 {
            Err(Error::from_errno(ret))
        } else {
            Ok(ret)
        }
    }

    /// Notify the bridge of a hot plug detection status change.
    ///
    /// Call &drm_bridge_funcs.hpd_notify with the given status, and the
    /// previously registered hot plug detection callback, if any. This function
    /// is meant to be called by bridge drivers, in case of a change in the
    /// output status, and should only be used in combination with
    /// DRM_BRIDGE_OP_HPD.
    pub fn hpd_notify(&self, status: ConnectorStatus) {
        // SAFETY: `self.as_raw()` is a valid pointer by the type invariants,
        // and `status` maps to a valid `enum drm_connector_status` value.
        unsafe { bindings::drm_bridge_hpd_notify(self.as_raw(), status as _) }
    }

    /// Read the EDID data of the connected display.
    ///
    /// If the bridge supports output EDID retrieval, as reported by the
    /// DRM_BRIDGE_OP_EDID bridge ops flag, call &drm_bridge_funcs.edid_read to
    /// get the EDID and return it. Otherwise return `None`.
    ///
    /// Ownership of the returned EDID is transferred to the caller; it is
    /// released when the returned [`Edid`] is dropped.
    pub fn edid_read(&self, connector: &Connector) -> Option<Edid> {
        // SAFETY: `self.as_raw()` and `connector.as_raw()` are valid pointers
        // by their type invariants. Ownership of the returned EDID is
        // transferred to us; the caller frees it via `drm_edid_free()`.
        let ptr = unsafe { bindings::drm_bridge_edid_read(self.as_raw(), connector.as_raw()) };
        Edid::from_raw_owned(ptr)
    }

    /// Look up a bridge by device tree node.
    ///
    /// Returns the bridge registered for `node` with its reference count
    /// incremented, or `ENODEV` if no bridge is registered for the node.
    pub fn from_of_node(node: &of::Node) -> Result<ARef<Self>> {
        // SAFETY: `node.as_raw()` is a valid `struct device_node` pointer by
        // the type invariants. The function returns NULL when no bridge is
        // registered for the node, and a bridge with an incremented
        // reference count otherwise.
        let ptr = unsafe { bindings::of_drm_find_and_get_bridge(node.as_raw().cast_mut()) };
        if ptr.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: `ptr` is non-null and we own the reference count taken by
        // the lookup; the new `ARef` takes it over.
        Ok(unsafe { ARef::from_raw(NonNull::new_unchecked(ptr.cast())) })
    }
}

// SAFETY: By the type invariants, this type is always refcounted.
unsafe impl AlwaysRefCounted for Bridge {
    fn inc_ref(&self) {
        // SAFETY: The type invariant guarantees the pointer is valid.
        unsafe { bindings::drm_bridge_get(self.as_raw()) };
    }

    unsafe fn dec_ref(obj: NonNull<Self>) {
        // SAFETY: The existence of `obj` guarantees the refcount is positive.
        unsafe { bindings::drm_bridge_put(obj.cast().as_ptr()) };
    }
}
