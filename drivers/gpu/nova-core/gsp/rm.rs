// SPDX-License-Identifier: GPL-2.0-only

//! GSP-RM object allocation, control, and client/device lifecycle management.
//!
//! GSP-RM organizes GPU resources in a handle hierarchy rooted at an RM client
//! (`NV01_ROOT`), with child devices (`NV01_DEVICE_0`), subdevices
//! (`NV20_SUBDEVICE_0`), and engine or memory objects underneath.
//!
//! This module models that hierarchy using Rust lifetimes and RAII:
//! - [`RmClient`] borrows the [`Cmdq`] and [`RmClientIdAllocator`] from [`Gsp`].
//! - [`RmDevice`] borrows its parent [`RmClient`].
//! - [`RmSubdevice`] borrows its parent [`RmDevice`].
//! - [`RmObject`] represents an arbitrary child object borrowing its [`RmClient`].
//!
//! Dropping any handle automatically issues a `FREE` RPC to GSP-RM, and the
//! borrow hierarchy guarantees child objects are always freed before their
//! parent device and client.

use kernel::{
    id_pool::IdPool,
    new_mutex,
    prelude::*,
    sync::Mutex,
    transmute::{
        AsBytes,
        FromBytes, //
    }, //
};

use crate::gsp::{
    cmdq::Cmdq,
    commands::{
        RmAlloc,
        RmControl,
        RmFree, //
    },
    fw::commands::{
        RmClientAllocParams,
        RmDeviceAllocParams,
        RmSubdeviceAllocParams,
        RM_CLASS_DEVICE,
        RM_CLASS_ROOT,
        RM_CLASS_SUBDEVICE, //
    }, //
};

/// Base prefix for RM client handles allocated by nova-core.
const RM_CLIENT_HANDLE_BASE: u32 = 0xc1d0_0000;

/// Mask covering the 16-bit client ID encoded in an RM client handle.
const RM_CLIENT_ID_MASK: u32 = 0x0000_ffff;

/// Maximum number of concurrent RM client handles supported per GPU.
const RM_CLIENT_MAX_IDS: usize = (RM_CLIENT_ID_MASK as usize) + 1;

/// Fixed RM handle used for the primary device object under a client.
const RM_DEVICE_HANDLE: RmHandle = RmHandle::new(0xde1d_0000);

/// Fixed RM handle used for the primary subdevice object under a device.
const RM_SUBDEVICE_HANDLE: RmHandle = RmHandle::new(0x5d1d_0000);

/// Strongly typed GSP-RM object handle (`NvHandle`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
#[repr(transparent)]
pub(crate) struct RmHandle(u32);

impl RmHandle {
    /// Creates an [`RmHandle`] from a raw 32-bit RM handle value.
    pub(crate) const fn new(raw: u32) -> Self {
        Self(raw)
    }

    /// Returns the raw 32-bit RM handle value.
    pub(crate) const fn raw(self) -> u32 {
        self.0
    }

    /// Encodes a client ID in `0..=0xffff` into a client [`RmHandle`].
    ///
    /// # Errors
    ///
    /// Returns `EINVAL` if `id` exceeds [`RM_CLIENT_ID_MASK`].
    pub(crate) const fn client_from_id(id: u32) -> Result<Self> {
        if id > RM_CLIENT_ID_MASK {
            return Err(EINVAL);
        }

        Ok(Self(RM_CLIENT_HANDLE_BASE | id))
    }

    /// Extracts the client ID from a client [`RmHandle`], or [`None`] if the
    /// handle does not carry the client prefix.
    pub(crate) const fn client_id(self) -> Option<usize> {
        if (self.0 & !RM_CLIENT_ID_MASK) == RM_CLIENT_HANDLE_BASE {
            Some((self.0 & RM_CLIENT_ID_MASK) as usize)
        } else {
            None
        }
    }
}

/// Thread-safe allocator and recycler for RM client IDs backed by [`IdPool`].
#[pin_data]
pub(crate) struct RmClientIdAllocator {
    #[pin]
    pool: Mutex<IdPool>,
}

impl RmClientIdAllocator {
    /// Creates an in-place initializer for an [`RmClientIdAllocator`].
    pub(crate) fn new() -> impl PinInit<Self> {
        pin_init!(Self {
            pool <- new_mutex!(IdPool::new(), "nova_rm_client_ids"),
        })
    }

    /// Allocates an unused client ID and returns its encoded [`RmHandle`].
    ///
    /// Grows the underlying [`IdPool`] outside the mutex if all currently
    /// tracked slots are occupied.
    ///
    /// # Errors
    ///
    /// - `ENOSPC` if all [`RM_CLIENT_MAX_IDS`] client handles are in use.
    /// - `ENOMEM` if growing the backing bitmap fails.
    pub(crate) fn alloc(&self) -> Result<RmHandle> {
        loop {
            let mut pool = self.pool.lock();
            if let Some(unused) = pool.find_unused_id(0) {
                if unused.as_usize() >= RM_CLIENT_MAX_IDS {
                    return Err(ENOSPC);
                }
                let id = unused.as_u32();
                let _ = unused.acquire();
                return RmHandle::client_from_id(id);
            }

            if pool.capacity() >= RM_CLIENT_MAX_IDS {
                return Err(ENOSPC);
            }

            let grow_req = pool.grow_request().ok_or(ENOSPC)?;
            drop(pool);

            let resizer = grow_req.realloc(GFP_KERNEL)?;
            self.pool.lock().grow(resizer);
        }
    }

    /// Releases a previously allocated client [`RmHandle`] back to the pool.
    pub(crate) fn free(&self, handle: RmHandle) {
        if let Some(id) = handle.client_id() {
            self.pool.lock().release_id(id);
        }
    }
}

/// RAII handle to a GSP-RM root client (`NV01_ROOT`).
///
/// Dropping this handle sends a `FREE` RPC to GSP-RM and recycles its client ID.
pub(crate) struct RmClient<'a, 'gsp> {
    cmdq: &'a Cmdq<'gsp>,
    allocator: &'a RmClientIdAllocator,
    handle: RmHandle,
}

impl<'a, 'gsp> RmClient<'a, 'gsp> {
    /// Allocates a new GSP-RM root client (`NV01_ROOT`).
    pub(super) fn new(cmdq: &'a Cmdq<'gsp>, allocator: &'a RmClientIdAllocator) -> Result<Self> {
        let handle = allocator.alloc()?;
        let params = RmClientAllocParams::new(handle.raw());

        if let Err(e) = cmdq.send_command(RmAlloc::new(
            handle.raw(),
            handle.raw(),
            handle.raw(),
            RM_CLASS_ROOT,
            &params,
        )) {
            allocator.free(handle);
            return Err(e);
        }

        Ok(Self {
            cmdq,
            allocator,
            handle,
        })
    }

    /// Returns this client's [`RmHandle`].
    pub(crate) const fn handle(&self) -> RmHandle {
        self.handle
    }

    /// Allocates an RM device (`NV01_DEVICE_0`) belonging to this client.
    #[cfg_attr(not(CONFIG_NOVA_CORE_SELFTESTS), expect(dead_code))]
    pub(crate) fn alloc_device(&self, device_id: u32) -> Result<RmDevice<'_, 'gsp>> {
        RmDevice::new(self, device_id)
    }

    /// Allocates an arbitrary RM child object under `parent` using typed parameters `P`.
    #[expect(dead_code)]
    pub(crate) fn alloc_object<P: AsBytes + FromBytes>(
        &self,
        parent: RmHandle,
        object: RmHandle,
        class: u32,
        params: &P,
    ) -> Result<RmObject<'_, 'gsp>> {
        self.cmdq.send_command(RmAlloc::new(
            self.handle.raw(),
            parent.raw(),
            object.raw(),
            class,
            params,
        ))?;

        Ok(RmObject {
            cmdq: self.cmdq,
            client_handle: self.handle,
            handle: object,
        })
    }

    /// Invokes a `GSP_RM_CONTROL` call targeting `object` under this client.
    #[expect(dead_code)]
    pub(crate) fn control<P: AsBytes + FromBytes + Zeroable>(
        &self,
        object: RmHandle,
        cmd: u32,
        params: &P,
    ) -> Result<P> {
        let reply =
            self.cmdq
                .send_command(RmControl::new(self.handle.raw(), object.raw(), cmd, params))?;

        Ok(reply.params)
    }
}

impl Drop for RmClient<'_, '_> {
    fn drop(&mut self) {
        let _ = self
            .cmdq
            .send_command(RmFree::new(self.handle.raw(), self.handle.raw()));
        self.allocator.free(self.handle);
    }
}

/// RAII handle to a GSP-RM device (`NV01_DEVICE_0`).
///
/// Borrows its parent [`RmClient`] so the device is always freed before its client.
#[cfg_attr(not(CONFIG_NOVA_CORE_SELFTESTS), expect(dead_code))]
pub(crate) struct RmDevice<'a, 'gsp> {
    cmdq: &'a Cmdq<'gsp>,
    client_handle: RmHandle,
    handle: RmHandle,
}

#[cfg_attr(not(CONFIG_NOVA_CORE_SELFTESTS), expect(dead_code))]
impl<'a, 'gsp> RmDevice<'a, 'gsp> {
    /// Allocates an `NV01_DEVICE_0` object under `client`.
    fn new(client: &'a RmClient<'_, 'gsp>, device_id: u32) -> Result<Self> {
        let handle = RM_DEVICE_HANDLE;
        let client_handle = client.handle();
        let params = RmDeviceAllocParams::new(client_handle.raw(), device_id);

        client.cmdq.send_command(RmAlloc::new(
            client_handle.raw(),
            client_handle.raw(),
            handle.raw(),
            RM_CLASS_DEVICE,
            &params,
        ))?;

        Ok(Self {
            cmdq: client.cmdq,
            client_handle,
            handle,
        })
    }

    /// Returns this device's [`RmHandle`].
    pub(crate) const fn handle(&self) -> RmHandle {
        self.handle
    }

    /// Allocates an RM subdevice (`NV20_SUBDEVICE_0`) belonging to this device.
    pub(crate) fn alloc_subdevice(&self, subdevice_id: u32) -> Result<RmSubdevice<'_, 'gsp>> {
        RmSubdevice::new(self, subdevice_id)
    }

    /// Invokes a `GSP_RM_CONTROL` call targeting this device.
    #[expect(dead_code)]
    pub(crate) fn control<P: AsBytes + FromBytes + Zeroable>(
        &self,
        cmd: u32,
        params: &P,
    ) -> Result<P> {
        let reply = self.cmdq.send_command(RmControl::new(
            self.client_handle.raw(),
            self.handle.raw(),
            cmd,
            params,
        ))?;

        Ok(reply.params)
    }
}

impl Drop for RmDevice<'_, '_> {
    fn drop(&mut self) {
        let _ = self
            .cmdq
            .send_command(RmFree::new(self.client_handle.raw(), self.handle.raw()));
    }
}

/// RAII handle to a GSP-RM subdevice (`NV20_SUBDEVICE_0`).
///
/// Borrows its parent [`RmDevice`] so the subdevice is always freed before its device.
#[cfg_attr(not(CONFIG_NOVA_CORE_SELFTESTS), expect(dead_code))]
pub(crate) struct RmSubdevice<'a, 'gsp> {
    cmdq: &'a Cmdq<'gsp>,
    client_handle: RmHandle,
    handle: RmHandle,
}

#[cfg_attr(not(CONFIG_NOVA_CORE_SELFTESTS), expect(dead_code))]
impl<'a, 'gsp> RmSubdevice<'a, 'gsp> {
    /// Allocates an `NV20_SUBDEVICE_0` object under `device`.
    fn new(device: &'a RmDevice<'_, 'gsp>, subdevice_id: u32) -> Result<Self> {
        let handle = RM_SUBDEVICE_HANDLE;
        let params = RmSubdeviceAllocParams::new(subdevice_id);
        let client_handle = device.client_handle;

        device.cmdq.send_command(RmAlloc::new(
            client_handle.raw(),
            device.handle().raw(),
            handle.raw(),
            RM_CLASS_SUBDEVICE,
            &params,
        ))?;

        Ok(Self {
            cmdq: device.cmdq,
            client_handle,
            handle,
        })
    }

    /// Returns this subdevice's [`RmHandle`].
    pub(crate) const fn handle(&self) -> RmHandle {
        self.handle
    }

    /// Invokes a `GSP_RM_CONTROL` call targeting this subdevice.
    #[expect(dead_code)]
    pub(crate) fn control<P: AsBytes + FromBytes + Zeroable>(
        &self,
        cmd: u32,
        params: &P,
    ) -> Result<P> {
        let reply = self.cmdq.send_command(RmControl::new(
            self.client_handle.raw(),
            self.handle.raw(),
            cmd,
            params,
        ))?;

        Ok(reply.params)
    }
}

impl Drop for RmSubdevice<'_, '_> {
    fn drop(&mut self) {
        let _ = self
            .cmdq
            .send_command(RmFree::new(self.client_handle.raw(), self.handle.raw()));
    }
}

/// RAII handle to an arbitrary child RM object allocated under an [`RmClient`].
#[expect(dead_code)]
pub(crate) struct RmObject<'a, 'gsp> {
    cmdq: &'a Cmdq<'gsp>,
    client_handle: RmHandle,
    handle: RmHandle,
}

#[expect(dead_code)]
impl RmObject<'_, '_> {
    /// Returns this object's [`RmHandle`].
    pub(crate) const fn handle(&self) -> RmHandle {
        self.handle
    }

    /// Invokes a `GSP_RM_CONTROL` call targeting this object.
    pub(crate) fn control<P: AsBytes + FromBytes + Zeroable>(
        &self,
        cmd: u32,
        params: &P,
    ) -> Result<P> {
        let reply = self.cmdq.send_command(RmControl::new(
            self.client_handle.raw(),
            self.handle.raw(),
            cmd,
            params,
        ))?;

        Ok(reply.params)
    }
}

impl Drop for RmObject<'_, '_> {
    fn drop(&mut self) {
        let _ = self
            .cmdq
            .send_command(RmFree::new(self.client_handle.raw(), self.handle.raw()));
    }
}

/// Probe-time self-test verifying RM client, device, and subdevice allocation
/// and teardown against the booted GSP.
#[cfg(CONFIG_NOVA_CORE_SELFTESTS)]
pub(crate) fn run_selftest(
    dev: &kernel::device::Device<kernel::device::Bound>,
    gsp: &crate::gsp::Gsp<'_>,
) -> Result {
    dev_info!(dev, "GSP RM: Starting client/device self-test...\n");

    let client = gsp.alloc_client()?;
    let device = client.alloc_device(0)?;
    let subdevice = device.alloc_subdevice(0)?;

    dev_info!(
        dev,
        "GSP RM: Allocated client={:#x}, device={:#x}, subdevice={:#x}\n",
        client.handle().raw(),
        device.handle().raw(),
        subdevice.handle().raw()
    );

    drop(subdevice);
    drop(device);
    drop(client);

    dev_info!(dev, "GSP RM: Self-test PASSED\n");
    Ok(())
}

#[kunit_tests(nova_core_gsp_rm)]
mod tests {
    use super::*;

    use crate::{
        gsp::{
            cmdq::{
                CommandToGsp,
                MessageFromGsp, //
            },
            commands::{
                RmAllocReply,
                RmControlReply,
                RmFreeReply, //
            },
            fw::commands::{
                GspRmAllocHeader,
                GspRmControlHeader,
                GspRmFree,
                RmStatus, //
            }, //
        },
        sbuffer::SBufferIter, //
    };

    #[repr(C)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq, Zeroable)]
    struct TestCtrlParams {
        arg: u32,
        out: u32,
    }

    // SAFETY: `TestCtrlParams` consists only of two `u32` fields with no padding.
    unsafe impl AsBytes for TestCtrlParams {}

    // SAFETY: All bit patterns are valid for `u32` fields.
    unsafe impl FromBytes for TestCtrlParams {}

    #[test]
    fn handle_client_encoding_and_bounds() -> Result {
        let h0 = RmHandle::client_from_id(0)?;
        assert_eq!(h0.raw(), 0xc1d0_0000);
        assert_eq!(h0.client_id(), Some(0));

        let hmax = RmHandle::client_from_id(0xffff)?;
        assert_eq!(hmax.raw(), 0xc1d0_ffff);
        assert_eq!(hmax.client_id(), Some(0xffff));

        assert_eq!(RmHandle::client_from_id(0x1_0000), Err(EINVAL));
        assert_eq!(RM_DEVICE_HANDLE.client_id(), None);
        assert_eq!(RM_SUBDEVICE_HANDLE.client_id(), None);

        Ok(())
    }

    #[test]
    fn client_id_allocator_recycles_and_grows() -> Result {
        let alloc = KBox::pin_init(RmClientIdAllocator::new(), GFP_KERNEL)?;

        // Allocate beyond the initial inline IdPool capacity (64) to exercise growth.
        let mut handles = KVec::with_capacity(80, GFP_KERNEL)?;
        for expected in 0..80u32 {
            let h = alloc.alloc()?;
            assert_eq!(h, RmHandle::client_from_id(expected)?);
            handles.push(h, GFP_KERNEL)?;
        }

        // Release an ID in the middle and verify it is recycled first.
        alloc.free(handles[17]);
        let reused = alloc.alloc()?;
        assert_eq!(reused, RmHandle::client_from_id(17)?);

        // Clean up all allocated handles.
        for h in handles {
            alloc.free(h);
        }

        // Slot 0 should now be available again.
        assert_eq!(alloc.alloc()?, RmHandle::client_from_id(0)?);

        Ok(())
    }

    #[test]
    fn rm_status_mapping() {
        assert_eq!(RmStatus::from_raw(0x0).into_result(), Ok(()));
        assert_eq!(RmStatus::from_raw(0x51).into_result(), Err(ENOMEM));
        assert_eq!(RmStatus::from_raw(0x55).into_result(), Err(EBUSY));
        assert_eq!(RmStatus::from_raw(0x66).into_result(), Err(EBUSY));
        assert_eq!(RmStatus::from_raw(0xdead_beef).into_result(), Err(EINVAL));
        assert_eq!(RmStatus::from_raw(0x55).raw(), 0x55);
    }

    #[test]
    fn rm_alloc_and_free_serialization() -> Result {
        let client = RmHandle::client_from_id(3)?;
        let params = RmClientAllocParams::new(client.raw());
        let cmd = RmAlloc::new(
            client.raw(),
            client.raw(),
            client.raw(),
            RM_CLASS_ROOT,
            &params,
        );

        assert_eq!(cmd.variable_payload_len(), size_of::<RmClientAllocParams>());
        let mut payload = KVec::zeroed(cmd.variable_payload_len(), GFP_KERNEL)?;
        let mut sbuf = SBufferIter::new_writer([payload.as_mut_slice(), &mut []]);
        cmd.init_variable_payload(&mut sbuf)?;
        assert!(sbuf.is_empty());
        drop(sbuf);
        assert_eq!(payload.as_slice(), params.as_bytes());

        // Verify reply decoding drains trailing echoed parameter bytes.
        let ok_hdr = KBox::init(
            GspRmAllocHeader::init(
                client.raw(),
                client.raw(),
                client.raw(),
                RM_CLASS_ROOT,
                size_of::<RmClientAllocParams>(),
            ),
            GFP_KERNEL,
        )?;
        let mut reply_sbuf = SBufferIter::new_reader([payload.as_slice(), &[]]);
        let _ = RmAllocReply::read(&ok_hdr, &mut reply_sbuf)?;
        assert!(reply_sbuf.is_empty());

        // Verify RmFree command size and reply payload handling.
        let free_ok = GspRmFree::new(client.raw(), RM_DEVICE_HANDLE.raw());
        assert_eq!(free_ok.as_bytes().len(), 16);
        let mut empty = SBufferIter::new_reader([&[][..], &[][..]]);
        let _ = RmFreeReply::read(&free_ok, &mut empty)?;

        Ok(())
    }

    #[test]
    fn rm_control_roundtrip_and_error() -> Result {
        let client = RmHandle::client_from_id(1)?;
        let req = TestCtrlParams {
            arg: 0x1234_5678,
            out: 0,
        };
        let cmd = RmControl::new(client.raw(), RM_SUBDEVICE_HANDLE.raw(), 0x2080_0101, &req);

        assert_eq!(cmd.variable_payload_len(), size_of::<TestCtrlParams>());
        let mut req_buf = [0u8; size_of::<TestCtrlParams>()];
        let mut wbuf = SBufferIter::new_writer([&mut req_buf[..], &mut []]);
        cmd.init_variable_payload(&mut wbuf)?;
        drop(wbuf);
        assert_eq!(&req_buf, req.as_bytes());

        // Simulate a reply carrying updated output parameters split across slices.
        let expected = TestCtrlParams {
            arg: 0x1234_5678,
            out: 0xcafe_babe,
        };
        let hdr = KBox::init(
            GspRmControlHeader::init(
                client.raw(),
                RM_SUBDEVICE_HANDLE.raw(),
                0x2080_0101,
                size_of::<TestCtrlParams>(),
            ),
            GFP_KERNEL,
        )?;
        let (p1, p2) = expected.as_bytes().split_at(3);
        let mut rbuf = SBufferIter::new_reader([p1, p2]);
        let reply = RmControlReply::<TestCtrlParams>::read(&hdr, &mut rbuf)?;
        assert_eq!(reply.params, expected);
        assert!(rbuf.is_empty());

        // Simulate a non-zero NV_STATUS error in reply header (`NV_ERR_NO_MEMORY`).
        let mut err_hdr_bytes = [0u8; size_of::<GspRmControlHeader>()];
        err_hdr_bytes.copy_from_slice(hdr.as_bytes());
        // `status` is the 4th `u32` field (byte offset 12) in `rpc_gsp_rm_control_v03_00`.
        err_hdr_bytes[12..16].copy_from_slice(&0x51u32.to_le_bytes());
        let err_hdr = GspRmControlHeader::from_bytes(&err_hdr_bytes).ok_or(EIO)?;
        let mut rbuf2 = SBufferIter::new_reader([p1, p2]);
        assert!(matches!(
            RmControlReply::<TestCtrlParams>::read(err_hdr, &mut rbuf2),
            Err(ENOMEM)
        ));

        Ok(())
    }
}
