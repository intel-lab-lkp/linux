// SPDX-License-Identifier: GPL-2.0

//! DRM connector abstractions.
//!
//! C header: [`include/drm/drm_connector.h`](srctree/include/drm/drm_connector.h)

use crate::{bindings, prelude::*, types::Opaque};

/// A DRM connector (`struct drm_connector`).
///
/// # Invariants
///
/// The inner pointer is always a valid, non-null pointer to a `struct drm_connector`.
#[repr(transparent)]
pub struct Connector(Opaque<bindings::drm_connector>);

impl Connector {
    /// Creates a reference to a [`Connector`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must be a valid, non-null pointer to a `struct drm_connector` that
    /// remains valid for at least the lifetime `'a`.
    pub unsafe fn from_raw<'a>(ptr: *mut bindings::drm_connector) -> &'a Self {
        // SAFETY: Caller guarantees `ptr` is valid and lives for `'a`.
        unsafe { &*ptr.cast() }
    }

    /// Returns the raw pointer to the underlying `struct drm_connector`.
    pub fn as_raw(&self) -> *mut bindings::drm_connector {
        self.0.get()
    }
}

/// This enum is used to track the connector status.
///
/// C header: [`include/drm/drm_connector.h`](srctree/include/drm/drm_connector.h)
#[repr(u32)]
pub enum ConnectorStatus {
    /// The connector is definitely connected to a sink device, and can be enabled.
    Connected = 1,
    /// The connector isn't connected to a sink device which can be autodetect.
    /// For digital outputs like DP or HDMI (which can be realiable probed) this
    /// means there's really nothing there. It is driver-dependent whether a
    /// connector with this status can be lit up or not.
    Disconnected = 2,
    /// The connector's status could not be reliably detected. This happens when
    /// probing would either cause flicker (like load-detection when the connector
    /// is in use), or when a hardware resource isn't available (like when
    /// load-detection needs a free CRTC). It should be possible to light up the
    /// connector with one of the listed fallback modes. For default configuration
    /// userspace should only try to light up connectors with unknown status when
    /// there's no connector with [Connected].
    Unknown = 3,
}

impl TryFrom<u32> for ConnectorStatus {
    type Error = Error;
    fn try_from(v: u32) -> Result<Self> {
        match v {
            1 => Ok(Self::Connected),
            2 => Ok(Self::Disconnected),
            3 => Ok(Self::Unknown),
            _ => Err(EINVAL),
        }
    }
}

/// The type of a DRM connector.
///
/// Mirrors the `DRM_MODE_CONNECTOR_*` defines in
/// [`include/uapi/drm/drm_mode.h`](srctree/include/uapi/drm/drm_mode.h).
#[repr(u32)]
pub enum ConnectorType {
    /// Unknown connector type (`DRM_MODE_CONNECTOR_Unknown`).
    Unknown = 0,
    /// VGA connector (`DRM_MODE_CONNECTOR_VGA`).
    VGA = 1,
    /// DVI-I connector (`DRM_MODE_CONNECTOR_DVII`).
    DVII = 2,
    /// DVI-D connector (`DRM_MODE_CONNECTOR_DVID`).
    DVID = 3,
    /// DVI-A connector (`DRM_MODE_CONNECTOR_DVIA`).
    DVIA = 4,
    /// Composite connector (`DRM_MODE_CONNECTOR_Composite`).
    Composite = 5,
    /// S-Video connector (`DRM_MODE_CONNECTOR_SVIDEO`).
    SVIDEO = 6,
    /// LVDS connector (`DRM_MODE_CONNECTOR_LVDS`).
    LVDS = 7,
    /// Component connector (`DRM_MODE_CONNECTOR_Component`).
    Component = 8,
    /// 9-pin DIN connector (`DRM_MODE_CONNECTOR_9PinDIN`).
    NinePinDin = 9,
    /// DisplayPort connector (`DRM_MODE_CONNECTOR_DisplayPort`).
    DisplayPort = 10,
    /// HDMI type A connector (`DRM_MODE_CONNECTOR_HDMIA`).
    HDMIA = 11,
    /// HDMI type B connector (`DRM_MODE_CONNECTOR_HDMIB`).
    HDMIB = 12,
    /// TV connector (`DRM_MODE_CONNECTOR_TV`).
    TV = 13,
    /// Embedded DisplayPort connector (`DRM_MODE_CONNECTOR_eDP`).
    #[allow(non_camel_case_types)]
    eDP = 14,
    /// Virtual connector (`DRM_MODE_CONNECTOR_VIRTUAL`).
    Virtual = 15,
    /// MIPI DSI connector (`DRM_MODE_CONNECTOR_DSI`).
    DSI = 16,
    /// DPI connector (`DRM_MODE_CONNECTOR_DPI`).
    DPI = 17,
    /// Writeback connector (`DRM_MODE_CONNECTOR_WRITEBACK`).
    Writeback = 18,
    /// SPI connector (`DRM_MODE_CONNECTOR_SPI`).
    SPI = 19,
    /// USB connector (`DRM_MODE_CONNECTOR_USB`).
    USB = 20,
}

impl TryFrom<u32> for ConnectorType {
    type Error = Error;

    fn try_from(v: u32) -> Result<Self> {
        match v {
            0 => Ok(Self::Unknown),
            1 => Ok(Self::VGA),
            2 => Ok(Self::DVII),
            3 => Ok(Self::DVID),
            4 => Ok(Self::DVIA),
            5 => Ok(Self::Composite),
            6 => Ok(Self::SVIDEO),
            7 => Ok(Self::LVDS),
            8 => Ok(Self::Component),
            9 => Ok(Self::NinePinDin),
            10 => Ok(Self::DisplayPort),
            11 => Ok(Self::HDMIA),
            12 => Ok(Self::HDMIB),
            13 => Ok(Self::TV),
            14 => Ok(Self::eDP),
            15 => Ok(Self::Virtual),
            16 => Ok(Self::DSI),
            17 => Ok(Self::DPI),
            18 => Ok(Self::Writeback),
            19 => Ok(Self::SPI),
            20 => Ok(Self::USB),
            _ => Err(EINVAL),
        }
    }
}
