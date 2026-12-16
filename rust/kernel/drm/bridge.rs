// SPDX-License-Identifier: GPL-2.0

//! DRM bridge abstractions.
//!
//! C header: [`include/drm/drm_bridge.h`](srctree/include/drm/drm_bridge.h)

use crate::{
    bindings,
    device::Device,
    drm::{
        connector::{Connector, ConnectorStatus, ConnectorType},
        edid::Edid,
        encoder::Encoder,
    },
    error::{from_err_ptr, to_result},
    of,
    prelude::*,
    sync::aref::{ARef, AlwaysRefCounted},
    types::Opaque,
};
use core::marker::PhantomData;
use core::mem::{offset_of, ManuallyDrop, MaybeUninit};
use core::ops::BitOr;
use core::ptr::{null, null_mut, NonNull};
use pin_init::zeroed;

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

/// Hardware support status of a mode.
///
/// This enum is used to filter out modes not supported by the driver/hardware
/// combination.
///
/// C header: [`include/drm/drm_modes.h`](srctree/include/drm/drm_modes.h)
#[repr(i32)]
pub enum ModeStatus {
    /// Mode OK.
    Ok = 0,
    /// Horizontal sync out of range.
    Hsync = 1,
    /// Vertical sync out of range.
    Vsync = 2,
    /// Mode has illegal horizontal timings.
    HIllegal = 3,
    /// Mode has illegal vertical timings.
    VIllegal = 4,
    /// Requires an unsupported linepitch.
    BadWidth = 5,
    /// No mode with a matching name.
    Nomode = 6,
    /// Interlaced mode not supported.
    NoInterlace = 7,
    /// Doublescan mode not supported.
    NoDoublescan = 8,
    /// Multiscan mode not supported.
    NoVscan = 9,
    /// Insufficient video memory.
    Mem = 10,
    /// Mode width too large for specified virtual size.
    VirtualX = 11,
    /// Mode height too large for specified virtual size.
    VirtualY = 12,
    /// Insufficient video memory given virtual size.
    MemVirt = 13,
    /// No fixed clock available.
    Noclock = 14,
    /// Clock required is too high.
    ClockHigh = 15,
    /// Clock required is too low.
    ClockLow = 16,
    /// Clock/mode isn't in a `ClockRange`.
    ClockRange = 17,
    /// Horizontal timing was out of range.
    BadHvalue = 18,
    /// Vertical timing was out of range.
    BadVvalue = 19,
    /// VScan value out of range.
    BadVscan = 20,
    /// Horizontal sync too narrow.
    HsyncNarrow = 21,
    /// Horizontal sync too wide.
    HsyncWide = 22,
    /// Horizontal blanking too narrow.
    HblankNarrow = 23,
    /// Horizontal blanking too wide.
    HblankWide = 24,
    /// Vertical sync too narrow.
    VsyncNarrow = 25,
    /// Vertical sync too wide.
    VsyncWide = 26,
    /// Vertical blanking too narrow.
    VblankNarrow = 27,
    /// Vertical blanking too wide.
    VblankWide = 28,
    /// Exceeds panel dimensions.
    Panel = 29,
    /// Width too large for interlaced mode.
    InterlaceWidth = 30,
    /// Only one width is supported.
    OneWidth = 31,
    /// Only one height is supported.
    OneHeight = 32,
    /// Only one resolution is supported.
    OneSize = 33,
    /// Monitor doesn't accept reduced blanking.
    NoReduced = 34,
    /// Stereo modes not supported.
    NoStereo = 35,
    /// YCbCr 4:2:0 modes not supported.
    No420 = 36,
    /// Mode has become stale.
    Stale = -3,
    /// Unspecified reason.
    Bad = -2,
    /// Error condition.
    Error = -1,
}

impl TryFrom<i32> for ModeStatus {
    type Error = Error;

    fn try_from(v: i32) -> Result<Self> {
        match v {
            0 => Ok(Self::Ok),
            1 => Ok(Self::Hsync),
            2 => Ok(Self::Vsync),
            3 => Ok(Self::HIllegal),
            4 => Ok(Self::VIllegal),
            5 => Ok(Self::BadWidth),
            6 => Ok(Self::Nomode),
            7 => Ok(Self::NoInterlace),
            8 => Ok(Self::NoDoublescan),
            9 => Ok(Self::NoVscan),
            10 => Ok(Self::Mem),
            11 => Ok(Self::VirtualX),
            12 => Ok(Self::VirtualY),
            13 => Ok(Self::MemVirt),
            14 => Ok(Self::Noclock),
            15 => Ok(Self::ClockHigh),
            16 => Ok(Self::ClockLow),
            17 => Ok(Self::ClockRange),
            18 => Ok(Self::BadHvalue),
            19 => Ok(Self::BadVvalue),
            20 => Ok(Self::BadVscan),
            21 => Ok(Self::HsyncNarrow),
            22 => Ok(Self::HsyncWide),
            23 => Ok(Self::HblankNarrow),
            24 => Ok(Self::HblankWide),
            25 => Ok(Self::VsyncNarrow),
            26 => Ok(Self::VsyncWide),
            27 => Ok(Self::VblankNarrow),
            28 => Ok(Self::VblankWide),
            29 => Ok(Self::Panel),
            30 => Ok(Self::InterlaceWidth),
            31 => Ok(Self::OneWidth),
            32 => Ok(Self::OneHeight),
            33 => Ok(Self::OneSize),
            34 => Ok(Self::NoReduced),
            35 => Ok(Self::NoStereo),
            36 => Ok(Self::No420),
            -3 => Ok(Self::Stale),
            -2 => Ok(Self::Bad),
            -1 => Ok(Self::Error),
            _ => Err(EINVAL),
        }
    }
}

/// Display information (`struct drm_display_info`).
///
/// # Invariants
///
/// The inner pointer is always a valid, non-null pointer to a `struct
/// drm_display_info`.
#[repr(transparent)]
pub struct DisplayInfo(Opaque<bindings::drm_display_info>);

impl DisplayInfo {
    /// Creates a reference to a [`DisplayInfo`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must be a valid, non-null `struct drm_display_info` pointer that
    /// remains valid for at least the lifetime `'a`.
    pub(crate) unsafe fn from_raw<'a>(ptr: *mut bindings::drm_display_info) -> &'a Self {
        // SAFETY: Caller guarantees `ptr` is valid and lives for `'a`.
        unsafe { &*ptr.cast() }
    }
}

/// A DRM display mode (`struct drm_display_mode`).
///
/// # Invariants
///
/// The inner pointer is always a valid, non-null pointer to a `struct
/// drm_display_mode`.
#[repr(transparent)]
pub struct DisplayMode(Opaque<bindings::drm_display_mode>);

impl DisplayMode {
    /// Creates a reference to a [`DisplayMode`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must be a valid, non-null `struct drm_display_mode` pointer that
    /// remains valid for at least the lifetime `'a`.
    pub(crate) unsafe fn from_raw<'a>(ptr: *mut bindings::drm_display_mode) -> &'a Self {
        // SAFETY: Caller guarantees `ptr` is valid and lives for `'a`.
        unsafe { &*ptr.cast() }
    }

    /// Returns the dot clock frequency in kHz.
    pub fn clock(&self) -> i32 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).clock }
    }

    /// Returns the horizontal display resolution.
    pub fn hdisplay(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).hdisplay }
    }

    /// Returns the horizontal sync start position.
    pub fn hsync_start(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).hsync_start }
    }

    /// Returns the horizontal sync end position.
    pub fn hsync_end(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).hsync_end }
    }

    /// Returns the horizontal total size.
    pub fn htotal(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).htotal }
    }

    /// Returns the vertical display resolution.
    pub fn vdisplay(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).vdisplay }
    }

    /// Returns the vertical sync start position.
    pub fn vsync_start(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).vsync_start }
    }

    /// Returns the vertical sync end position.
    pub fn vsync_end(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).vsync_end }
    }

    /// Returns the vertical total size.
    pub fn vtotal(&self) -> u16 {
        // SAFETY: The inner pointer is valid per the type invariants.
        unsafe { (*self.0.get()).vtotal }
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
    /// Allocates and initialises a new bridge, together with its driver
    /// data.
    ///
    /// The bridge is allocated with `devm_drm_bridge_alloc()` semantics: the
    /// initial reference count is dropped when `dev` is unbound, and `T` is
    /// dropped at that point too. Use [`Registration::register`] to add the
    /// bridge to the global bridge registry.
    pub fn new<T: BridgeFuncs>(dev: &Device, data: T, type_: ConnectorType) -> Result<ARef<Self>> {
        // SAFETY: `dev` is valid by its type invariants;
        // `BridgeFuncsVTable::build()` returns a valid, static
        // `drm_bridge_funcs` pointer.
        let container = from_err_ptr(unsafe {
            bindings::__devm_drm_bridge_alloc(
                dev.as_raw(),
                core::mem::size_of::<BridgeContainer<T>>(),
                offset_of!(BridgeContainer<T>, bridge),
                BridgeFuncsVTable::<T>::build(),
            )
        })? as *mut BridgeContainer<T>;

        // SAFETY: `container` is a valid pointer to the block allocated by
        // `__devm_drm_bridge_alloc`, whose `data` field has not been
        // initialised yet.
        unsafe {
            core::ptr::write(
                core::ptr::addr_of_mut!((*container).data),
                ManuallyDrop::new(data),
            );
        };

        // SAFETY:
        // - `dev.as_raw()` is a pointer to a valid and bound device.
        // - `container.cast()` is a valid pointer to the initialised
        //   `BridgeContainer<T>`.
        to_result(unsafe {
            // `devm_add_action_or_reset` calls `drop_bridge_data` on failure,
            // so `data` is dropped even if this registration fails.
            // Registering after `__devm_drm_bridge_alloc` ensures devres LIFO
            // order: `drop_bridge_data` runs before the initial bridge
            // reference is dropped, and thus before the container is freed.
            bindings::devm_add_action_or_reset(
                dev.as_raw(),
                Some(drop_bridge_data::<T>),
                container.cast(),
            )
        })?;

        // SAFETY: `__devm_drm_bridge_alloc` was successful, hence `raw` points
        // to the initialised `drm_bridge` at the given offset in the block.
        let raw = unsafe {
            (container as *mut u8)
                .add(offset_of!(BridgeContainer<T>, bridge))
                .cast::<bindings::drm_bridge>()
        };

        // SAFETY: `raw` is valid per the above; the three fields are
        // expected to be filled by the driver before registration.
        unsafe {
            (*raw).of_node =
                of::Node::from_device(dev).map_or(null_mut(), |n| n.as_raw().cast_mut());
            (*raw).ops = BridgeFuncsVTable::<T>::ops();
            (*raw).type_ = type_ as i32;
        }

        // SAFETY: `__devm_drm_bridge_alloc` was successful, hence `raw` is
        // valid and the refcount is non-zero.
        Ok(unsafe { ARef::from_raw(NonNull::new_unchecked(raw.cast())) })
    }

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

/// Operations implemented by a DRM bridge driver.
///
/// Implement this trait to provide a DRM bridge driver and its callbacks. Use
/// [`Bridge::new`] to allocate the bridge, passing the driver data as `T`.
///
/// The atomic hooks do not expose the `struct drm_atomic_state` parameter in
/// this version of the abstraction; the state passed by the DRM core is
/// dropped by the trampolines.
///
/// C header: [`include/drm/drm_bridge.h`](srctree/include/drm/drm_bridge.h)
#[vtable]
pub trait BridgeFuncs {
    /// This callback is invoked whenever our bridge is being attached to a
    /// [`Encoder`]. The flags argument tunes the behaviour of the attach
    /// operation (see DRM_BRIDGE_ATTACH_*).
    fn attach(&self, _bridge: &Bridge, _encoder: &Encoder, _flags: AttachFlags) -> Result {
        Ok(())
    }

    /// This callback is invoked whenever our bridge is being detached from a
    /// [`Encoder`].
    fn detach(&self, _bridge: &Bridge) {}

    /// This callback is used to check if a specific mode is valid in this
    /// bridge. This should be implemented if the bridge has some sort of
    /// restriction in the modes it can display. For example, a given bridge
    /// may be responsible to set a clock value. If the clock can not
    /// produce all the values for the available modes then this callback
    /// can be used to restrict the number of modes to only the ones that
    /// can be displayed.
    fn mode_valid(&self, _bridge: &Bridge, _info: &DisplayInfo, _mode: &DisplayMode) -> ModeStatus {
        ModeStatus::Ok
    }

    /// This callback is used to validate and adjust a mode. The parameter
    /// mode is the display mode that should be fed to the next element in
    /// the display chain, either the final &drm_connector or the next
    /// &drm_bridge. The parameter adjusted_mode is the input mode the bridge
    /// requires. It can be modified by this callback and does not need to
    /// match mode. See also &drm_crtc_state.adjusted_mode for more details.
    ///
    /// This is the only hook that allows a bridge to reject a modeset. If
    /// this function passes all other callbacks must succeed for this
    /// configuration.
    fn mode_fixup(
        &self,
        _bridge: &Bridge,
        _mode: &DisplayMode,
        _adjusted_mode: &DisplayMode,
    ) -> Result {
        Ok(())
    }

    /// This callback should set the given mode on the bridge. It is called
    /// after the @mode_set callback for the preceding element in the display
    /// pipeline has been called already. If the bridge is the first element
    /// then this would be &drm_encoder_helper_funcs.mode_set. The display
    /// pipe (i.e. clocks and timing signals) is off when this function is
    /// called.
    ///
    /// The adjusted_mode parameter is the mode output by the CRTC for the
    /// first bridge in the chain. It can be different from the mode
    /// parameter that contains the desired mode for the connector at the end
    /// of the bridges chain, for instance when the first bridge in the chain
    /// performs scaling. The adjusted mode is mostly useful for the first
    /// bridge in the chain and is likely irrelevant for the other bridges.
    fn mode_set(&self, _bridge: &Bridge, _mode: &DisplayMode, _adjusted_mode: &DisplayMode) {}

    /// This callback should enable the bridge. It is called right before
    /// the preceding element in the display pipe is enabled. If the
    /// preceding element is a bridge this means it's called before that
    /// bridge's @atomic_pre_enable or @pre_enable function. If the preceding
    /// element is a [`Encoder`] it's called right before the encoder's
    /// &drm_encoder_helper_funcs.atomic_enable hook.
    ///
    /// The display pipe (i.e. clocks and timing signals) feeding this bridge
    /// will not yet be running when this callback is called. The bridge must
    /// not enable the display link feeding the next bridge in the chain (if
    /// there is one) when this callback is called.
    fn atomic_pre_enable(&self, _bridge: &Bridge) {}

    /// This callback should enable the bridge. It is called right after the
    /// preceding element in the display pipe is enabled. If the preceding
    /// element is a bridge this means it's called after that bridge's
    /// @atomic_enable or @enable function. If the preceding element is a
    /// [`Encoder`] it's called right after the encoder's
    /// &drm_encoder_helper_funcs.atomic_enable hook.
    ///
    /// The display pipe (i.e. clocks and timing signals) feeding this bridge
    /// is running when this callback is called. The bridge must not enable
    /// the display link feeding the next element in the chain (if there is
    /// one) before this callback is called.
    fn atomic_enable(&self, _bridge: &Bridge) {}

    /// This callback should disable the bridge. It is called right before the
    /// preceding element in the display pipe is disabled. If the preceding
    /// element is a bridge this means it's called before that bridge's
    /// @atomic_disable or @disable function. If the preceding element is a
    /// [`Encoder`] it's called right before the encoder's
    /// &drm_encoder_helper_funcs.atomic_disable hook.
    ///
    /// The bridge must not disable the display link feeding the next element
    /// in the chain (if there is one) before this callback is called.
    fn atomic_disable(&self, _bridge: &Bridge) {}

    /// This callback should disable the bridge. It is called right after the
    /// preceding element in the display pipe is disabled. If the preceding
    /// element is a bridge this means it's called after that bridge's
    /// @atomic_disable or @disable function. If the preceding element is a
    /// [`Encoder`] it's called right after the encoder's
    /// &drm_encoder_helper_funcs.atomic_disable hook.
    ///
    /// The display pipe (i.e. clocks and timing signals) feeding this bridge
    /// is off when this callback is called.
    fn atomic_post_disable(&self, _bridge: &Bridge) {}

    /// Fill all modes currently valid for the sink into the connector.
    ///
    /// This callback is optional. Bridges that implement it shall set the
    /// DRM_BRIDGE_OP_MODES flag in their &drm_bridge->ops (this is done
    /// automatically by the abstraction).
    ///
    /// The connector parameter shall be used for the sole purpose of filling
    /// modes, and shall not be stored internally by bridge drivers for future
    /// usage.
    ///
    /// Returns the number of modes added by calling drm_mode_probed_add().
    fn get_modes(&self, _bridge: &Bridge, _connector: &Connector) -> Result<i32> {
        Ok(0)
    }

    /// Read the EDID data of the connected display.
    ///
    /// This callback is the preferred way of reporting mode information for a
    /// display connected to the bridge output. Bridges that support reading
    /// EDID shall implement this callback and leave the `get_modes` callback
    /// unimplemented.
    ///
    /// The caller of this operation shall first verify the output connection
    /// status and refrain from reading EDID from a disconnected output.
    ///
    /// Returns a newly allocated [`Edid`] on success, or `None` otherwise.
    /// Ownership of the returned EDID is transferred to the DRM core.
    fn edid_read(&self, _bridge: &Bridge, _connector: &Connector) -> Option<Edid> {
        None
    }

    /// Detect if the bridge is connected to a sink.
    ///
    /// This callback is optional. Bridges that implement it shall set the
    /// DRM_BRIDGE_OP_DETECT flag in their &drm_bridge->ops (this is done
    /// automatically by the abstraction).
    fn detect(&self, _bridge: &Bridge, _connector: &Connector) -> ConnectorStatus {
        ConnectorStatus::Unknown
    }

    /// This callback should enable hot plug detection for the bridge. It is
    /// called when hot plug detection is desired for the bridge, for example
    /// after enabling hot plug detection in a upstream driver.
    ///
    /// Bridges that implement it shall set the DRM_BRIDGE_OP_HPD flag in
    /// their &drm_bridge->ops (this is done automatically by the
    /// abstraction).
    fn hpd_enable(&self, _bridge: &Bridge) {}

    /// This callback should disable hot plug detection for the bridge. It is
    /// called when hot plug detection is not desired for the bridge anymore,
    /// for example before disabling hot plug detection in a upstream driver.
    fn hpd_disable(&self, _bridge: &Bridge) {}

    /// Notify the bridge of a hot plug detection status change.
    ///
    /// This callback is optional and may be implemented by bridges that need
    /// to be notified of display connection or disconnection for internal
    /// reasons. One use case is to reset the internal state of CEC
    /// controllers for HDMI bridges.
    fn hpd_notify(&self, _bridge: &Bridge, _connector: &Connector, _status: ConnectorStatus) {}
}

// Outer allocation layout used by `Bridge::new`.
//
// `__devm_drm_bridge_alloc` allocates a block of
// `size_of::<BridgeContainer<T>>()` bytes, places `struct drm_bridge` at
// `offset_of!(BridgeContainer<T>, bridge)`, and stores the block's base
// address in `bridge->container`.
//
// Lifetime:
//   1. `__devm_drm_bridge_alloc` registers a devres action that drops the
//      bridge's initial reference count when the device is unbound.
//   2. A devres action registered right after allocation calls `drop_in_place`
//      on the `data` field (T's destructor) when the device is unbound.
//   3. `__drm_bridge_free` calls `kfree(bridge->container)` when the kref
//      hits zero, freeing the entire block.
//
// `data` is `ManuallyDrop<T>` so that Rust does not implicitly drop it; the
// devres action owns the destructor call. Devres LIFO order guarantees that
// `drop_bridge_data` runs before the initial reference is dropped, so `T` is
// always dropped before the container is freed.
#[repr(C)]
struct BridgeContainer<T> {
    data: ManuallyDrop<T>,
    bridge: MaybeUninit<bindings::drm_bridge>,
}

// Devres action: run T's destructor before the container is freed.
//
// # Safety
//
// `ptr` must be the base of a live `BridgeContainer<T>` whose `data` field
// was initialised by `Bridge::new` and has not yet been dropped.
unsafe extern "C" fn drop_bridge_data<T>(ptr: *mut core::ffi::c_void) {
    // SAFETY: Caller guarantees `ptr` is the base of a live
    // `BridgeContainer<T>` with an initialised `data` field. `data` is at
    // offset 0, so `ptr as *mut T` is valid.
    unsafe { core::ptr::drop_in_place(ptr as *mut T) };
}

/// A vtable for the DRM core to interact with a bridge driver.
///
/// A `bindings::drm_bridge_funcs` vtable is constructed from pointers to the
/// `extern "C"` functions of this struct, exposed through
/// `BridgeFuncsVTable::VTABLE`.
///
/// For general documentation of these methods, see the kernel source
/// documentation related to `struct drm_bridge_funcs` in
/// [`include/drm/drm_bridge.h`](srctree/include/drm/drm_bridge.h).
pub(crate) struct BridgeFuncsVTable<T: BridgeFuncs>(PhantomData<T>);

impl<T: BridgeFuncs> BridgeFuncsVTable<T> {
    // Recover &T from bridge->container.
    //
    // # Safety
    //
    // `bridge` must be a valid pointer to a live `drm_bridge` allocated by
    // `Bridge::new`, whose `container` field points to the base of a live
    // `BridgeContainer<T>` with an initialised `data` field.
    unsafe fn data_from_bridge<'a>(bridge: *mut bindings::drm_bridge) -> &'a T {
        // SAFETY: Caller guarantees `bridge` is valid and `bridge->container`
        // points to the base of a live `BridgeContainer<T>` with an
        // initialised `data` field. `data` is at offset 0, so
        // `container as *const T` is valid.
        unsafe { &*((*bridge).container as *const T) }
    }

    unsafe extern "C" fn attach_callback(
        bridge: *mut bindings::drm_bridge,
        encoder: *mut bindings::drm_encoder,
        flags: bindings::drm_bridge_attach_flags,
    ) -> i32 {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `encoder` is a valid `drm_encoder` pointer per the callback
        // contract.
        let encoder_ref = unsafe { Encoder::from_raw(encoder) };
        match T::attach(data, bridge_ref, encoder_ref, AttachFlags(flags)) {
            Ok(()) => 0,
            Err(e) => e.to_errno(),
        }
    }

    unsafe extern "C" fn detach_callback(bridge: *mut bindings::drm_bridge) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::detach(data, bridge_ref);
    }

    unsafe extern "C" fn mode_valid_callback(
        bridge: *mut bindings::drm_bridge,
        info: *const bindings::drm_display_info,
        mode: *const bindings::drm_display_mode,
    ) -> bindings::drm_mode_status {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `info`is a valid pointer supplied by the DRM core for the
        // duration of the callback.
        let info_ref = unsafe { DisplayInfo::from_raw(info.cast_mut()) };
        // SAFETY: `mode`is a valid pointer supplied by the DRM core for the
        // duration of the callback.
        let mode_ref = unsafe { DisplayMode::from_raw(mode.cast_mut()) };
        T::mode_valid(data, bridge_ref, info_ref, mode_ref) as bindings::drm_mode_status
    }

    unsafe extern "C" fn mode_fixup_callback(
        bridge: *mut bindings::drm_bridge,
        mode: *const bindings::drm_display_mode,
        adjusted_mode: *mut bindings::drm_display_mode,
    ) -> bool {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `mode`is a valid pointer supplied by the DRM core for the
        // duration of the callback.
        let mode_ref = unsafe { DisplayMode::from_raw(mode.cast_mut()) };
        // SAFETY: `adjusted_mode`is a valid pointer supplied by the DRM core
        // for the duration of the callback.
        let adjusted_ref = unsafe { DisplayMode::from_raw(adjusted_mode) };
        T::mode_fixup(data, bridge_ref, mode_ref, adjusted_ref).is_ok()
    }

    unsafe extern "C" fn mode_set_callback(
        bridge: *mut bindings::drm_bridge,
        mode: *const bindings::drm_display_mode,
        adjusted_mode: *const bindings::drm_display_mode,
    ) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `mode`is a valid pointer supplied by the DRM core for the
        // duration of the callback.
        let mode_ref = unsafe { DisplayMode::from_raw(mode.cast_mut()) };
        // SAFETY: `adjusted_mode`is a valid pointer supplied by the DRM core
        // for the duration of the callback.
        let adjusted_ref = unsafe { DisplayMode::from_raw(adjusted_mode.cast_mut()) };
        T::mode_set(data, bridge_ref, mode_ref, adjusted_ref);
    }

    unsafe extern "C" fn atomic_pre_enable_callback(
        bridge: *mut bindings::drm_bridge,
        _state: *mut bindings::drm_atomic_commit,
    ) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::atomic_pre_enable(data, bridge_ref);
    }

    unsafe extern "C" fn atomic_enable_callback(
        bridge: *mut bindings::drm_bridge,
        _state: *mut bindings::drm_atomic_commit,
    ) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::atomic_enable(data, bridge_ref);
    }

    unsafe extern "C" fn atomic_disable_callback(
        bridge: *mut bindings::drm_bridge,
        _state: *mut bindings::drm_atomic_commit,
    ) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::atomic_disable(data, bridge_ref);
    }

    unsafe extern "C" fn atomic_post_disable_callback(
        bridge: *mut bindings::drm_bridge,
        _state: *mut bindings::drm_atomic_commit,
    ) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::atomic_post_disable(data, bridge_ref);
    }

    unsafe extern "C" fn get_modes_callback(
        bridge: *mut bindings::drm_bridge,
        connector: *mut bindings::drm_connector,
    ) -> i32 {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `connector` is a valid `drm_connector` pointer supplied by
        // the DRM core for the duration of the callback.
        let connector_ref = unsafe { Connector::from_raw(connector) };
        match T::get_modes(data, bridge_ref, connector_ref) {
            Ok(count) => count,
            Err(e) => e.to_errno(),
        }
    }

    unsafe extern "C" fn edid_read_callback(
        bridge: *mut bindings::drm_bridge,
        connector: *mut bindings::drm_connector,
    ) -> *const bindings::drm_edid {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `connector` is a valid `drm_connector` pointer supplied by
        // the DRM core for the duration of the callback.
        let connector_ref = unsafe { Connector::from_raw(connector) };
        match T::edid_read(data, bridge_ref, connector_ref) {
            Some(edid) => edid.into_raw(),
            None => null(),
        }
    }

    unsafe extern "C" fn detect_callback(
        bridge: *mut bindings::drm_bridge,
        connector: *mut bindings::drm_connector,
    ) -> bindings::drm_connector_status {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `connector` is a valid `drm_connector` pointer supplied by
        // the DRM core for the duration of the callback.
        let connector_ref = unsafe { Connector::from_raw(connector) };
        T::detect(data, bridge_ref, connector_ref) as bindings::drm_connector_status
    }

    unsafe extern "C" fn hpd_enable_callback(bridge: *mut bindings::drm_bridge) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::hpd_enable(data, bridge_ref);
    }

    unsafe extern "C" fn hpd_disable_callback(bridge: *mut bindings::drm_bridge) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        T::hpd_disable(data, bridge_ref);
    }

    unsafe extern "C" fn hpd_notify_callback(
        bridge: *mut bindings::drm_bridge,
        connector: *mut bindings::drm_connector,
        status: bindings::drm_connector_status,
    ) {
        // SAFETY: The C DRM core only invokes callbacks on a live,
        // initialised bridge allocated by `Bridge::new` (see
        // `data_from_bridge`).
        let data = unsafe { Self::data_from_bridge(bridge) };
        // SAFETY: `bridge` is a valid `drm_bridge` pointer per the callback
        // contract.
        let bridge_ref = unsafe { Bridge::from_raw(bridge) };
        // SAFETY: `connector` is a valid `drm_connector` pointer supplied by
        // the DRM core for the duration of the callback.
        let connector_ref = unsafe { Connector::from_raw(connector) };
        // The DRM core only passes valid `enum drm_connector_status` values;
        // `Unknown` is the harmless fallback for an invalid one.
        let status = ConnectorStatus::try_from(status).unwrap_or(ConnectorStatus::Unknown);
        T::hpd_notify(data, bridge_ref, connector_ref, status);
    }

    // The `drm_bridge->ops` flags, derived from which hooks `T` implements.
    //
    // `DRM_BRIDGE_OP_DETECT` iff `detect` is implemented, `DRM_BRIDGE_OP_EDID`
    // iff `edid_read` is implemented, `DRM_BRIDGE_OP_MODES` iff `get_modes` is
    // implemented, and `DRM_BRIDGE_OP_HPD` iff either `hpd_enable` or
    // `hpd_disable` is implemented.
    fn ops() -> bindings::drm_bridge_ops {
        let mut ops: bindings::drm_bridge_ops = 0;

        if T::HAS_DETECT {
            ops |= bindings::drm_bridge_ops_DRM_BRIDGE_OP_DETECT;
        }
        if T::HAS_EDID_READ {
            ops |= bindings::drm_bridge_ops_DRM_BRIDGE_OP_EDID;
        }
        if T::HAS_GET_MODES {
            ops |= bindings::drm_bridge_ops_DRM_BRIDGE_OP_MODES;
        }
        if T::HAS_HPD_ENABLE || T::HAS_HPD_DISABLE {
            ops |= bindings::drm_bridge_ops_DRM_BRIDGE_OP_HPD;
        }

        ops
    }

    const VTABLE: bindings::drm_bridge_funcs = bindings::drm_bridge_funcs {
        attach: if T::HAS_ATTACH {
            Some(Self::attach_callback)
        } else {
            None
        },
        detach: if T::HAS_DETACH {
            Some(Self::detach_callback)
        } else {
            None
        },
        mode_valid: if T::HAS_MODE_VALID {
            Some(Self::mode_valid_callback)
        } else {
            None
        },
        mode_fixup: if T::HAS_MODE_FIXUP {
            Some(Self::mode_fixup_callback)
        } else {
            None
        },
        mode_set: if T::HAS_MODE_SET {
            Some(Self::mode_set_callback)
        } else {
            None
        },
        atomic_pre_enable: if T::HAS_ATOMIC_PRE_ENABLE {
            Some(Self::atomic_pre_enable_callback)
        } else {
            None
        },
        atomic_enable: if T::HAS_ATOMIC_ENABLE {
            Some(Self::atomic_enable_callback)
        } else {
            None
        },
        atomic_disable: if T::HAS_ATOMIC_DISABLE {
            Some(Self::atomic_disable_callback)
        } else {
            None
        },
        atomic_post_disable: if T::HAS_ATOMIC_POST_DISABLE {
            Some(Self::atomic_post_disable_callback)
        } else {
            None
        },
        get_modes: if T::HAS_GET_MODES {
            Some(Self::get_modes_callback)
        } else {
            None
        },
        edid_read: if T::HAS_EDID_READ {
            Some(Self::edid_read_callback)
        } else {
            None
        },
        detect: if T::HAS_DETECT {
            Some(Self::detect_callback)
        } else {
            None
        },
        hpd_enable: if T::HAS_HPD_ENABLE {
            Some(Self::hpd_enable_callback)
        } else {
            None
        },
        hpd_disable: if T::HAS_HPD_DISABLE {
            Some(Self::hpd_disable_callback)
        } else {
            None
        },
        hpd_notify: if T::HAS_HPD_NOTIFY {
            Some(Self::hpd_notify_callback)
        } else {
            None
        },
        atomic_create_state: Some(bindings::drm_atomic_helper_bridge_create_state),
        atomic_duplicate_state: Some(bindings::drm_atomic_helper_bridge_duplicate_state),
        atomic_destroy_state: Some(bindings::drm_atomic_helper_bridge_destroy_state),

        ..zeroed()
    };

    pub(crate) const fn build() -> &'static bindings::drm_bridge_funcs {
        &Self::VTABLE
    }
}

/// A registration of a bridge to the global bridge registry.
pub struct Registration(ARef<Bridge>);

impl Registration {
    /// Registers the bridge with the global bridge registry, making it
    /// discoverable by [`Bridge::from_of_node`].
    pub fn register(bridge: ARef<Bridge>) -> Self {
        // SAFETY: The type invariant guarantees the pointer is valid.
        unsafe { bindings::drm_bridge_add(bridge.as_raw()) };
        Self(bridge)
    }

    /// Returns a reference to the registered bridge.
    pub fn bridge(&self) -> &Bridge {
        &self.0
    }
}

impl Drop for Registration {
    fn drop(&mut self) {
        // SAFETY: The type invariant guarantees the pointer is valid.
        unsafe { bindings::drm_bridge_remove(self.0.as_raw()) };
    }
}

#[cfg(CONFIG_RUST_DRM_BRIDGE_KUNIT_TEST)]
#[macros::kunit_tests(rust_kernel_drm_bridge)]
mod tests {
    use super::*;
    use core::mem::{align_of, offset_of, size_of, ManuallyDrop, MaybeUninit};

    struct TestData {
        _ptr: *const u8,
        _byte: u8,
    }

    #[test]
    fn bridge_container_layout() {
        assert_eq!(offset_of!(BridgeContainer<TestData>, data), 0);

        assert_eq!(size_of::<ManuallyDrop<TestData>>(), size_of::<TestData>());

        let bridge_offset = offset_of!(BridgeContainer<TestData>, bridge);
        assert_eq!(
            bridge_offset % align_of::<MaybeUninit<bindings::drm_bridge>>(),
            0
        );

        assert!(
            size_of::<BridgeContainer<TestData>>()
                >= bridge_offset + size_of::<bindings::drm_bridge>()
        );
    }

    #[test]
    fn connector_type() {
        // Test valid values.
        assert!(matches!(
            ConnectorType::try_from(0),
            Ok(ConnectorType::Unknown)
        ));
        assert!(matches!(
            ConnectorType::try_from(10),
            Ok(ConnectorType::DisplayPort)
        ));
        assert!(matches!(
            ConnectorType::try_from(14),
            Ok(ConnectorType::eDP)
        ));
        assert!(matches!(
            ConnectorType::try_from(16),
            Ok(ConnectorType::DSI)
        ));
        assert!(matches!(
            ConnectorType::try_from(20),
            Ok(ConnectorType::USB)
        ));

        // Test invalid values.
        assert!(ConnectorType::try_from(21).is_err());
    }

    #[test]
    fn connector_status() {
        // Test valid values.
        assert!(matches!(
            ConnectorStatus::try_from(1),
            Ok(ConnectorStatus::Connected)
        ));
        assert!(matches!(
            ConnectorStatus::try_from(2),
            Ok(ConnectorStatus::Disconnected)
        ));
        assert!(matches!(
            ConnectorStatus::try_from(3),
            Ok(ConnectorStatus::Unknown)
        ));

        // Test invalid values.
        assert!(ConnectorStatus::try_from(0).is_err());
        assert!(ConnectorStatus::try_from(4).is_err());
    }

    #[test]
    fn mode_status() {
        // Test valid values.
        assert!(matches!(ModeStatus::try_from(0), Ok(ModeStatus::Ok)));
        assert!(matches!(ModeStatus::try_from(1), Ok(ModeStatus::Hsync)));
        assert!(matches!(ModeStatus::try_from(36), Ok(ModeStatus::No420)));
        assert!(matches!(ModeStatus::try_from(-3), Ok(ModeStatus::Stale)));
        assert!(matches!(ModeStatus::try_from(-2), Ok(ModeStatus::Bad)));
        assert!(matches!(ModeStatus::try_from(-1), Ok(ModeStatus::Error)));

        // Test invalid values.
        assert!(ModeStatus::try_from(37).is_err());
        assert!(ModeStatus::try_from(-4).is_err());
    }

    struct NoOps;
    #[vtable]
    impl BridgeFuncs for NoOps {}

    struct DetectOnly;
    #[vtable]
    impl BridgeFuncs for DetectOnly {
        fn detect(&self, _bridge: &Bridge, _connector: &Connector) -> ConnectorStatus {
            ConnectorStatus::Connected
        }
    }

    struct AllOps;
    #[vtable]
    impl BridgeFuncs for AllOps {
        fn detect(&self, _bridge: &Bridge, _connector: &Connector) -> ConnectorStatus {
            ConnectorStatus::Connected
        }

        fn edid_read(&self, _bridge: &Bridge, _connector: &Connector) -> Option<Edid> {
            None
        }

        fn get_modes(&self, _bridge: &Bridge, _connector: &Connector) -> Result<i32> {
            Ok(0)
        }

        fn hpd_enable(&self, _bridge: &Bridge) {}

        fn hpd_disable(&self, _bridge: &Bridge) {}
    }

    #[test]
    fn ops_flags() {
        assert_eq!(BridgeFuncsVTable::<NoOps>::ops(), 0);

        assert_eq!(
            BridgeFuncsVTable::<DetectOnly>::ops(),
            bindings::drm_bridge_ops_DRM_BRIDGE_OP_DETECT
        );

        assert_eq!(
            BridgeFuncsVTable::<AllOps>::ops(),
            bindings::drm_bridge_ops_DRM_BRIDGE_OP_DETECT
                | bindings::drm_bridge_ops_DRM_BRIDGE_OP_EDID
                | bindings::drm_bridge_ops_DRM_BRIDGE_OP_MODES
                | bindings::drm_bridge_ops_DRM_BRIDGE_OP_HPD
        );
    }
}
