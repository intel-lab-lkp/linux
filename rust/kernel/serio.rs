// SPDX-License-Identifier: GPL-2.0

//! Serio (Serial I/O) bus abstractions for safe Rust drivers.
//!
//! Provides a safe Rust interface for serio devices and drivers in the Linux kernel,
//! supporting input devices such as serial gamepads (e.g. Gravis Stinger), mice, and keyboards.

use crate::{
    bindings, device,
    device_id::{IdTable as GenericIdTable, RawDeviceId},
    error::{to_result, Result},
    ffi::{c_int, c_uchar, c_uint},
    prelude::*,
    types::{ForeignOwnable, Opaque},
    ThisModule,
};
use core::{marker::PhantomData, ops::Deref, pin::Pin, ptr::NonNull};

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
pub struct Device {
    ptr: NonNull<bindings::serio>,
}

impl Device {
    /// Returns the raw pointer to the underlying `struct serio`.
    #[inline]
    pub fn as_raw(&self) -> *mut bindings::serio {
        self.ptr.as_ptr()
    }

    /// Reads the physical device path into a buffer.
    #[inline]
    pub fn phys(&self) -> &[u8; 32] {
        // SAFETY: `self.ptr` points to a valid `struct serio`.
        unsafe { &(*self.ptr.as_ptr()).phys }
    }
}

impl AsRef<device::Device> for Device {
    #[inline]
    fn as_ref(&self) -> &device::Device {
        // SAFETY: `self.ptr` points to a valid `struct serio`, which embeds `struct device dev`.
        unsafe {
            let dev = core::ptr::addr_of_mut!((*self.ptr.as_ptr()).dev);
            device::Device::from_raw(dev)
        }
    }
}

impl Deref for Device {
    type Target = device::Device;

    #[inline]
    fn deref(&self) -> &Self::Target {
        self.as_ref()
    }
}

/// Trait implemented by serio device drivers.
pub trait Driver: Send + Sync + Sized {
    /// Context data stored per connected device instance.
    type Data: ForeignOwnable + Send + Sync;

    /// Device ID match table.
    const ID_TABLE: IdTable;

    /// Called when a matching serio port is detected.
    fn connect(dev: &mut Device) -> Result<Self::Data>;

    /// Called in interrupt context when a new byte arrives from the serio port.
    fn interrupt(
        data: &mut <Self::Data as ForeignOwnable>::BorrowedMut<'_>,
        byte: u8,
        flags: u32,
    ) -> IrqReturn;

    /// Called when the device is disconnected.
    fn disconnect(_data: Self::Data) {}
}

/// Driver adapter that bridges the safe Rust [`Driver`] trait to the C serio bus subsystem.
pub struct Registration<T: Driver> {
    drv: Pin<KBox<Opaque<bindings::serio_driver>>>,
    _p: PhantomData<T>,
}

impl<T: Driver> Registration<T> {
    /// Registers a serio driver with the kernel.
    pub fn new(name: &'static CStr, module: &'static ThisModule) -> Result<Self> {
        let drv = bindings::serio_driver {
            description: name.as_char_ptr(),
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
        let Some(serio_nn) = NonNull::new(serio) else {
            return crate::error::code::EINVAL.to_errno();
        };

        // SAFETY: `serio` and `drv` are valid non-null pointers provided by the kernel.
        let ret = unsafe { bindings::serio_open(serio, drv) };
        if ret != 0 {
            return ret;
        }

        let mut dev = Device { ptr: serio_nn };

        let data = match T::connect(&mut dev) {
            Ok(d) => d,
            Err(e) => {
                // SAFETY: Close the opened port on probe error.
                unsafe { bindings::serio_close(serio) };
                return e.to_errno();
            }
        };

        let raw_data = data.into_foreign();
        // SAFETY: `serio` is valid; store driver data pointer.
        unsafe {
            bindings::serio_set_drvdata(serio, raw_data.cast());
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
            return bindings::irqreturn::IRQ_NONE;
        }

        // SAFETY: `raw` was created via `into_foreign()` in `connect_callback`.
        let mut borrowed = unsafe { <T::Data as ForeignOwnable>::borrow_mut(raw) };
        let ret = T::interrupt(&mut borrowed, data, flags);
        bindings::irqreturn_t(ret as c_uint)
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
