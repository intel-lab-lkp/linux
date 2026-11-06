// SPDX-License-Identifier: GPL-2.0

//! Input subsystem abstractions for safe Rust drivers.
//!
//! Provides a safe Rust object-oriented interface around Linux `struct input_dev`,
//! ensuring safe allocation, capability configuration, registration, and RAII cleanup.

use crate::{bindings, error::Result, prelude::*, str::CStr};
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
    /// I8042 PS/2 bus.
    pub const I8042: u16 = bindings::BUS_I8042 as u16;
}

/// Linux input event types.
pub mod event_type {
    use super::*;

    /// Synchronisation event.
    pub const SYN: u32 = bindings::EV_SYN;
    /// Key or button event.
    pub const KEY: u32 = bindings::EV_KEY;
    /// Relative movement event.
    pub const REL: u32 = bindings::EV_REL;
    /// Absolute movement event.
    pub const ABS: u32 = bindings::EV_ABS;
}

/// An allocated input device that hasn't been registered yet.
pub struct AllocatedDevice {
    ptr: NonNull<bindings::input_dev>,
}

impl AllocatedDevice {
    /// Allocates a new input device.
    pub fn new() -> Result<Self> {
        // SAFETY: `input_allocate_device` returns either a valid pointer or NULL.
        let ptr = unsafe { bindings::input_allocate_device() };
        let ptr = NonNull::new(ptr).ok_or(crate::error::code::ENOMEM)?;

        Ok(Self { ptr })
    }

    /// Sets the human-readable device name.
    pub fn set_name(&mut self, name: &'static CStr) {
        // SAFETY: `self.ptr` is valid and `name` has static lifetime.
        unsafe {
            (*self.ptr.as_ptr()).name = name.as_char_ptr().cast();
        }
    }

    /// Sets the physical location string.
    pub fn set_phys(&mut self, phys: *const u8) {
        // SAFETY: `self.ptr` is valid.
        unsafe {
            (*self.ptr.as_ptr()).phys = phys.cast();
        }
    }

    /// Sets device identifier (bus type, vendor, product, version).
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

    /// Enables support for a capability (e.g. key or axis).
    pub fn set_capability(&mut self, type_: u32, code: u32) {
        // SAFETY: `self.ptr` is valid and type/code are valid capability values.
        unsafe {
            bindings::input_set_capability(self.ptr.as_ptr(), type_, code);
        }
    }

    /// Sets parameter limits for an absolute axis.
    pub fn set_abs_params(&mut self, axis: u32, min: i32, max: i32, fuzz: i32, flat: i32) {
        // SAFETY: `self.ptr` is valid.
        unsafe {
            bindings::input_set_abs_params(self.ptr.as_ptr(), axis, min, max, fuzz, flat);
        }
    }

    /// Registers the input device with the kernel subsystem.
    ///
    /// Consumes the `AllocatedDevice` and returns a registered RAII handle [`RegisteredDevice`].
    pub fn register(self) -> Result<RegisteredDevice> {
        let dev_ptr = self.ptr.as_ptr();
        core::mem::forget(self);

        // SAFETY: `dev_ptr` was allocated by `input_allocate_device()`.
        let ret = unsafe { bindings::input_register_device(dev_ptr) };
        if ret != 0 {
            // SAFETY: Clean up on failure.
            unsafe {
                bindings::input_free_device(dev_ptr);
            }
            return Err(crate::error::Error::from_errno(ret));
        }

        // SAFETY: `dev_ptr` is known valid and non-null from `AllocatedDevice`.
        let ptr = unsafe { NonNull::new_unchecked(dev_ptr) };
        Ok(RegisteredDevice { ptr })
    }
}

impl Drop for AllocatedDevice {
    fn drop(&mut self) {
        // SAFETY: Device was allocated but not registered; free it cleanly.
        unsafe {
            bindings::input_free_device(self.ptr.as_ptr());
        }
    }
}

/// A registered input device capable of reporting events.
pub struct RegisteredDevice {
    ptr: NonNull<bindings::input_dev>,
}

impl RegisteredDevice {
    /// Reports a binary key/button press or release event.
    pub fn report_key(&self, code: u32, value: bool) {
        // SAFETY: `self.ptr` points to a valid registered `struct input_dev`.
        unsafe {
            bindings::input_report_key(self.ptr.as_ptr(), code, if value { 1 } else { 0 });
        }
    }

    /// Reports an absolute axis coordinate.
    pub fn report_abs(&self, axis: u32, value: i32) {
        // SAFETY: `self.ptr` points to a valid registered `struct input_dev`.
        unsafe {
            bindings::input_report_abs(self.ptr.as_ptr(), axis, value);
        }
    }

    /// Synchronizes input events (signals completion of an event packet).
    pub fn sync(&self) {
        // SAFETY: `self.ptr` points to a valid registered `struct input_dev`.
        unsafe {
            bindings::input_sync(self.ptr.as_ptr());
        }
    }
}

impl Drop for RegisteredDevice {
    fn drop(&mut self) {
        // SAFETY: `self.ptr` is a valid registered device.
        // `input_unregister_device` automatically unregisters and frees it.
        unsafe {
            bindings::input_unregister_device(self.ptr.as_ptr());
        }
    }
}

// SAFETY: `RegisteredDevice` can be safely sent across threads (the input core is thread-safe).
unsafe impl Send for RegisteredDevice {}
// SAFETY: `RegisteredDevice` can be safely shared across threads.
unsafe impl Sync for RegisteredDevice {}
