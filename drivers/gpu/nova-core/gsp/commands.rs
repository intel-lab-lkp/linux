// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: Copyright (c) 2025-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

use core::{
    array,
    convert::Infallible,
    ffi::FromBytesUntilNulError,
    marker::PhantomData,
    ops::Range,
    str::Utf8Error, //
};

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
    gsp::{
        cmdq::{
            Cmdq,
            CommandToGsp,
            MessageFromGsp,
            NoReply, //
        },
        fw::{
            self,
            MsgFunction, //
        },
    },
    sbuffer::SBufferIter,
    vgpu::VgpuState, //
};

/// The `GspSetSystemInfo` command.
pub(crate) struct SetSystemInfo<'a> {
    pdev: &'a pci::Device<device::Bound>,
    chipset: Chipset,
}

impl<'a> SetSystemInfo<'a> {
    /// Creates a new `GspSetSystemInfo` command using the parameters of `pdev`.
    pub(crate) fn new(pdev: &'a pci::Device<device::Bound>, chipset: Chipset) -> Self {
        Self { pdev, chipset }
    }
}

impl<'a> CommandToGsp for SetSystemInfo<'a> {
    const FUNCTION: MsgFunction = MsgFunction::GspSetSystemInfo;
    type Command = fw::commands::GspSetSystemInfo;
    type Reply = NoReply;
    type InitError = Error;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        Self::Command::init(self.pdev, self.chipset)
    }
}

struct RegistryEntry {
    key: &'static str,
    value: u32,
}

/// The `SetRegistry` command.
pub(crate) struct SetRegistry {
    entries: KVec<RegistryEntry>,
}

impl SetRegistry {
    /// Creates a new `SetRegistry` command, using a set of hardcoded entries.
    pub(crate) fn new(vgpu_state: VgpuState) -> Result<Self> {
        let mut entries = KVec::new();

        // RMSecBusResetEnable - enables PCI secondary bus reset
        entries.push(
            RegistryEntry {
                key: "RMSecBusResetEnable",
                value: 1,
            },
            GFP_KERNEL,
        )?;

        // RMForcePcieConfigSave - forces GSP-RM to preserve PCI configuration registers on
        // any PCI reset.
        entries.push(
            RegistryEntry {
                key: "RMForcePcieConfigSave",
                value: 1,
            },
            GFP_KERNEL,
        )?;

        // RMDevidCheckIgnore - allows GSP-RM to boot even if the PCI dev ID is not found
        // in the internal product name database.
        entries.push(
            RegistryEntry {
                key: "RMDevidCheckIgnore",
                value: 1,
            },
            GFP_KERNEL,
        )?;

        if matches!(vgpu_state, VgpuState::Enabled { .. }) {
            // RMSetSriovMode - required when vGPU is enabled.
            entries.push(
                RegistryEntry {
                    key: "RMSetSriovMode",
                    value: 1,
                },
                GFP_KERNEL,
            )?;
        }

        Ok(Self { entries })
    }
}

impl CommandToGsp for SetRegistry {
    const FUNCTION: MsgFunction = MsgFunction::SetRegistry;
    type Command = fw::commands::PackedRegistryTable;
    type Reply = NoReply;
    type InitError = Infallible;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        Self::Command::init(self.entries.len() as u32, self.size() as u32)
    }

    fn variable_payload_len(&self) -> usize {
        let mut key_size = 0;
        for entry in self.entries.iter() {
            key_size += entry.key.len() + 1; // +1 for NULL terminator
        }
        self.entries.len() * size_of::<fw::commands::PackedRegistryEntry>() + key_size
    }

    fn init_variable_payload(
        &self,
        dst: &mut SBufferIter<core::array::IntoIter<&mut [u8], 2>>,
    ) -> Result {
        let string_data_start_offset = size_of::<Self::Command>()
            + self.entries.len() * size_of::<fw::commands::PackedRegistryEntry>();

        // Array for string data.
        let mut string_data = KVec::new();

        for entry in self.entries.iter() {
            dst.write_all(
                fw::commands::PackedRegistryEntry::new(
                    (string_data_start_offset + string_data.len()) as u32,
                    entry.value,
                )
                .as_bytes(),
            )?;

            let key_bytes = entry.key.as_bytes();
            string_data.extend_from_slice(key_bytes, GFP_KERNEL)?;
            string_data.push(0, GFP_KERNEL)?;
        }

        dst.write_all(string_data.as_slice())
    }
}

/// Message type for GSP initialization done notification.
struct GspInitDone;

// SAFETY: `GspInitDone` is a zero-sized type with no bytes, therefore it
// trivially has no uninitialized bytes.
unsafe impl FromBytes for GspInitDone {}

impl MessageFromGsp for GspInitDone {
    const FUNCTION: MsgFunction = MsgFunction::GspInitDone;
    type InitError = Infallible;
    type Message = ();

    fn read(
        _msg: &Self::Message,
        _sbuffer: &mut SBufferIter<array::IntoIter<&[u8], 2>>,
    ) -> Result<Self, Self::InitError> {
        Ok(GspInitDone)
    }
}

/// Waits for GSP initialization to complete.
pub(crate) fn wait_gsp_init_done(cmdq: &Cmdq<'_>) -> Result {
    cmdq.await_msg::<GspInitDone>().map(|_| ())
}

/// The `GetGspStaticInfo` command.
pub(crate) struct GetGspStaticInfo;

impl CommandToGsp for GetGspStaticInfo {
    const FUNCTION: MsgFunction = MsgFunction::GetGspStaticInfo;
    type Command = fw::commands::GspStaticConfigInfo;
    type Reply = GetGspStaticInfoReply;
    type InitError = Infallible;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        Self::Command::init_zeroed()
    }
}

/// The reply from the GSP to the [`GetGspStaticInfo`] command.
pub struct GetGspStaticInfoReply {
    gpu_name: [u8; 64],
    gpu_short_name: [u8; 64],
    /// The 16-byte SHA-1 based GPU identifier (GID) reported by GSP-RM.
    pub gpu_gid: [u8; 16],
    /// BAR1 Page Directory Entry base address.
    pub(crate) bar1_pde_base: u64,
    /// Usable FB (VRAM) regions for driver memory allocation.
    pub(crate) usable_fb_regions: KVec<Range<u64>>,
    /// Exclusive end of the FB physical address space.
    pub(crate) total_fb_end: u64,
}

impl MessageFromGsp for GetGspStaticInfoReply {
    const FUNCTION: MsgFunction = MsgFunction::GetGspStaticInfo;
    type Message = fw::commands::GspStaticConfigInfo;
    type InitError = Error;

    fn read(
        msg: &Self::Message,
        _sbuffer: &mut SBufferIter<array::IntoIter<&[u8], 2>>,
    ) -> Result<Self, Self::InitError> {
        let mut usable_fb_regions = KVec::new();
        for region in msg.usable_fb_regions() {
            usable_fb_regions.push(region, GFP_KERNEL)?;
        }
        let total_fb_end = msg.total_fb_end().ok_or(EINVAL)?;

        Ok(GetGspStaticInfoReply {
            gpu_name: msg.gpu_name_str(),
            gpu_short_name: msg.gpu_short_name_str(),
            gpu_gid: msg.gpu_gid(),
            bar1_pde_base: msg.bar1_pde_base(),
            usable_fb_regions,
            total_fb_end,
        })
    }
}

/// Error type for [`GetGspStaticInfoReply::gpu_name`].
#[derive(Debug)]
pub enum GpuNameError {
    /// The GPU name string does not contain a null terminator.
    NoNullTerminator(FromBytesUntilNulError),

    /// The GPU name string contains invalid UTF-8.
    InvalidUtf8(Utf8Error),
}

impl GetGspStaticInfoReply {
    /// Returns the name of the GPU as a string.
    ///
    /// Returns an error if the string given by the GSP does not contain a null terminator or
    /// contains invalid UTF-8.
    pub fn gpu_name(&self) -> Result<&str, GpuNameError> {
        CStr::from_bytes_until_nul(&self.gpu_name)
            .map_err(GpuNameError::NoNullTerminator)?
            .to_str()
            .map_err(GpuNameError::InvalidUtf8)
    }

    /// Returns the short name of the GPU as a string.
    ///
    /// Returns an error if the string given by the GSP does not contain a null terminator or
    /// contains invalid UTF-8.
    pub fn gpu_short_name(&self) -> core::result::Result<&str, GpuNameError> {
        CStr::from_bytes_until_nul(&self.gpu_short_name)
            .map_err(GpuNameError::NoNullTerminator)?
            .to_str()
            .map_err(GpuNameError::InvalidUtf8)
    }

    /// Returns the total usable VRAM size in bytes, i.e. the summed lengths of all usable FB
    /// regions.
    pub fn vram_size(&self) -> u64 {
        self.usable_fb_regions.iter().fold(0, |size, region| {
            size.saturating_add(region.end - region.start)
        })
    }
}

pub(crate) use fw::commands::PowerStateLevel;

/// The `UnloadingGuestDriver` command, used to shut down the GSP.
///
/// Only used within the `gsp` module.
pub(super) struct UnloadingGuestDriver {
    level: PowerStateLevel,
}

impl UnloadingGuestDriver {
    /// Creates a new `UnloadingGuestDriver` command for the given [`PowerStateLevel`].
    pub(super) fn new(level: PowerStateLevel) -> Self {
        Self { level }
    }
}

impl CommandToGsp for UnloadingGuestDriver {
    const FUNCTION: MsgFunction = MsgFunction::UnloadingGuestDriver;
    type Command = fw::commands::UnloadingGuestDriver;
    type Reply = UnloadingGuestDriverReply;
    type InitError = Infallible;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        fw::commands::UnloadingGuestDriver::new(self.level)
    }
}

/// The reply from the GSP to the [`UnloadingGuestDriver`] command.
pub(super) struct UnloadingGuestDriverReply;

impl MessageFromGsp for UnloadingGuestDriverReply {
    const FUNCTION: MsgFunction = MsgFunction::UnloadingGuestDriver;
    type InitError = Infallible;
    type Message = ();

    fn read(
        _msg: &Self::Message,
        _sbuffer: &mut SBufferIter<array::IntoIter<&[u8], 2>>,
    ) -> Result<Self, Self::InitError> {
        Ok(UnloadingGuestDriverReply)
    }
}

/// The `GSP_RM_ALLOC` command for allocating an RM object with typed parameters `P`.
pub(super) struct RmAlloc<'a, P: AsBytes + FromBytes> {
    client: u32,
    parent: u32,
    object: u32,
    class: u32,
    params: &'a P,
}

impl<'a, P: AsBytes + FromBytes> RmAlloc<'a, P> {
    /// Creates a new `GSP_RM_ALLOC` command.
    pub(super) fn new(client: u32, parent: u32, object: u32, class: u32, params: &'a P) -> Self {
        Self {
            client,
            parent,
            object,
            class,
            params,
        }
    }
}

impl<P: AsBytes + FromBytes> CommandToGsp for RmAlloc<'_, P> {
    const FUNCTION: MsgFunction = MsgFunction::GspRmAlloc;
    type Command = fw::commands::GspRmAllocHeader;
    type Reply = RmAllocReply;
    type InitError = Error;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        fw::commands::GspRmAllocHeader::init(
            self.client,
            self.parent,
            self.object,
            self.class,
            size_of::<P>(),
        )
    }

    fn variable_payload_len(&self) -> usize {
        size_of::<P>()
    }

    fn init_variable_payload(
        &self,
        dst: &mut SBufferIter<core::array::IntoIter<&mut [u8], 2>>,
    ) -> Result {
        dst.write_all(self.params.as_bytes())
    }
}

/// The reply from the GSP to [`RmAlloc`].
pub(super) struct RmAllocReply;

impl MessageFromGsp for RmAllocReply {
    const FUNCTION: MsgFunction = MsgFunction::GspRmAlloc;
    type InitError = Error;
    type Message = fw::commands::GspRmAllocHeader;

    fn read(
        msg: &Self::Message,
        sbuffer: &mut SBufferIter<array::IntoIter<&[u8], 2>>,
    ) -> Result<Self, Self::InitError> {
        msg.status().into_result()?;

        // GSP echoes the allocation parameters in the reply; drain them so the
        // command queue does not warn about unprocessed bytes.
        while sbuffer.next().is_some() {}

        Ok(RmAllocReply)
    }
}

/// The `GSP_RM_CONTROL` command for invoking an RM control call with typed parameters `P`.
pub(super) struct RmControl<'a, P: AsBytes + FromBytes + Zeroable> {
    client: u32,
    object: u32,
    cmd: u32,
    params: &'a P,
    _reply: PhantomData<P>,
}

impl<'a, P: AsBytes + FromBytes + Zeroable> RmControl<'a, P> {
    /// Creates a new `GSP_RM_CONTROL` command.
    pub(super) fn new(client: u32, object: u32, cmd: u32, params: &'a P) -> Self {
        Self {
            client,
            object,
            cmd,
            params,
            _reply: PhantomData,
        }
    }
}

impl<P: AsBytes + FromBytes + Zeroable> CommandToGsp for RmControl<'_, P> {
    const FUNCTION: MsgFunction = MsgFunction::GspRmControl;
    type Command = fw::commands::GspRmControlHeader;
    type Reply = RmControlReply<P>;
    type InitError = Error;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        fw::commands::GspRmControlHeader::init(self.client, self.object, self.cmd, size_of::<P>())
    }

    fn variable_payload_len(&self) -> usize {
        size_of::<P>()
    }

    fn init_variable_payload(
        &self,
        dst: &mut SBufferIter<core::array::IntoIter<&mut [u8], 2>>,
    ) -> Result {
        dst.write_all(self.params.as_bytes())
    }
}

/// The reply from the GSP to [`RmControl`], carrying the updated parameter structure `P`.
pub(super) struct RmControlReply<P: AsBytes + FromBytes + Zeroable> {
    /// Output parameters returned by GSP-RM.
    pub(super) params: P,
}

impl<P: AsBytes + FromBytes + Zeroable> MessageFromGsp for RmControlReply<P> {
    const FUNCTION: MsgFunction = MsgFunction::GspRmControl;
    type InitError = Error;
    type Message = fw::commands::GspRmControlHeader;

    fn read(
        msg: &Self::Message,
        sbuffer: &mut SBufferIter<array::IntoIter<&[u8], 2>>,
    ) -> Result<Self, Self::InitError> {
        msg.status().into_result()?;

        let mut params = P::zeroed();
        sbuffer.read_exact(params.as_bytes_mut())?;

        Ok(Self { params })
    }
}

/// The `FREE` command for releasing an RM object handle on the GSP.
pub(super) struct RmFree {
    root: u32,
    object: u32,
}

impl RmFree {
    /// Creates a new `FREE` command for `object` belonging to client `root`.
    pub(super) fn new(root: u32, object: u32) -> Self {
        Self { root, object }
    }
}

impl CommandToGsp for RmFree {
    const FUNCTION: MsgFunction = MsgFunction::Free;
    type Command = fw::commands::GspRmFree;
    type Reply = RmFreeReply;
    type InitError = Infallible;

    fn init(&self) -> impl Init<Self::Command, Self::InitError> {
        fw::commands::GspRmFree::new(self.root, self.object)
    }
}

/// The reply from the GSP to [`RmFree`].
///
/// The GSP reports RPC-level completion in the outer header's `rpc_result`
/// (checked in `CmdqInner::receive_msg`) and echoes back the 16-byte
/// `rpc_free_v03_00` payload with `params.status`.
pub(super) struct RmFreeReply;

impl MessageFromGsp for RmFreeReply {
    const FUNCTION: MsgFunction = MsgFunction::Free;
    type InitError = Error;
    type Message = fw::commands::GspRmFree;

    fn read(
        msg: &Self::Message,
        _sbuffer: &mut SBufferIter<array::IntoIter<&[u8], 2>>,
    ) -> Result<Self, Self::InitError> {
        msg.status().into_result()?;
        Ok(RmFreeReply)
    }
}
