// SPDX-License-Identifier: GPL-2.0

//! Hardware Monitoring (Hwmon) abstractions.
//!
//! C header: [`include/linux/hwmon.h`](srctree/include/linux/hwmon.h)
//!
//! This abstraction supports registering temperature sensors with the full standard
//! `temp[1-*]` attribute set, plus the chip-level attribute channel. Which attributes
//! a driver actually exposes is decided by [`Driver::is_visible`] /
//! [`Driver::chip_is_visible`]. Additional sensor types (voltage, current, power, fan)
//! and `read_string` are deferred to a future version.

use crate::{
    bindings,
    device::{Bound, Device},
    error::{from_err_ptr, from_result, Error, Result},
    error::code::{EINVAL, EOPNOTSUPP},
    ffi::{c_int, c_long},
    prelude::*,
    str::CStr,
};

use core::marker::{PhantomData, PhantomPinned};

/// Sensor type.
///
/// `Chip` corresponds to `hwmon_chip`, the first member of `enum hwmon_sensor_types`
/// and the channel carrying chip-level attributes such as `update_interval`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum SensorType {
    /// Chip-level attributes (`hwmon_chip_*`).
    Chip,
    /// Temperature sensor.
    Temp,
}

impl TryFrom<u32> for SensorType {
    type Error = Error;

    fn try_from(value: u32) -> Result<Self> {
        match value {
            bindings::hwmon_sensor_types_hwmon_chip => Ok(Self::Chip),
            bindings::hwmon_sensor_types_hwmon_temp => Ok(Self::Temp),
            _ => Err(EINVAL),
        }
    }
}

/// Temperature attributes covered by the abstraction layer.
///
/// This is the subset that can be expressed in terms of a temperature channel for any
/// sensor: input, limits, hysteresis and alarm flags. Attributes that exist only for
/// specific hardware (e.g. `crit`, `emergency`) are not part of the common shape and are
/// left out rather than modelled and then filtered per driver.
///
/// A driver only exposes the subset it implements; [`Driver::is_visible`]
/// returns `0` for the rest, and the hwmon core will not create the sysfs file.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum TempAttr {
    /// `temp1_input`, millidegrees Celsius, read-only.
    Input,
    /// `temp1_min` (low limit), millidegrees Celsius.
    Min,
    /// `temp1_max` (high limit), millidegrees Celsius.
    Max,
    /// `temp1_min_hyst`, millidegrees Celsius.
    MinHyst,
    /// `temp1_max_hyst`, millidegrees Celsius.
    MaxHyst,
    /// `temp1_min_alarm`, 0 or 1, read-only.
    MinAlarm,
    /// `temp1_max_alarm`, 0 or 1, read-only.
    MaxAlarm,
}

impl TryFrom<u32> for TempAttr {
    type Error = Error;

    fn try_from(value: u32) -> Result<Self> {
        match value {
            bindings::hwmon_temp_attributes_hwmon_temp_input => Ok(Self::Input),
            bindings::hwmon_temp_attributes_hwmon_temp_min => Ok(Self::Min),
            bindings::hwmon_temp_attributes_hwmon_temp_max => Ok(Self::Max),
            bindings::hwmon_temp_attributes_hwmon_temp_min_hyst => Ok(Self::MinHyst),
            bindings::hwmon_temp_attributes_hwmon_temp_max_hyst => Ok(Self::MaxHyst),
            bindings::hwmon_temp_attributes_hwmon_temp_min_alarm => Ok(Self::MinAlarm),
            bindings::hwmon_temp_attributes_hwmon_temp_max_alarm => Ok(Self::MaxAlarm),
            _ => Err(EOPNOTSUPP),
        }
    }
}

/// Chip-level attributes covered by the abstraction layer.
///
/// Mirror of the `hwmon_chip_*` attribute namespace. Only the attributes that are
/// meaningful for a generic chip are listed; the remaining ones are deferred until a
/// driver needs them.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum ChipAttr {
    /// `update_interval`, milliseconds.
    UpdateInterval,
}

impl TryFrom<u32> for ChipAttr {
    type Error = Error;

    fn try_from(value: u32) -> Result<Self> {
        match value {
            bindings::hwmon_chip_attributes_hwmon_chip_update_interval => Ok(Self::UpdateInterval),
            _ => Err(EOPNOTSUPP),
        }
    }
}

/// Bitmask declaring the temperature attribute set in the temperature channel info.
///
/// Derived from [`TempAttr`] so that the declared channel shape and the modelled
/// attribute set cannot drift apart. Visibility is filtered afterwards by
/// [`Driver::is_visible`].
const TEMP_ATTR_MASK: u32 = 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_input
    | 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_min
    | 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_max
    | 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_min_hyst
    | 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_max_hyst
    | 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_min_alarm
    | 1u32 << bindings::hwmon_temp_attributes_hwmon_temp_max_alarm;

/// Bitmask declaring the chip attribute set in the chip channel info.
///
/// Derived from [`ChipAttr`]. A driver that does not implement any chip attribute
/// leaves its `chip_config` zeroed, in which case no chip attribute file is created.
const CHIP_ATTR_MASK: u32 =
    1u32 << bindings::hwmon_chip_attributes_hwmon_chip_update_interval;

/// The hwmon driver trait.
///
/// # Concurrency and Driver Responsibilities
///
/// The hwmon C core provides **no internal locking** for attribute access. When user-space
/// reads or writes `/sys/class/hwmon/hwmon*/temp*_*`, the core directly invokes the
/// registered callbacks with a **shared `&self` reference** to `HwmonInner<T>`.
///
/// - **Read-only operations** ([`Driver::read`]) receiving `&self` are safe if the hardware
///   state is read-only or the driver uses interior mutability (e.g., `Mutex<HwState>`).
/// - **Write operations** ([`Driver::write`]) **must** synchronize mutable access inside the
///   driver implementation. Concurrent writes to the same attribute, or a write racing with
///   a read, are **not serialized by hwmon** -- the driver must use `Mutex`, `RwLock`, or
///   hardware-level atomics as appropriate.
///
/// **Lifetime guarantee**: The `drvdata` pointer (`&HwmonInner<T>`) remains valid for the
/// entire duration of every callback. `Drop::drop` calls `hwmon_device_unregister`, which
/// **blocks until all in-flight callbacks return** before releasing the allocation. Drivers
/// need not implement additional lifetime tracking beyond Rust's ownership model.
///
/// # Chip attributes
///
/// The three `chip_*` methods are optional. A driver that does not implement
/// [`Driver::chip_is_visible`] exposes no chip attribute at all: no entry is created in
/// the corresponding channel config, and the hwmon core never calls back for one.
#[vtable]
pub trait Driver: Send + Sync {
    /// Reads a temperature attribute value, in millidegrees Celsius.
    fn read(&self, attr: TempAttr, channel: u32) -> Result<c_long>;

    /// Writes a temperature attribute value, in millidegrees Celsius.
    fn write(&self, attr: TempAttr, channel: u32, value: c_long) -> Result<()>;

    /// Returns the sysfs file permission bits for a temperature attribute.
    fn is_visible(&self, attr: TempAttr, channel: u32) -> u16;

    /// Reads a chip-level attribute value.
    #[optional]
    fn chip_read(&self, _attr: ChipAttr) -> Result<c_long>;

    /// Writes a chip-level attribute value.
    #[optional]
    fn chip_write(&self, _attr: ChipAttr, _value: c_long) -> Result<()>;

    /// Returns the sysfs file permission bits for a chip-level attribute.
    #[optional]
    fn chip_is_visible(&self, _attr: ChipAttr) -> u16;
}

/// Adapter translating C hwmon callbacks to [`Driver`] trait method calls.
struct Adapter<T: Driver> {
    _p: PhantomData<T>,
}

impl<T: Driver> Adapter<T> {
    /// # Safety
    ///
    /// Called by the hwmon core during and after registration with the `drvdata`
    /// pointer set in `hwmon_device_register_with_info`. The pointer remains valid
    /// until `hwmon_device_unregister` returns in [`Registration`]'s `Drop`.
    unsafe extern "C" fn is_visible_callback(
        drvdata: *const core::ffi::c_void,
        type_: u32,
        attr: u32,
        channel: c_int,
    ) -> u16 {
        if drvdata.is_null() {
            return 0;
        }
        // SAFETY: `drvdata` is `inner_ptr` set in `Registration::new`. The
        // hwmon core's barrier in `hwmon_device_unregister` ensures this
        // pointer is valid for the lifetime of any callback invocation.
        let inner = unsafe { &*drvdata.cast::<HwmonInner<T>>() };

        match SensorType::try_from(type_) {
            Ok(SensorType::Chip) => match ChipAttr::try_from(attr) {
                // A driver that does not implement chip attributes exposes none.
                Ok(a) if T::HAS_CHIP_IS_VISIBLE => T::chip_is_visible(&inner.driver, a),
                _ => 0,
            },
            Ok(SensorType::Temp) => match TempAttr::try_from(attr) {
                // C core guarantees `channel >= 0`.
                Ok(a) => T::is_visible(&inner.driver, a, channel as u32),
                Err(_) => 0,
            },
            // Sensor types the abstraction does not model are invisible.
            Err(_) => 0,
        }
    }

    /// # Safety
    ///
    /// Called by the hwmon core. `dev` is the device created during registration, and `val`
    /// points to writable memory for the result. This callback is only installed when the
    /// driver implements at least one readable attribute kind.
    unsafe extern "C" fn read_callback(
        dev: *mut bindings::device,
        type_: u32,
        attr: u32,
        channel: c_int,
        val: *mut c_long,
    ) -> c_int {
        from_result(|| {
            // SAFETY: `dev_get_drvdata` returns the pointer set during registration, valid
            // until `hwmon_device_unregister` completes.
            let drvdata = unsafe { bindings::dev_get_drvdata(dev) };
            if drvdata.is_null() {
                return Err(EINVAL);
            }
            // SAFETY: `drvdata` is the `HwmonInner<T>` pointer set in `Registration::new`.
            // The hwmon core's barrier in `hwmon_device_unregister` keeps it valid for the
            // lifetime of every callback invocation.
            let inner = unsafe { &*drvdata.cast::<HwmonInner<T>>() };

            let result = match SensorType::try_from(type_)? {
                SensorType::Chip => T::chip_read(&inner.driver, ChipAttr::try_from(attr)?)?,
                // C core guarantees `channel >= 0`.
                SensorType::Temp => {
                    T::read(&inner.driver, TempAttr::try_from(attr)?, channel as u32)?
                }
            };

            // SAFETY: `val` is provided by the hwmon core and points to a valid `long`.
            unsafe { *val = result };
            Ok(0)
        })
    }

    /// # Safety
    ///
    /// Same `drvdata` argument as [`Self::read_callback`]. Additional constraints:
    ///
    /// - `Driver::write` receives `&self`; the driver implementation must synchronize
    ///   mutable access itself (`Mutex`/`RwLock`) -- hwmon does not serialize read/write.
    /// - Callback-side `&HwmonInner<T>` validity is identical: `Registration` not dropped
    ///   means the `KBox` allocation is alive, so the raw pointer may be dereferenced.
    ///
    /// `write` returns `Result<()>`; `from_result` converts errors to C errno (0 on success).
    unsafe extern "C" fn write_callback(
        dev: *mut bindings::device,
        type_: u32,
        attr: u32,
        channel: c_int,
        val: c_long,
    ) -> c_int {
        from_result(|| {
            // SAFETY: `dev_get_drvdata` returns the pointer set during registration, valid
            // until `hwmon_device_unregister` completes.
            let drvdata = unsafe { bindings::dev_get_drvdata(dev) };
            if drvdata.is_null() {
                return Err(EINVAL);
            }
            // SAFETY: `drvdata` is the `HwmonInner<T>` pointer set in `Registration::new`.
            // The hwmon core's barrier in `hwmon_device_unregister` keeps it valid for the
            // lifetime of every callback invocation.
            let inner = unsafe { &*drvdata.cast::<HwmonInner<T>>() };

            match SensorType::try_from(type_)? {
                SensorType::Chip => T::chip_write(&inner.driver, ChipAttr::try_from(attr)?, val)?,
                // C core guarantees `channel >= 0`.
                SensorType::Temp => {
                    T::write(&inner.driver, TempAttr::try_from(attr)?, channel as u32, val)?
                }
            }
            Ok(0)
        })
    }
}

/// Container holding the driver and all C structures for hwmon registration.
///
/// # Initialization Invariants (Self-Referential Structure)
///
/// `HwmonInner<T>` contains self-referential raw pointers that must be wired in a specific
/// order:
///
/// 1. **Field initialization**: All owned data (driver, ops, chip_config, chip_channel,
///    temp_config, temp_channel, etc.) are written into the `KBox` allocation first. Any
///    dynamic collections (e.g. `KVec` channels) must be fully built before step 2--
///    reallocation invalidates pointers.
///
/// 2. **Pointer wiring**: Once the final address is known, write raw pointers via `&raw mut`:
///    `chip_info.ops` points to `inner.ops`, `channel_info_array[0]` points to
///    `inner.chip_channel`, `channel_info_array[1]` to `inner.temp_channel`, etc. No external
///    references exist yet, so `&raw mut` is safe.
///
/// 3. **Pinning**: Call `Pin::new_unchecked` to freeze the address. From this point onward,
///    the allocation cannot move, ensuring all interior pointers remain valid.
///
/// 4. **Registration**: Pass `&inner.chip_info` and `&inner` (as drvdata) to
///    `hwmon_device_register_with_info`. C now holds these pointers until unregistration.
///
/// 5. **Deallocation fence**: `Drop::drop` calls `hwmon_device_unregister`, which blocks
///    until all callbacks return. Only after it returns is the `KBox` deallocated.
///
/// Violating this order (e.g., moving `inner` after wiring, or dropping before unregister)
/// results in **use-after-free or dangling pointers in C callbacks**.
struct HwmonInner<T: Driver> {
    driver: T,
    ops: bindings::hwmon_ops,
    chip_config: [u32; 1],
    temp_config: [u32; 2],
    chip_channel: bindings::hwmon_channel_info,
    temp_channel: bindings::hwmon_channel_info,
    channel_info_array: [*const bindings::hwmon_channel_info; 3],
    chip_info: bindings::hwmon_chip_info,
    _pin: PhantomPinned,
}

impl<T: Driver> HwmonInner<T> {
    /// Returns a placeholder with all pointer fields set to null. The returned structure is
    /// safe to drop -- no dynamic resources are held before registration completes.
    fn new_placeholder(driver: T) -> Self {
        // A driver that exposes no chip attribute must not advertise the chip channel
        // either: leaving `chip_config` zeroed makes the channel carry no attributes, and
        // `is_visible` would not be consulted for it in the first place.
        let chip_config = if T::HAS_CHIP_IS_VISIBLE {
            [CHIP_ATTR_MASK]
        } else {
            [0]
        };

        Self {
            driver,
            ops: bindings::hwmon_ops {
                is_visible: Some(Adapter::<T>::is_visible_callback),
                visible: 0,
                read: Some(Adapter::<T>::read_callback),
                read_string: None,
                write: Some(Adapter::<T>::write_callback),
            },
            chip_config,
            temp_config: [TEMP_ATTR_MASK, 0],
            chip_channel: bindings::hwmon_channel_info {
                type_: 0,
                config: core::ptr::null(),
            },
            temp_channel: bindings::hwmon_channel_info {
                type_: 0,
                config: core::ptr::null(),
            },
            channel_info_array: [
                core::ptr::null(),
                core::ptr::null(),
                core::ptr::null(),
            ],
            chip_info: bindings::hwmon_chip_info {
                ops: core::ptr::null(),
                info: core::ptr::null(),
            },
            _pin: PhantomPinned,
        }
    }
}

/// A registered hwmon device.
pub struct Registration<T: Driver> {
    hwmon_dev: *mut bindings::device,
    // Held exclusively for drop ordering: keeps `HwmonInner<T>` alive until
    // `hwmon_device_unregister` returns. The value is never read.
    #[expect(dead_code)]
    inner: Pin<KBox<HwmonInner<T>>>,
}

impl<T: Driver> Registration<T> {
    /// Registers a new hwmon device.
    ///
    /// The device is registered as a child of `parent`. `name` must not contain characters
    /// rejected by `hwmon_is_bad_char` (hyphens, spaces, asterisks).
    ///
    /// `parent` is `&Device<Bound>`: rust-next's `Device<Ctx>` is generic over
    /// `DeviceContext`, and a registered parent device always has the `Bound` context.
    /// The RFC's unparameterized `&Device` does not compile against that split (E0308).
    pub fn new(parent: &Device<Bound>, name: &CStr, data: T) -> Result<Self> {
        let mut boxed = KBox::new(HwmonInner::new_placeholder(data), GFP_KERNEL)?;

        // Wire self-referential pointers before pinning. We obtain a mutable raw pointer
        // from the uniquely-owned `KBox` -- no intermediate `&mut` reference is created,
        // so no aliasing rules are violated.
        let inner_ptr: *mut HwmonInner<T> = &raw mut *boxed;
        // SAFETY: `boxed` is exclusively owned at this point. We write only to C-struct
        // fields meant for one-time initialization, never to `driver`.
        unsafe {
            (*inner_ptr).chip_channel = bindings::hwmon_channel_info {
                type_: bindings::hwmon_sensor_types_hwmon_chip,
                config: (*inner_ptr).chip_config.as_ptr(),
            };
            (*inner_ptr).temp_channel = bindings::hwmon_channel_info {
                type_: bindings::hwmon_sensor_types_hwmon_temp,
                config: (*inner_ptr).temp_config.as_ptr(),
            };
            // The channel info array is NULL-terminated, as required by the C core.
            (*inner_ptr).channel_info_array = [
                &raw const (*inner_ptr).chip_channel,
                &raw const (*inner_ptr).temp_channel,
                core::ptr::null(),
            ];
            (*inner_ptr).chip_info = bindings::hwmon_chip_info {
                ops: &raw const (*inner_ptr).ops,
                info: (*inner_ptr).channel_info_array.as_ptr(),
            };
        }

        // SAFETY: `HwmonInner<T>` is `!Unpin` (via `PhantomPinned`). All self-referential
        // pointers are now set to their final values. The struct will never be moved.
        let inner = unsafe { Pin::new_unchecked(boxed) };

        let drvdata: *mut core::ffi::c_void = inner_ptr.cast();

        // SAFETY: `chip_info` and all nested pointers target memory within the same
        // allocation, which remains valid until `hwmon_device_unregister` in `Drop`.
        // `parent.as_raw()` and `name.as_char_ptr()` are valid. The name is copied by
        // the kernel (via `dev_set_name` -> `kvasprintf_const`), so no lifetime issue.
        let hwmon_dev = from_err_ptr(unsafe {
            bindings::hwmon_device_register_with_info(
                parent.as_raw(),
                name.as_char_ptr(),
                drvdata,
                &raw const (*inner_ptr).chip_info,
                core::ptr::null_mut(),
            )
        })?;

        Ok(Self { hwmon_dev, inner })
    }
}

impl<T: Driver> Drop for Registration<T> {
    fn drop(&mut self) {
        // SAFETY: `hwmon_dev` was returned by a successful registration. This call waits for
        // all in-flight callbacks before returning.
        unsafe { bindings::hwmon_device_unregister(self.hwmon_dev) };
    }
}

// SAFETY: `Registration` contains two fields:
// - `hwmon_dev: *mut bindings::device`: this raw pointer is only ever read once, in
//   `Drop::drop`, to call `hwmon_device_unregister`. The pointed-to `struct device` is
//   owned by the hwmon core and outlives the `Registration` (unregister blocks until all
//   in-flight callbacks finish). Moving the `Registration` across threads merely moves the
//   pointer value; the device is never accessed through it except in `drop`, which has
//   exclusive access (`&mut self`). No data race is possible.
// - `inner: Pin<KBox<HwmonInner<T>>>`: `KBox<T>` is `Send` when `T: Send`, and `Pin<P>`
//   preserves `Send`. `T: Driver` requires `T: Send`, so the field is `Send`.
// Therefore `Registration<T>` is `Send`.
unsafe impl<T: Driver> Send for Registration<T> {}

// SAFETY: sharing a `&Registration<T>` cannot produce a data race:
// - `hwmon_dev` is never read through a shared reference (only `drop` reads it, via
//   `&mut self`).
// - `inner: Pin<KBox<HwmonInner<T>>>` is `Sync` when `HwmonInner<T>` is `Sync`.
//   `HwmonInner<T>` is `Sync` because `T: Driver` requires `T: Sync`, and the remaining
//   fields are C structures written once during registration and only read by the hwmon
//   core (which synchronizes access with the unregister barrier).
// Therefore `Registration<T>` is `Sync`.
unsafe impl<T: Driver> Sync for Registration<T> {}

