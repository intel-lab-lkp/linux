// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: Copyright (c) 2025-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

use core::ops::Range;

use kernel::{
    device,
    pci,
    prelude::*,
    transmute::{
        AsBytes,
        FromBytes, //
    }, //
};

use crate::{
    gpu::Chipset,
    gsp::GSP_PAGE_SIZE,
    num::IntoSafeCast, //
};

use super::bindings;

/// Payload of the `GspSetSystemInfo` command.
#[repr(transparent)]
pub(crate) struct GspSetSystemInfo {
    inner: bindings::GspSystemInfo,
}
static_assert!(size_of::<GspSetSystemInfo>() < GSP_PAGE_SIZE);

impl GspSetSystemInfo {
    /// Returns an in-place initializer for the `GspSetSystemInfo` command.
    pub(crate) fn init<'a>(
        dev: &'a pci::Device<device::Bound>,
        chipset: Chipset,
    ) -> impl Init<Self, Error> + 'a {
        type InnerGspSystemInfo = bindings::GspSystemInfo;
        let pci_config_mirror_range = chipset.pci_config_mirror_range();
        let init_inner = try_init!(InnerGspSystemInfo {
            gpuPhysAddr: dev.resource_start(0)?,
            gpuPhysFbAddr: dev.resource_start(1)?,
            gpuPhysInstAddr: dev.resource_start(3)?,
            nvDomainBusDeviceFunc: u64::from(dev.dev_id()),

            // Using TASK_SIZE in r535_gsp_rpc_set_system_info() seems wrong because
            // TASK_SIZE is per-task. That's probably a design issue in GSP-RM though.
            maxUserVa: (1 << 47) - 4096,
            pciConfigMirrorBase: pci_config_mirror_range.start,
            pciConfigMirrorSize: pci_config_mirror_range.end - pci_config_mirror_range.start,

            PCIDeviceID: (u32::from(dev.device_id()) << 16) | u32::from(dev.vendor_id().as_raw()),
            PCISubDeviceID: (u32::from(dev.subsystem_device_id()) << 16)
                | u32::from(dev.subsystem_vendor_id()),
            PCIRevisionID: u32::from(dev.revision_id()),
            bIsPrimary: 0,
            bPreserveVideoMemoryAllocations: 0,
            ..Zeroable::init_zeroed()
        });

        try_init!(GspSetSystemInfo {
            inner <- init_inner,
        })
    }
}

// SAFETY: These structs don't meet the no-padding requirements of AsBytes but
//         that is not a problem because they are not used outside the kernel.
unsafe impl AsBytes for GspSetSystemInfo {}

// SAFETY: These structs don't meet the no-padding requirements of FromBytes but
//         that is not a problem because they are not used outside the kernel.
unsafe impl FromBytes for GspSetSystemInfo {}

#[repr(transparent)]
pub(crate) struct PackedRegistryEntry(bindings::PACKED_REGISTRY_ENTRY);

impl PackedRegistryEntry {
    pub(crate) fn new(offset: u32, value: u32) -> Self {
        Self({
            bindings::PACKED_REGISTRY_ENTRY {
                nameOffset: offset,

                // We only support DWORD types for now. Support for other types
                // will come later if required.
                type_: bindings::REGISTRY_TABLE_ENTRY_TYPE_DWORD as u8,
                __bindgen_padding_0: Default::default(),
                data: value,
                length: 0,
            }
        })
    }
}

// SAFETY: Padding is explicit and will not contain uninitialized data.
unsafe impl AsBytes for PackedRegistryEntry {}

/// Payload of the `SetRegistry` command.
#[repr(transparent)]
pub(crate) struct PackedRegistryTable {
    inner: bindings::PACKED_REGISTRY_TABLE,
}

impl PackedRegistryTable {
    pub(crate) fn init(num_entries: u32, size: u32) -> impl Init<Self> {
        type InnerPackedRegistryTable = bindings::PACKED_REGISTRY_TABLE;
        let init_inner = init!(InnerPackedRegistryTable {
            numEntries: num_entries,
            size,
            entries: Default::default()
        });

        init!(PackedRegistryTable { inner <- init_inner })
    }
}

// SAFETY: Padding is explicit and will not contain uninitialized data.
unsafe impl AsBytes for PackedRegistryTable {}

// SAFETY: This struct only contains integer types for which all bit patterns
// are valid.
unsafe impl FromBytes for PackedRegistryTable {}

/// Payload of the `GetGspStaticInfo` command and message.
#[repr(transparent)]
#[derive(Zeroable)]
pub(crate) struct GspStaticConfigInfo(bindings::GspStaticConfigInfo_t);

impl GspStaticConfigInfo {
    /// Returns a bytes array containing the (hopefully) zero-terminated name of this GPU.
    pub(crate) fn gpu_name_str(&self) -> [u8; 64] {
        self.0.gpuNameString
    }

    /// Returns a bytes array containing the (hopefully) zero-terminated short name of this GPU.
    pub(crate) fn gpu_short_name_str(&self) -> [u8; 64] {
        self.0.gpuShortNameString
    }

    /// Returns the 16-byte SHA-1 GPU identifier supplied by GSP-RM.
    ///
    /// GSP-RM reports the GID in binary SHA-1 form, which occupies the first 16 bytes of the
    /// GID info payload.
    pub(crate) fn gpu_gid(&self) -> [u8; 16] {
        let mut gid = [0u8; 16];
        gid.copy_from_slice(&self.0.gidInfo.data[..16]);
        gid
    }

    /// Returns the BAR1 Page Directory Entry base address.
    ///
    /// This is the root page table address for BAR1 virtual memory,
    /// set up by GSP-RM firmware.
    pub(crate) fn bar1_pde_base(&self) -> u64 {
        self.0.bar1PdeBase
    }

    /// Returns an iterator over valid FB regions from GSP firmware data.
    fn fb_regions(
        &self,
    ) -> impl Iterator<Item = &bindings::NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO> {
        let fb_info = &self.0.fbRegionInfoParams;
        fb_info
            .fbRegion
            .iter()
            .take(fb_info.numFBRegions.into_safe_cast())
            .filter(|reg| reg.limit >= reg.base)
    }

    /// Iterates over usable FB regions from GSP firmware data.
    ///
    /// Each yielded region is a [`Range<u64>`] suitable for driver memory allocation.
    /// Usable regions are those that satisfy all the following properties:
    /// - Are not reserved for firmware internal use.
    /// - Are not protected (hardware-enforced access restrictions).
    /// - Support compression (can use GPU memory compression for bandwidth).
    /// - Support ISO (isochronous memory for display requiring guaranteed bandwidth).
    pub(crate) fn usable_fb_regions(&self) -> impl Iterator<Item = Range<u64>> + '_ {
        self.fb_regions().filter_map(|reg| {
            // Filter: not reserved, not protected, supports compression and ISO.
            if reg.reserved == 0
                && reg.bProtected == 0
                && reg.supportCompressed != 0
                && reg.supportISO != 0
            {
                reg.limit.checked_add(1).map(|end| reg.base..end)
            } else {
                None
            }
        })
    }

    /// Computes the exclusive end of the FB physical address space.
    pub(crate) fn total_fb_end(&self) -> Option<u64> {
        self.fb_regions().map(|reg| reg.limit).max()?.checked_add(1)
    }
}

// SAFETY: Padding is explicit and will not contain uninitialized data.
unsafe impl AsBytes for GspStaticConfigInfo {}

// SAFETY: This struct only contains integer types for which all bit patterns
// are valid.
unsafe impl FromBytes for GspStaticConfigInfo {}

/// Power level requested to the [`UnloadingGuestDriver`] command.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[expect(unused)]
pub(crate) enum PowerStateLevel {
    /// Full unload.
    Level0 = bindings::NV2080_CTRL_GPU_SET_POWER_STATE_GPU_LEVEL_0,
    /// S3 (suspend to RAM).
    Level3 = bindings::NV2080_CTRL_GPU_SET_POWER_STATE_GPU_LEVEL_3,
    /// Hibernate (suspend to disk).
    Level7 = bindings::NV2080_CTRL_GPU_SET_POWER_STATE_GPU_LEVEL_7,
}

impl PowerStateLevel {
    /// Returns `true` if this state represents a power management transition, i.e. some GPU state
    /// must survive it (as opposed to a full unload).
    pub(crate) fn is_power_transition(self) -> bool {
        self != PowerStateLevel::Level0
    }
}

/// Payload of the `UnloadingGuestDriver` command and message.
#[repr(transparent)]
#[derive(Clone, Copy, Debug, Zeroable)]
pub(crate) struct UnloadingGuestDriver(bindings::rpc_unloading_guest_driver_v1F_07);

impl UnloadingGuestDriver {
    pub(crate) fn new(level: PowerStateLevel) -> Self {
        Self(bindings::rpc_unloading_guest_driver_v1F_07 {
            bInPMTransition: u8::from(level.is_power_transition()),
            bGc6Entering: 0,
            newLevel: level as u32,
            ..Zeroable::zeroed()
        })
    }
}

// SAFETY: Padding is explicit and will not contain uninitialized data.
unsafe impl AsBytes for UnloadingGuestDriver {}

// SAFETY: This struct only contains integer types for which all bit patterns
// are valid.
unsafe impl FromBytes for UnloadingGuestDriver {}

/// RM class identifier for allocating a root client (`NV01_ROOT`).
pub(crate) const RM_CLASS_ROOT: u32 = bindings::NV01_ROOT;

/// RM class identifier for allocating a device (`NV01_DEVICE_0`).
pub(crate) const RM_CLASS_DEVICE: u32 = bindings::NV01_DEVICE_0;

/// RM class identifier for allocating a subdevice (`NV20_SUBDEVICE_0`).
pub(crate) const RM_CLASS_SUBDEVICE: u32 = bindings::NV20_SUBDEVICE_0;

/// Status code returned by GSP-RM object RPCs (`NV_STATUS`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(transparent)]
pub(crate) struct RmStatus(u32);

impl RmStatus {
    /// Creates an [`RmStatus`] from a raw firmware status code.
    pub(crate) const fn from_raw(status: u32) -> Self {
        Self(status)
    }

    /// Returns the raw `NV_STATUS` code.
    #[cfg_attr(not(CONFIG_KUNIT = "y"), expect(dead_code))]
    pub(crate) const fn raw(self) -> u32 {
        self.0
    }

    /// Converts this `NV_STATUS` into a kernel [`Result`].
    pub(crate) fn into_result(self) -> Result {
        match self.0 {
            bindings::NV_OK => Ok(()),
            bindings::NV_ERR_NOT_READY | bindings::NV_ERR_TIMEOUT_RETRY => Err(EBUSY),
            bindings::NV_ERR_NO_MEMORY => Err(ENOMEM),
            _ => Err(EINVAL),
        }
    }
}

/// Header of the `GSP_RM_ALLOC` RPC command and reply.
#[repr(transparent)]
pub(crate) struct GspRmAllocHeader {
    inner: bindings::rpc_gsp_rm_alloc_v03_00,
}

static_assert!(size_of::<GspRmAllocHeader>() == 32);

impl GspRmAllocHeader {
    /// Returns an in-place initializer for a `GSP_RM_ALLOC` header.
    pub(crate) fn init(
        client: u32,
        parent: u32,
        object: u32,
        class: u32,
        params_size: usize,
    ) -> impl Init<Self, Error> {
        let init_inner = try_init!(bindings::rpc_gsp_rm_alloc_v03_00 {
            hClient: client,
            hParent: parent,
            hObject: object,
            hClass: class,
            status: 0,
            paramsSize: u32::try_from(params_size).map_err(|_| EOVERFLOW)?,
            flags: 0,
            reserved: [0; 4],
            ..Zeroable::init_zeroed()
        });

        try_init!(Self {
            inner <- init_inner,
        })
    }

    /// Returns the `NV_STATUS` reported by the GSP in the reply header.
    pub(crate) fn status(&self) -> RmStatus {
        RmStatus::from_raw(self.inner.status)
    }
}

// SAFETY: All fields are plain integers with no implicit padding.
unsafe impl AsBytes for GspRmAllocHeader {}

// SAFETY: All bit patterns are valid for the integer fields in this header.
unsafe impl FromBytes for GspRmAllocHeader {}

/// Header of the `GSP_RM_CONTROL` RPC command and reply.
#[repr(transparent)]
pub(crate) struct GspRmControlHeader {
    inner: bindings::rpc_gsp_rm_control_v03_00,
}

static_assert!(size_of::<GspRmControlHeader>() == 24);

impl GspRmControlHeader {
    /// Returns an in-place initializer for a `GSP_RM_CONTROL` header.
    pub(crate) fn init(
        client: u32,
        object: u32,
        cmd: u32,
        params_size: usize,
    ) -> impl Init<Self, Error> {
        let init_inner = try_init!(bindings::rpc_gsp_rm_control_v03_00 {
            hClient: client,
            hObject: object,
            cmd,
            status: 0,
            paramsSize: u32::try_from(params_size).map_err(|_| EOVERFLOW)?,
            flags: 0,
            ..Zeroable::init_zeroed()
        });

        try_init!(Self {
            inner <- init_inner,
        })
    }

    /// Returns the `NV_STATUS` reported by the GSP in the reply header.
    pub(crate) fn status(&self) -> RmStatus {
        RmStatus::from_raw(self.inner.status)
    }
}

// SAFETY: All fields are plain integers with no implicit padding.
unsafe impl AsBytes for GspRmControlHeader {}

// SAFETY: All bit patterns are valid for the integer fields in this header.
unsafe impl FromBytes for GspRmControlHeader {}

/// Payload of the `FREE` RM RPC command and reply.
#[repr(transparent)]
#[derive(Clone, Copy, Debug, Zeroable)]
pub(crate) struct GspRmFree(bindings::rpc_free_v03_00);

static_assert!(size_of::<GspRmFree>() == 16);

impl GspRmFree {
    /// Creates a new `FREE` payload for freeing `object` under `root`.
    pub(crate) fn new(root: u32, object: u32) -> Self {
        Self(bindings::rpc_free_v03_00 {
            params: bindings::NVOS00_PARAMETERS_v03_00 {
                hRoot: root,
                hObjectParent: 0,
                hObjectOld: object,
                status: 0,
            },
        })
    }

    /// Returns the `NV_STATUS` reported by the GSP in the reply.
    pub(crate) fn status(&self) -> RmStatus {
        RmStatus::from_raw(self.0.params.status)
    }
}

// SAFETY: All fields are plain integers with no padding.
unsafe impl AsBytes for GspRmFree {}

// SAFETY: All bit patterns are valid for the integer fields in this struct.
unsafe impl FromBytes for GspRmFree {}

/// Allocation parameters for an `NV01_ROOT` RM client (`NV0000_ALLOC_PARAMETERS`).
#[repr(transparent)]
#[derive(Clone, Copy, Debug, Zeroable)]
pub(crate) struct RmClientAllocParams(bindings::NV0000_ALLOC_PARAMETERS);

static_assert!(size_of::<RmClientAllocParams>() == 120);

impl RmClientAllocParams {
    /// Creates allocation parameters for a kernel RM client with `client_handle`.
    pub(crate) fn new(client_handle: u32) -> Self {
        Self(bindings::NV0000_ALLOC_PARAMETERS {
            hClient: client_handle,
            processID: u32::MAX,
            processName: [0; 100],
            __bindgen_padding_0: [0; 4],
            pOsPidInfo: 0,
        })
    }
}

// SAFETY: Padding is explicit and initialized to zero.
unsafe impl AsBytes for RmClientAllocParams {}

// SAFETY: All bit patterns are valid for the integer and byte array fields.
unsafe impl FromBytes for RmClientAllocParams {}

/// Allocation parameters for an `NV01_DEVICE_0` RM device (`NV0080_ALLOC_PARAMETERS`).
#[repr(transparent)]
#[derive(Clone, Copy, Debug, Zeroable)]
pub(crate) struct RmDeviceAllocParams(bindings::NV0080_ALLOC_PARAMETERS);

static_assert!(size_of::<RmDeviceAllocParams>() == 56);

impl RmDeviceAllocParams {
    /// Creates allocation parameters for device `device_id` under `client_share`.
    pub(crate) fn new(client_share: u32, device_id: u32) -> Self {
        Self(bindings::NV0080_ALLOC_PARAMETERS {
            deviceId: device_id,
            hClientShare: client_share,
            ..Zeroable::zeroed()
        })
    }
}

// SAFETY: Padding is explicit and initialized to zero.
unsafe impl AsBytes for RmDeviceAllocParams {}

// SAFETY: All bit patterns are valid for the integer fields.
unsafe impl FromBytes for RmDeviceAllocParams {}

/// Allocation parameters for an `NV20_SUBDEVICE_0` RM subdevice (`NV2080_ALLOC_PARAMETERS`).
#[repr(transparent)]
#[derive(Clone, Copy, Debug, Zeroable)]
pub(crate) struct RmSubdeviceAllocParams(bindings::NV2080_ALLOC_PARAMETERS);

static_assert!(size_of::<RmSubdeviceAllocParams>() == 4);

impl RmSubdeviceAllocParams {
    /// Creates allocation parameters for subdevice `subdevice_id`.
    pub(crate) fn new(subdevice_id: u32) -> Self {
        Self(bindings::NV2080_ALLOC_PARAMETERS {
            subDeviceId: subdevice_id,
        })
    }
}

// SAFETY: This struct contains a single `u32` with no padding.
unsafe impl AsBytes for RmSubdeviceAllocParams {}

// SAFETY: All bit patterns are valid for `u32`.
unsafe impl FromBytes for RmSubdeviceAllocParams {}
