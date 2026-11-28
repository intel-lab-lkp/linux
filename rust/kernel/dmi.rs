// SPDX-License-Identifier: GPL-2.0

//! Abstractions for DMI (Desktop Management Interface).
//!
//! C header: [`include/linux/dmi.h`](srctree/include/linux/dmi.h)

use crate::{
    bindings,
    prelude::*, //
};

/// Corresponds to each DMI identifier type from [`enum dmi_field`] that is valid to
/// pass to [`dmi_get_system_info`].
///
/// # Invariants
///
/// - Each variant must be a valid variant of [`enum dmi_field`] with value less than
///   `DMI_STRING_MAX`.
///
/// [`enum dmi_field`]: srctree/include/linux/device-id/dmi.h
/// [`dmi_get_system_info`]: srctree/include/linux/dmi.h
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[expect(missing_docs, reason = "C version of these consts are undocumented")]
// NOTE: `DMI_NONE` is intentionally excluded here, as it's a sentinel value
// that is not useful to pass to the Rust version of `dmi_get_system_info` (always
// returns null).
pub enum SystemInfoField {
    BiosVendor = bindings::dmi_field_DMI_BIOS_VENDOR,
    BiosVersion = bindings::dmi_field_DMI_BIOS_VERSION,
    BiosDate = bindings::dmi_field_DMI_BIOS_DATE,
    BiosRelease = bindings::dmi_field_DMI_BIOS_RELEASE,
    EcFirmwareRelease = bindings::dmi_field_DMI_EC_FIRMWARE_RELEASE,
    SysVendor = bindings::dmi_field_DMI_SYS_VENDOR,
    ProductName = bindings::dmi_field_DMI_PRODUCT_NAME,
    ProductVersion = bindings::dmi_field_DMI_PRODUCT_VERSION,
    ProductSerial = bindings::dmi_field_DMI_PRODUCT_SERIAL,
    ProductUuid = bindings::dmi_field_DMI_PRODUCT_UUID,
    ProductSku = bindings::dmi_field_DMI_PRODUCT_SKU,
    ProductFamily = bindings::dmi_field_DMI_PRODUCT_FAMILY,
    BoardVendor = bindings::dmi_field_DMI_BOARD_VENDOR,
    BoardName = bindings::dmi_field_DMI_BOARD_NAME,
    BoardVersion = bindings::dmi_field_DMI_BOARD_VERSION,
    BoardSerial = bindings::dmi_field_DMI_BOARD_SERIAL,
    BoardAssetTag = bindings::dmi_field_DMI_BOARD_ASSET_TAG,
    ChassisVendor = bindings::dmi_field_DMI_CHASSIS_VENDOR,
    ChassisType = bindings::dmi_field_DMI_CHASSIS_TYPE,
    ChassisVersion = bindings::dmi_field_DMI_CHASSIS_VERSION,
    ChassisSerial = bindings::dmi_field_DMI_CHASSIS_SERIAL,
    ChassisAssetTag = bindings::dmi_field_DMI_CHASSIS_ASSET_TAG,
}

/// Returns the DMI string for `field`, or [`None`] if unavailable or `CONFIG_DMI` is disabled.
///
/// # Safety
///
/// This function must be called no earlier than driver / module initialisation.
///
/// # Examples
///
/// To meet the safety requirement, assume that this example occurs inside driver code e.g.
/// a `probe` step.
/// ```
/// # use kernel::dmi::{
/// #     self,
/// #     SystemInfoField, //
/// # };
/// // SAFETY: This function is running during driver initialisation.
/// let maybe_vendor = unsafe { dmi::get_system_info(SystemInfoField::SysVendor) };
/// if let Some(vendor) = maybe_vendor {
///     pr_debug!("Vendor string is {vendor}");
/// }
/// ```
#[inline]
pub unsafe fn get_system_info(field: SystemInfoField) -> Option<&'static CStr> {
    #[cfg(CONFIG_DMI)]
    {
        // SAFETY:
        // - `field` is a valid variant of `enum dmi_field` to pass to `dmi_get_system_info`.
        // - `dmi_get_system_info` is safe to call after DMI has been set up during init.
        //   This occurs during `setup_arch` on x86/loongarch/mips and `core_initcall`
        //   on arm64/riscv - before driver / module code is run at `device_initcall` level.
        let ptr = unsafe { bindings::dmi_get_system_info(field as c_int) };
        if ptr.is_null() {
            return None;
        }

        // SAFETY:
        // - `ptr` was returned by `dmi_get_system_info` which returns a C string that lives
        //   for the life of the kernel, or, a null pointer.
        // - `ptr` was confirmed above to be non-null.
        Some(unsafe { CStr::from_char_ptr(ptr) })
    }
    #[cfg(not(CONFIG_DMI))]
    {
        // Squash `unused_variables` error.
        let _ = field;
        None
    }
}
