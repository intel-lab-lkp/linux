// SPDX-License-Identifier: GPL-2.0

//! Input subsystem abstractions for safe Rust drivers.
//!
//! Provides a safe Rust object-oriented interface around Linux `struct input_dev`,
//! ensuring safe allocation, capability configuration, registration, and RAII cleanup.

use crate::{
    bindings, device,
    error::{
        code::{EINVAL, ENOMEM},
        Result,
    },
    prelude::*,
    str::CStr,
};
use core::ptr::NonNull;

/// Bus types for input devices.
pub mod bus {
    use super::*;

    /// PCI bus.
    pub const PCI: u16 = bindings::BUS_PCI as u16;
    /// USB bus.
    pub const USB: u16 = bindings::BUS_USB as u16;
    /// RS232 serial bus.
    pub const RS232: u16 = bindings::BUS_RS232 as u16;
}

/// Event types reported by input devices.
pub mod event_type {
    use super::*;

    /// Key or button press/release events.
    pub const KEY: u32 = bindings::EV_KEY;
    /// Absolute axis movement events.
    pub const ABS: u32 = bindings::EV_ABS;
}

/// An allocated input device being configured prior to registration.
pub struct AllocatedDevice {
    ptr: NonNull<bindings::input_dev>,
}

impl AllocatedDevice {
    /// Allocates a new input device.
    pub fn new() -> Result<Self> {
        // SAFETY: `input_allocate_device` returns either a valid pointer or NULL.
        let ptr = unsafe { bindings::input_allocate_device() };
        let ptr = NonNull::new(ptr).ok_or(ENOMEM)?;

        Ok(Self { ptr })
    }

    /// Sets the human-readable device name.
    #[inline]
    pub fn set_name(&mut self, name: &'static CStr) {
        // SAFETY: `self.ptr` is valid and `name` has static lifetime.
        unsafe {
            (*self.ptr.as_ptr()).name = name.as_char_ptr().cast();
        }
    }

    /// Sets the physical location string.
    ///
    /// The input core does not copy the string and requires it to remain valid
    /// throughout the device's lifetime, so a static NUL-terminated C string is required.
    #[inline]
    pub fn set_phys(&mut self, phys: &'static CStr) {
        // SAFETY: `self.ptr` is valid and `phys` has static lifetime.
        unsafe {
            (*self.ptr.as_ptr()).phys = phys.as_char_ptr().cast();
        }
    }

    /// Sets device identifier (bus type, vendor, product, version).
    #[inline]
    pub fn set_id(&mut self, bustype: u16, vendor: u16, product: u16, version: u16) {
        // SAFETY: `self.ptr` is valid.
        unsafe {
            let dev = self.ptr.as_ptr();
            (*dev).id.bustype = bustype;
            (*dev).id.vendor = vendor;
            (*dev).id.product = product;
            (*dev).id.version = version;
        }
    }

    /// Sets the parent device for this input device.
    #[inline]
    pub fn set_parent(&mut self, parent: &device::Device) {
        // SAFETY: `self.ptr` is valid, and `parent.as_raw()` returns a valid `struct device`.
        unsafe {
            (*self.ptr.as_ptr()).dev.parent = parent.as_raw();
        }
    }

    /// Enables support for a capability (e.g. key or axis).
    #[inline]
    pub fn set_capability(&mut self, type_: u32, code: u32) {
        // SAFETY: `self.ptr` is valid and type/code are valid capability values.
        unsafe {
            bindings::input_set_capability(self.ptr.as_ptr(), type_, code);
        }
    }

    /// Sets parameter limits for an absolute axis.
    ///
    /// Bounds-checks `axis < ABS_CNT` (0x40) to prevent out-of-bounds writes
    /// to the `absinfo` array in `struct input_dev`.
    pub fn set_abs_params(
        &mut self,
        axis: u32,
        min: i32,
        max: i32,
        fuzz: i32,
        flat: i32,
    ) -> Result {
        if axis >= bindings::ABS_CNT {
            return Err(EINVAL);
        }

        // SAFETY: `self.ptr` is valid and `axis` has been verified within bounds.
        unsafe {
            bindings::input_set_abs_params(self.ptr.as_ptr(), axis, min, max, fuzz, flat);
        }
        Ok(())
    }

    /// Registers the input device with the kernel input core.
    ///
    /// Consumes the `AllocatedDevice` and returns a [`RegisteredDevice`].
    pub fn register(self) -> Result<RegisteredDevice> {
        let ptr = self.ptr;
        // Don't run the AllocatedDevice drop destructor, registration takes ownership.
        core::mem::forget(self);

        // SAFETY: `ptr` is valid and was allocated by `input_allocate_device`.
        let ret = unsafe { bindings::input_register_device(ptr.as_ptr()) };
        if ret != 0 {
            // SAFETY: Free the allocated device if registration failed.
            unsafe {
                bindings::input_free_device(ptr.as_ptr());
            }
            return Err(crate::error::Error::from_errno(ret));
        }

        Ok(RegisteredDevice { ptr })
    }
}

impl Drop for AllocatedDevice {
    fn drop(&mut self) {
        // SAFETY: `self.ptr` was allocated by `input_allocate_device` and has not been registered.
        unsafe {
            bindings::input_free_device(self.ptr.as_ptr());
        }
    }
}

// SAFETY: `AllocatedDevice` exclusively owns its `input_dev` pointer and can be transferred
// across threads.
unsafe impl Send for AllocatedDevice {}

/// A registered input device capable of reporting events to userspace.
pub struct RegisteredDevice {
    ptr: NonNull<bindings::input_dev>,
}

impl RegisteredDevice {
    /// Reports a binary button or key state event.
    #[inline]
    pub fn report_key(&self, code: u32, value: bool) {
        // SAFETY: `self.ptr` is valid and registered with the input core.
        unsafe {
            bindings::input_report_key(self.ptr.as_ptr(), code, if value { 1 } else { 0 });
        }
    }

    /// Reports an absolute axis position value.
    #[inline]
    pub fn report_abs(&self, code: u32, value: i32) {
        // SAFETY: `self.ptr` is valid and registered with the input core.
        unsafe {
            bindings::input_report_abs(self.ptr.as_ptr(), code, value);
        }
    }

    /// Flushes and synchronizes all reported events into a single input packet.
    #[inline]
    pub fn sync(&self) {
        // SAFETY: `self.ptr` is valid and registered with the input core.
        unsafe {
            bindings::input_sync(self.ptr.as_ptr());
        }
    }
}

impl Drop for RegisteredDevice {
    fn drop(&mut self) {
        // SAFETY: `self.ptr` was successfully registered with `input_register_device`.
        // Unregistering automatically unbinds and frees the device.
        unsafe {
            bindings::input_unregister_device(self.ptr.as_ptr());
        }
    }
}

// SAFETY: `RegisteredDevice` can be safely transferred across threads.
unsafe impl Send for RegisteredDevice {}
// SAFETY: Event reporting on `input_dev` is thread-safe (protected by internal locks in the
// input core).
unsafe impl Sync for RegisteredDevice {}
