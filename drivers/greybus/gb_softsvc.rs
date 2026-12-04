// SPDX-License-Identifier: GPL-2.0

//! Greybus software SVC.
//!
//! A Greybus network needs an SVC to bring interfaces up and to connect their CPorts to the AP.
//! Transports that carry Greybus without one - a UART or an I2C bus rather than a UniPro network -
//! have to provide it themselves.
//!
//! This module implements that SVC in software.

use kernel::{
    alloc::Flags,
    c_str,
    error::code,
    faux,
    greybus::{
        self,
        hd,
        protocols,
        CPORT_ID_MAX,
        GB_OPERATION_SIZE_MAX, //
    },
    id_pool::IdPool,
    new_spinlock,
    prelude::*,
    sync::{
        aref::ARef,
        Arc,
        Completion,
        SpinLock, //
    },
    transmute::AsBytes,
};
use pin_init::init_array_from_fn;

const SVC_VERSION_MAJOR: u8 = 0;
const SVC_VERSION_MINOR: u8 = 1;

const ENDO_ID: u16 = 0;
const AP_INF_ID: u8 = 0;

const TOSHIBA_DMID: u32 = 0x0126;

const MAX_INTF_ID: u8 = u8::MAX;
const INTF_ID_START: u8 = 1;
const INTF_MAP_LEN: usize = (MAX_INTF_ID - INTF_ID_START) as usize;

#[repr(C, packed)]
struct Msg<P> {
    hdr: protocols::GbOperationMsgHdr,
    payload: P,
}

// SAFETY: `Msg` is `repr(C, packed)`, so it has no padding between its fields, and both fields
// are `AsBytes`, so neither has uninitialized bytes of its own.
unsafe impl<P: AsBytes> AsBytes for Msg<P> {}

impl<P> Msg<P> {
    const GB_SIZE: u16 = size_of::<Self>() as u16;

    /// Builds a request of type `ty`.
    ///
    /// An `operation_id` of zero marks a unidirectional request, for which the AP sends no
    /// response.
    const fn request(operation_id: u16, ty: u8, payload: P) -> Self {
        Self {
            hdr: protocols::GbOperationMsgHdr::new(Self::GB_SIZE, operation_id, ty, 0),
            payload,
        }
    }

    /// Builds the response to `request`, carrying `result`.
    const fn response(request: &protocols::GbOperationMsgHdr, result: u8, payload: P) -> Self {
        Self {
            hdr: protocols::GbOperationMsgHdr::new(
                Self::GB_SIZE,
                request.operation_id(),
                request.msg_type() | protocols::MESSAGE_TYPE_RESPONSE,
                result,
            ),
            payload,
        }
    }
}

const _: () = assert!(size_of::<Msg<()>>() == size_of::<protocols::GbOperationMsgHdr>());

module! {
    type: GreybusSoftSvc,
    name: "gb_softsvc",
    authors: ["Ayush Singh <ayush@beagleboard.org>"],
    description: "Greybus software SVC implementation",
    license: "GPL",
}

kernel::sync::global_lock! {
    unsafe(uninit) static GLOBAL_STATE: Mutex<Option<GlobalState>> = None;
}

struct GlobalState {
    svc: Arc<Svc>,
    gb_hd: ARef<hd::Device>,
}

impl GlobalState {
    fn new(svc: Arc<Svc>, gb_hd: ARef<hd::Device>) -> Self {
        Self { svc, gb_hd }
    }
}

#[pin_data]
struct Svc {
    #[pin]
    svc_operation_id: SpinLock<IdPool>,
    // Pos 0 = INTF_ID_START
    #[pin]
    intf_map: SpinLock<[Option<Arc<dyn InterfaceOps>>; INTF_MAP_LEN]>,
    /// Completed when the SVC handshake has finished, successfully or not.
    #[pin]
    handshake: Completion,
}

impl Svc {
    fn new() -> impl PinInit<Self, Error> {
        pin_init!(Self {
            intf_map <- new_spinlock!(init_array_from_fn(|_| None)),
            handshake <- Completion::new(),
            svc_operation_id <- new_spinlock!(IdPool::with_capacity(u16::MAX.into(), GFP_KERNEL)?)
        }? Error)
    }

    fn new_operation_id(&self) -> Result<u16> {
        let mut ida = self.svc_operation_id.lock();
        let res = ida.find_unused_id(1).ok_or(code::EOVERFLOW)?.acquire() as u16;

        Ok(res)
    }

    fn release_operation_id(&self, id: u16) {
        let mut ida = self.svc_operation_id.lock();
        ida.release_id(id as usize);
    }

    fn map_insert(&self, intfs: &[Arc<dyn InterfaceOps>]) -> Result<u8> {
        fn find_empty_window(
            intf_map: &[Option<Arc<dyn InterfaceOps>>; INTF_MAP_LEN],
            count: usize,
        ) -> Result<u8> {
            for (id, window) in intf_map.windows(count).enumerate() {
                if window.iter().all(|x| x.is_none()) {
                    return Ok(id as u8);
                }
            }

            Err(code::EOVERFLOW)
        }

        let mut guard = self.intf_map.lock();

        let pos = find_empty_window(&guard, intfs.len())?;
        for (i, intf) in intfs.iter().cloned().enumerate() {
            guard[usize::from(pos) + i] = Some(intf);
        }

        Ok(pos + INTF_ID_START)
    }

    fn map_remove(&self, primary_id: u8, intf_count: u8, dev: &kernel::device::Device) {
        let id = match primary_id.checked_sub(INTF_ID_START) {
            Some(x) => x,
            None => {
                dev_warn!(dev, "Invalid interface id");
                return;
            }
        };

        for i in 0..intf_count {
            // Drop outside the lock: this may be the last reference, and the node's `Drop` may
            // sleep. `let _ =` would drop it before the guard, while the lock is still held.
            let intf = self.intf_map.lock()[usize::from(id + i)].take();
            drop(intf);
        }
    }

    fn intf_by_id(&self, id: u8) -> Result<Arc<dyn InterfaceOps>> {
        let id = id - INTF_ID_START;
        let guard = self.intf_map.lock();

        guard
            .get(usize::from(id))
            .ok_or(code::ENODEV)?
            .as_ref()
            .ok_or(code::ENODEV)
            .cloned()
    }

    fn send_request<P: AsBytes>(&self, hd: &hd::Device, ty: u8, payload: P) -> Result<()> {
        let msg = Msg::request(self.new_operation_id()?, ty, payload);
        hd.data_rcvd(protocols::GB_SVC_CPORT_ID, msg.as_bytes());
        Ok(())
    }

    fn module_insert(&self, hd: &hd::Device, intfs: &[Arc<dyn InterfaceOps>]) -> Result<u8> {
        let intf_id = self.map_insert(intfs)?;
        // map_insert already checks that intf len fits in u8
        let intf_count = intfs.len() as u8;

        let payload = protocols::GbSvcModuleInsertedRequest::new(intf_id, intf_count, 0);
        let res = self.send_request(hd, protocols::GB_SVC_TYPE_MODULE_INSERTED, payload);

        if res.is_err() {
            self.map_remove(intf_id, intf_count, hd.as_ref());
        }

        res.map(|()| intf_id)
    }

    fn module_remove(&self, hd: &hd::Device, intf_id: u8, intf_count: u8) {
        let payload = protocols::GbSvcModuleRemovedRequest::new(intf_id);
        let res = self.send_request(hd, protocols::GB_SVC_TYPE_MODULE_REMOVED, payload);

        if res.is_err() {
            dev_warn!(
                hd.as_ref(),
                "Failed to send module_removed svc request for {}",
                intf_id
            );
        }

        // The ids stay taken until the core has removed the module, or a new module could be
        // given them while the old connections still exist.
        hd.svc_flush();

        self.map_remove(intf_id, intf_count, hd.as_ref());
    }

    fn send_version(&self, hd: &hd::Device) -> Result<()> {
        dev_info!(hd.as_ref(), "Sending SVC version request");

        let payload = protocols::GbSvcVersionRequest::new(SVC_VERSION_MAJOR, SVC_VERSION_MINOR);
        self.send_request(hd, protocols::GB_SVC_TYPE_PROTOCOL_VERSION, payload)?;

        Ok(())
    }

    fn send_svc_hello(&self, hd: &hd::Device) -> Result<()> {
        dev_info!(hd.as_ref(), "Sending SVC Hello request");

        let payload = protocols::GbSvcHelloRequest::new(ENDO_ID, AP_INF_ID);
        self.send_request(hd, protocols::GB_SVC_TYPE_SVC_HELLO, payload)?;

        Ok(())
    }

    fn send_response<P: AsBytes>(
        &self,
        hd: &hd::Device,
        msg: &protocols::GbOperationMsgHdr,
        payload: P,
    ) {
        let msg = Msg::response(msg, 0, payload);
        hd.data_rcvd(protocols::GB_SVC_CPORT_ID, msg.as_bytes());
    }

    fn intf_set_pwrm(&self, hd: &hd::Device, msg: &greybus::Message) -> Result<()> {
        let req_msg: &protocols::GbSvcIntfSetPwrmRequest = msg.payload().ok_or(code::EINVAL)?;
        let result_code = if req_msg.tx_mode() == protocols::GB_SVC_UNIPRO_HIBERNATE_MODE
            && req_msg.rx_mode() == protocols::GB_SVC_UNIPRO_HIBERNATE_MODE
        {
            protocols::GB_SVC_SETPWRM_PWR_OK
        } else {
            protocols::GB_SVC_SETPWRM_PWR_LOCAL
        };

        let payload = protocols::GbSvcIntfSetPwrmResponse::new(result_code);
        self.send_response(hd, msg.header(), payload);

        Ok(())
    }

    fn dme_peer_get(&self, hd: &hd::Device, hdr: &protocols::GbOperationMsgHdr) {
        let payload = protocols::GbSvcDmePeerGetResponse::new(0, TOSHIBA_DMID);
        self.send_response(hd, hdr, payload);
    }

    fn dme_peer_set(&self, hd: &hd::Device, hdr: &protocols::GbOperationMsgHdr) {
        let payload = protocols::GbSvcDmePeerSetResponse::new(0);
        self.send_response(hd, hdr, payload);
    }

    fn pwrmon_rail_count_get(&self, hd: &hd::Device, hdr: &protocols::GbOperationMsgHdr) {
        let payload = protocols::GbSvcPwrmonRailCountGetResponse::new(0);
        self.send_response(hd, hdr, payload);
    }

    fn intf_vsys_enable_disable(&self, hd: &hd::Device, hdr: &protocols::GbOperationMsgHdr) {
        let payload = protocols::GbSvcIntfVsysResponse::new(protocols::GB_SVC_INTF_VSYS_OK);
        self.send_response(hd, hdr, payload);
    }

    fn intf_refclk_enable_disable(&self, hd: &hd::Device, hdr: &protocols::GbOperationMsgHdr) {
        let payload = protocols::GbSvcIntfRefclkResponse::new(protocols::GB_SVC_INTF_REFCLK_OK);
        self.send_response(hd, hdr, payload);
    }

    fn intf_unipro_enable_disable(&self, hd: &hd::Device, hdr: &protocols::GbOperationMsgHdr) {
        let payload = protocols::GbSvcIntfUniproResponse::new(protocols::GB_SVC_INTF_UNIPRO_OK);
        self.send_response(hd, hdr, payload);
    }

    fn intf_activate(&self, hd: &hd::Device, msg: &greybus::Message) {
        let payload = protocols::GbSvcIntfActivateResponse::new(
            protocols::GB_SVC_OP_SUCCESS,
            protocols::GB_SVC_INTF_TYPE_GREYBUS,
        );

        // TODO: Maybe call a callback?

        self.send_response(hd, msg.header(), payload);
    }

    fn intf_resume(&self, hd: &hd::Device, msg: &greybus::Message) {
        let payload = protocols::GbSvcIntfResumeResponse::new(protocols::GB_SVC_OP_SUCCESS);

        // TODO: Maybe call a callback?

        self.send_response(hd, msg.header(), payload);
    }

    fn conn_create(&self, hd: &hd::Device, msg: &greybus::Message) -> Result<()> {
        // TODO: Evaluate if we need to add callback to InterfaceOps
        self.send_response(hd, msg.header(), ());

        Ok(())
    }

    fn conn_destroy(&self, hd: &hd::Device, msg: &greybus::Message) -> Result<()> {
        // TODO: Evaluate if we need to add callback to InterfaceOps
        self.send_response(hd, msg.header(), ());

        Ok(())
    }
}

struct GbHdDriver(Arc<Svc>);

impl GbHdDriver {
    fn svc_handler(&self, hd: &hd::Device, msg: &greybus::Message) -> Result<()> {
        let hdr = msg.header();

        if hdr.is_response() {
            self.0.release_operation_id(hdr.operation_id());
        }

        if hdr.is_response() && hdr.result() != protocols::GB_OP_SUCCESS {
            dev_err!(
                hd.as_ref(),
                "SVC request 0x{:02x} failed: {}\n",
                hdr.request_type(),
                hdr.result()
            );

            if matches!(
                hdr.request_type(),
                protocols::GB_SVC_TYPE_PROTOCOL_VERSION | protocols::GB_SVC_TYPE_SVC_HELLO
            ) {
                self.0.handshake.complete_all();
            }

            return Ok(());
        }

        match (hdr.is_response(), hdr.request_type()) {
            (
                false,
                protocols::GB_SVC_TYPE_INTF_DEVICE_ID
                | protocols::GB_SVC_TYPE_ROUTE_CREATE
                | protocols::GB_SVC_TYPE_ROUTE_DESTROY
                | protocols::GB_SVC_TYPE_PING,
            ) => self.0.send_response(hd, hdr, ()),
            (false, protocols::GB_SVC_TYPE_CONN_CREATE) => self.0.conn_create(hd, msg)?,
            (false, protocols::GB_SVC_TYPE_CONN_DESTROY) => self.0.conn_destroy(hd, msg)?,
            (false, protocols::GB_SVC_TYPE_DME_PEER_GET) => self.0.dme_peer_get(hd, hdr),
            (false, protocols::GB_SVC_TYPE_DME_PEER_SET) => self.0.dme_peer_set(hd, hdr),
            (false, protocols::GB_SVC_TYPE_INTF_SET_PWRM) => self.0.intf_set_pwrm(hd, msg)?,
            (false, protocols::GB_SVC_TYPE_PWRMON_RAIL_COUNT_GET) => {
                self.0.pwrmon_rail_count_get(hd, hdr)
            }
            (
                false,
                protocols::GB_SVC_TYPE_INTF_VSYS_ENABLE | protocols::GB_SVC_TYPE_INTF_VSYS_DISABLE,
            ) => self.0.intf_vsys_enable_disable(hd, hdr),
            (
                false,
                protocols::GB_SVC_TYPE_INTF_REFCLK_ENABLE
                | protocols::GB_SVC_TYPE_INTF_REFCLK_DISABLE,
            ) => self.0.intf_refclk_enable_disable(hd, hdr),
            (
                false,
                protocols::GB_SVC_TYPE_INTF_UNIPRO_ENABLE
                | protocols::GB_SVC_TYPE_INTF_UNIPRO_DISABLE,
            ) => self.0.intf_unipro_enable_disable(hd, hdr),
            (false, protocols::GB_SVC_TYPE_INTF_ACTIVATE) => self.0.intf_activate(hd, msg),
            (false, protocols::GB_SVC_TYPE_INTF_RESUME) => self.0.intf_resume(hd, msg),
            (true, protocols::GB_SVC_TYPE_PROTOCOL_VERSION) => {
                if let Err(e) = self.0.send_svc_hello(hd) {
                    dev_err!(hd.as_ref(), "Failed to send SVC Hello request: {e:?}\n");
                    self.0.handshake.complete_all();
                }
            }
            (true, protocols::GB_SVC_TYPE_SVC_HELLO) => {
                let global_state = GlobalState::new(self.0.clone(), hd.into());
                let _ = GLOBAL_STATE.lock().replace(global_state);
                self.0.handshake.complete_all();
            }
            (
                true,
                protocols::GB_SVC_TYPE_MODULE_INSERTED | protocols::GB_SVC_TYPE_MODULE_REMOVED,
            ) => {}
            (false, ty) => {
                dev_warn!(hd.as_ref(), "unsupported request 0x{:02x}\n", ty);
                let rsp = Msg::response(hdr, protocols::GB_OP_PROTOCOL_BAD, ());
                hd.data_rcvd(protocols::GB_SVC_CPORT_ID, rsp.as_bytes());
            }
            (true, ty) => dev_warn!(hd.as_ref(), "unexpected response 0x{:02x}\n", ty),
        };

        Ok(())
    }
}

#[vtable]
impl hd::HdDriver for GbHdDriver {
    fn message_send(
        data: &Self,
        hd: &hd::Device,
        dest_cport_id: u16,
        msg: &greybus::Message,
        gfp_mask: Flags,
    ) -> Result {
        if dest_cport_id == protocols::GB_SVC_CPORT_ID {
            data.svc_handler(hd, msg)
        } else {
            let conn = msg.operation().connection();
            let intf = data.0.intf_by_id(conn.interface().unwrap().id())?;

            let mut buf = KVec::with_capacity(msg.header().size().into(), gfp_mask)?;

            buf.extend_from_slice(msg.header().as_bytes(), gfp_mask)?;
            buf.extend_from_slice(msg.payload_bytes(), gfp_mask)?;

            intf.write(&buf, conn.intf_cport_id(), gfp_mask)
        }
    }

    fn message_cancel(_msg: &greybus::Message) {}
}

struct GreybusSoftSvc {
    _hd: hd::Registration<GbHdDriver>,
    _faux: faux::Registration,
}

impl kernel::Module for GreybusSoftSvc {
    fn init(_module: &'static ThisModule) -> Result<Self> {
        pr_info!("gb_softsvc (init)\n");

        // SAFETY: This runs once at module init, before anything else can reach `GLOBAL_STATE`.
        unsafe { GLOBAL_STATE.init() };

        let faux = faux::Registration::new(c_str!("gb-softsvc"), None)?;
        let svc = Arc::pin_init(Svc::new(), GFP_KERNEL)?;
        let data = GbHdDriver(svc.clone());

        let dev = faux.as_ref().as_ref();
        let hd = hd::Registration::new(dev, GB_OPERATION_SIZE_MAX, CPORT_ID_MAX + 1, Ok(data))?;

        svc.send_version(hd.as_ref())?;

        // The handshake runs on the SVC connection's workqueue. Wait for it, so `Module::new()`
        // works as soon as this module is loaded, and no handshake work is left once it is.
        svc.handshake.wait_for_completion();

        if GLOBAL_STATE.lock().is_none() {
            return Err(code::ENODEV);
        }

        Ok(GreybusSoftSvc {
            _hd: hd,
            _faux: faux,
        })
    }
}

impl Drop for GreybusSoftSvc {
    fn drop(&mut self) {
        let _ = GLOBAL_STATE.lock().take();
        pr_info!("gb_softsvc (exit)\n");
    }
}

/// The operations a Greybus interface provides.
///
/// A node is whatever sits behind an interface — a real transport, an in-kernel emulation, or
/// anything else that can accept Greybus traffic. This module does not care which.
pub trait InterfaceOps: Send + Sync {
    /// Delivers `data` to the node's `cport`.
    fn write(&self, data: &[u8], cport: u16, gfp_mask: Flags) -> Result<()>;
}

/// A module attached to the Greybus network.
pub struct Module {
    id: u8,
    intf_count: u8,
    gb_hd: ARef<hd::Device>,
    svc: Arc<Svc>,
}

impl Module {
    /// Attaches a new module made of `intfs` to the Greybus network.
    ///
    /// Dropping the returned [`Module`] removes it from the network.
    pub fn new(intfs: &[Arc<dyn InterfaceOps>]) -> Result<Self> {
        let Ok(intf_count) = u8::try_from(intfs.len()) else {
            return Err(code::E2BIG);
        };

        if intf_count == 0 {
            return Err(code::EINVAL);
        }

        let guard = GLOBAL_STATE.lock();
        let state = guard.as_ref().ok_or(code::EAGAIN)?;
        let id = state.svc.module_insert(&state.gb_hd, intfs)?;

        Ok(Self {
            id,
            intf_count,
            gb_hd: state.gb_hd.clone(),
            svc: state.svc.clone(),
        })
    }

    /// Delivers `msg`, received from interface `id` on its `cport`, to the Greybus core.
    ///
    /// `intf_id_rel` is the index of the interface within this module, e.g. 0, 1 or 2 for a
    /// module with three interfaces. `cport` is the interface-side CPort id.
    ///
    /// Fails with `EINVAL` if `intf_id_rel` is out of range or no connection is bound to that
    /// pair.
    pub fn submit_message(&self, intf_id_rel: u8, cport: u16, msg: &[u8]) -> Result<()> {
        if intf_id_rel >= self.intf_count {
            return Err(code::EINVAL);
        }

        self.gb_hd
            .data_rcvd_by_intf(self.id + intf_id_rel, cport, msg)
    }
}

/// Dropping the module removes it from the Greybus core and waits for that to finish, so no
/// [`InterfaceOps`] method of its interfaces runs after the drop returns.
///
/// This sleeps, and must not happen from within an [`InterfaceOps`] method.
impl Drop for Module {
    fn drop(&mut self) {
        self.svc
            .module_remove(&self.gb_hd, self.id, self.intf_count);
    }
}
