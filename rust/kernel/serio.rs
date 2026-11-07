// SPDX-License-Identifier: GPL-2.0

//! Serio (Serial I/O) bus abstractions for safe Rust drivers.
//!
//! Provides a safe Rust interface for serio devices and drivers in the Linux kernel,
//! supporting input devices such as serial gamepads (e.g. Gravis Stinger), mice, and keyboards.

use crate::{
    device, //
    device_id::{
        IdTable as GenericIdTable, //
        RawDeviceId,               //
    }, //
    error::{
        to_result, //
        Result,    //
    }, //
    ffi::{
        c_int,   //
        c_uchar, //
        c_uint,  //
    }, //
    prelude::*, //
    types::{
        ForeignOwnable, //
        Opaque,         //
    }, //
    ThisModule, //
};
use core::{
    marker::PhantomData, //
    pin::Pin,            //
};

mod bindings {
    pub(super) use crate::bindings::*;

    #[allow(non_upper_case_globals)]
    pub(super) const irqreturn_IRQ_NONE: crate::bindings::irqreturn_t =
        crate::bindings::irqreturn::IRQ_NONE;
    #[allow(non_upper_case_globals)]
    pub(super) const irqreturn_IRQ_HANDLED: crate::bindings::irqreturn_t =
        crate::bindings::irqreturn::IRQ_HANDLED;
}

pub use crate::irq::IrqReturn;

/// Identifies supported serio hardware devices for auto-probing and matching.
#[repr(transparent)]
#[derive(Copy, Clone)]
pub struct DeviceId(bindings::serio_device_id);

impl DeviceId {
    /// Creates a new serio device identifier.
    #[inline]
    pub const fn new(type_: u8, extra: u8, id: u8, proto: u8) -> Self {
        Self(bindings::serio_device_id {
            type_,
            extra,
            id,
            proto,
        })
    }
}

// SAFETY: `DeviceId` is a `#[repr(transparent)]` wrapper around `bindings::serio_device_id`.
unsafe impl RawDeviceId for DeviceId {
    type RawType = bindings::serio_device_id;
}

/// Type alias for serio device ID tables.
pub type IdTable = &'static dyn GenericIdTable<DeviceId, ()>;

/// Creates a serio device table with a zero sentinel for module autoloading and matching.
#[macro_export]
macro_rules! serio_device_table {
    ($table_name:ident, [$($id:expr),* $(,)?]) => {
        $crate::module_device_table!(
            "serio",
            $crate::serio::DeviceId,
            $table_name,
            @none,
            [$($id),*]
        );
    };
}

/// A serio port device instance passed to driver callbacks.
#[repr(transparent)]
pub struct Device<Ctx: device::DeviceContext = device::Normal>(
    Opaque<bindings::serio>,
    PhantomData<Ctx>,
);

impl<Ctx: device::DeviceContext> Device<Ctx> {
    /// Returns the raw pointer to the underlying `struct serio`.
    #[inline]
    pub(crate) fn as_raw(&self) -> *mut bindings::serio {
        self.0.get()
    }

    /// Reads the physical device path into a buffer.
    #[inline]
    pub fn phys(&self) -> &[u8; 32] {
        // SAFETY: `self.as_raw()` points to a valid `struct serio`.
        unsafe { &(*self.as_raw()).phys }
    }
}

// SAFETY: `serio::Device` is a transparent wrapper of `struct serio`.
// The offset is guaranteed to point to a valid device field inside `serio::Device`.
unsafe impl<Ctx: device::DeviceContext> device::AsBusDevice<Ctx> for Device<Ctx> {
    const OFFSET: usize = core::mem::offset_of!(bindings::serio, dev);
}

kernel::impl_device_context_deref!(unsafe { Device });

impl<Ctx: device::DeviceContext> AsRef<device::Device<Ctx>> for Device<Ctx> {
    #[inline]
    fn as_ref(&self) -> &device::Device<Ctx> {
        // SAFETY: By the type invariant of `Self`, `self.as_raw()` is a pointer to a valid
        // `struct serio`.
        let dev = unsafe { core::ptr::addr_of_mut!((*self.as_raw()).dev) };

        // SAFETY: `dev` points to a valid `struct device`.
        unsafe { device::Device::from_raw(dev) }
    }
}

/// Trait implemented by serio device drivers.
pub trait Driver: Send + Sync + Sized {
    /// Context data stored per connected device instance.
    type Data: ForeignOwnable + Send + Sync;

    /// Pending resources allocated during probe to be published after the port opens.
    type Pending;

    /// Published device handle created after the port opens.
    type Published;

    /// Device ID match table.
    const ID_TABLE: IdTable;

    /// Initializes driver data before the port is opened.
    fn init(dev: &Device<device::Bound>) -> Result<(Self::Data, Self::Pending)>;

    /// Registers/publishes child devices in process context after `serio_open` succeeds.
    fn start(pending: Self::Pending) -> Result<Self::Published>;

    /// Attaches the published child device under `serio_pause_rx` to eliminate races.
    fn attach(
        data: &mut <Self::Data as ForeignOwnable>::BorrowedMut<'_>,
        published: Self::Published,
    );

    /// Called in interrupt context when a new byte arrives from the serio port.
    fn interrupt(
        data: &mut <Self::Data as ForeignOwnable>::BorrowedMut<'_>,
        byte: u8,
        flags: u32,
    ) -> IrqReturn;

    /// Called when the device is disconnected.
    #[inline]
    fn disconnect(_data: Self::Data) {}
}

/// Driver adapter that bridges the safe Rust [`Driver`] trait to the C serio bus subsystem.
pub struct Registration<T: Driver> {
    drv: Pin<KBox<Opaque<bindings::serio_driver>>>,
    _p: PhantomData<T>,
}

impl<T: Driver> Registration<T> {
    /// Registers a serio driver with the kernel.
    pub fn new(
        name: &'static CStr,
        description: &'static CStr,
        module: &'static ThisModule,
    ) -> Result<Self> {
        let drv = bindings::serio_driver {
            description: description.as_char_ptr(),
            id_table: T::ID_TABLE.as_ptr(),
            manual_bind: false,
            write_wakeup: None,
            interrupt: Some(Self::interrupt_callback),
            connect: Some(Self::connect_callback),
            reconnect: None,
            fast_reconnect: None,
            disconnect: Some(Self::disconnect_callback),
            cleanup: None,
            driver: bindings::device_driver {
                name: name.as_char_ptr(),
                ..Default::default()
            },
        };

        let drv_box = KBox::into_pin(KBox::new(Opaque::new(drv), GFP_KERNEL)?);

        // SAFETY: `drv_box` is pinned on the kernel heap at a permanent address.
        // `module` and `name` are valid static references.
        let ret = unsafe {
            bindings::__serio_register_driver(drv_box.get(), module.as_ptr(), name.as_char_ptr())
        };
        to_result(ret)?;

        Ok(Self {
            drv: drv_box,
            _p: PhantomData,
        })
    }

    /// # Safety
    ///
    /// Must only be invoked by the serio subsystem when a matching port is probed.
    /// `serio` and `drv` must be valid non-null pointers provided by the kernel.
    unsafe extern "C" fn connect_callback(
        serio: *mut bindings::serio,
        drv: *mut bindings::serio_driver,
    ) -> c_int {
        if serio.is_null() {
            return crate::error::code::EINVAL.to_errno();
        }

        // SAFETY: `serio` is valid. `Device<Bound>` is repr(transparent).
        let dev = unsafe { &*(serio.cast::<Device<device::Bound>>()) };

        // 1. Initialize driver data before port is opened.
        let (data, pending) = match T::init(dev) {
            Ok(d) => d,
            Err(e) => return e.to_errno(),
        };

        let raw_data = data.into_foreign();

        // 2. Set drvdata BEFORE opening port so interrupts never encounter NULL.
        // SAFETY: `serio` is valid; store driver data pointer.
        unsafe {
            bindings::serio_set_drvdata(serio, raw_data.cast());
        }

        // 3. Open serio port.
        // SAFETY: `serio` and `drv` are valid non-null pointers provided by the kernel.
        let ret = unsafe { bindings::serio_open(serio, drv) };
        if ret != 0 {
            // SAFETY: Clean up drvdata if open failed.
            unsafe {
                bindings::serio_set_drvdata(serio, core::ptr::null_mut());
                let data = <T::Data as ForeignOwnable>::from_foreign(raw_data);
                T::disconnect(data);
            }
            return ret;
        }

        // 4. Publish child devices in process context now that port is successfully opened.
        let published = match T::start(pending) {
            Ok(p) => p,
            Err(e) => {
                // SAFETY: Close port and clean up if device publication failed.
                unsafe {
                    bindings::serio_close(serio);
                    bindings::serio_set_drvdata(serio, core::ptr::null_mut());
                    let data = <T::Data as ForeignOwnable>::from_foreign(raw_data);
                    T::disconnect(data);
                }
                return e.to_errno();
            }
        };

        // 5. Attach published resources under `serio_pause_rx` to eliminate races with interrupts.
        // SAFETY: `serio_pause_rx` holds `serio->lock`, preventing concurrent interrupt execution.
        unsafe {
            bindings::serio_pause_rx(serio);
            {
                let mut borrowed = <T::Data as ForeignOwnable>::borrow_mut(raw_data);
                T::attach(&mut borrowed, published);
            }
            bindings::serio_continue_rx(serio);
        }

        0
    }

    /// # Safety
    ///
    /// Must only be invoked by the serio subsystem during an interrupt on a connected port.
    /// `serio` must be a valid pointer.
    unsafe extern "C" fn interrupt_callback(
        serio: *mut bindings::serio,
        data: c_uchar,
        flags: c_uint,
    ) -> bindings::irqreturn_t {
        // SAFETY: `serio` is valid.
        let raw = unsafe { bindings::serio_get_drvdata(serio) };
        if raw.is_null() {
            return bindings::irqreturn_IRQ_NONE;
        }

        // SAFETY: `raw` was created via `into_foreign()` in `connect_callback`.
        let mut borrowed = unsafe { <T::Data as ForeignOwnable>::borrow_mut(raw) };
        match T::interrupt(&mut borrowed, data, flags) {
            IrqReturn::None => bindings::irqreturn_IRQ_NONE,
            IrqReturn::Handled => bindings::irqreturn_IRQ_HANDLED,
        }
    }

    /// # Safety
    ///
    /// Must only be invoked by the serio subsystem when disconnecting a port.
    /// `serio` must be a valid pointer.
    unsafe extern "C" fn disconnect_callback(serio: *mut bindings::serio) {
        // SAFETY: `serio` is valid.
        let raw = unsafe { bindings::serio_get_drvdata(serio) };
        if raw.is_null() {
            return;
        }

        // SAFETY: Close port, clear drvdata, and pass owned data back to disconnect.
        unsafe {
            bindings::serio_close(serio);
            bindings::serio_set_drvdata(serio, core::ptr::null_mut());
            let data = <T::Data as ForeignOwnable>::from_foreign(raw);
            T::disconnect(data);
        }
    }
}

impl<T: Driver> Drop for Registration<T> {
    #[inline]
    fn drop(&mut self) {
        // SAFETY: Unregister driver with kernel. `self.drv` is valid and registered.
        unsafe {
            bindings::serio_unregister_driver(self.drv.get());
        }
    }
}

// SAFETY: `Registration` can be safely sent to another thread.
unsafe impl<T: Driver> Send for Registration<T> {}
// SAFETY: `Registration` can be safely shared across threads.
unsafe impl<T: Driver> Sync for Registration<T> {}
