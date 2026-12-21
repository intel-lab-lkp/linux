// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026 Muchamad Coirul Anwar <muchamadcoirulanwar@gmail.com>
//! IIO subsystem abstractions.
//!
//! Provides [`Device`] for allocating and registering an IIO device, and
//! [`IioDriver`] for implementing `read_raw` callbacks. Implementing the
//! trait requires validating the raw channel specifications.
//!
//! C header: [`include/linux/iio/iio.h`](srctree/include/linux/iio/iio.h)

use crate::{
    bindings::{
        __iio_device_register,
        iio_chan_spec,
        iio_dev,
        iio_device_alloc,
        iio_device_free,
        iio_device_unregister,
        iio_info,
        iio_priv,
        INDIO_DIRECT_MODE, //
    },
    device::{
        self,
        Bound, //
    },
    error::to_result,
    prelude::*, //
};

use core::{
    marker::PhantomData,
    mem::forget,
    num::NonZeroI32,
    ptr::drop_in_place, //
};

/// IIO value type: single integer (`IIO_VAL_INT`).
const IIO_VAL_INT: c_int = crate::bindings::IIO_VAL_INT as c_int;

/// IIO value type: integer plus micro part (`IIO_VAL_INT_PLUS_MICRO`).
const IIO_VAL_INT_PLUS_MICRO: c_int = crate::bindings::IIO_VAL_INT_PLUS_MICRO as c_int;

/// IIO value type: integer plus nano part (`IIO_VAL_INT_PLUS_NANO`).
const IIO_VAL_INT_PLUS_NANO: c_int = crate::bindings::IIO_VAL_INT_PLUS_NANO as c_int;

/// IIO value type: fractional (`IIO_VAL_FRACTIONAL`).
const IIO_VAL_FRACTIONAL: c_int = crate::bindings::IIO_VAL_FRACTIONAL as c_int;

/// Generates a Rust enum wrapper for C `enum iio_chan_info_enum`.
///
/// This macro creates a type-safe enum with automatic `TryFrom<u32>`
/// conversion. Drivers match directly on `IioChanInfo` variants in
/// `read_raw`, and the compiler enforces match exhaustiveness.
/// Additional variants can be added as drivers require them.
macro_rules! build_iio_chan_info_enum {
    (
        $(
            $(#[$meta:meta])*
            $rust_name:ident = $c_const:ident
        ),* $(,)?
    ) => {
        /// Channel information selector for [`IioDriver::read_raw`].
        ///
        /// Wraps supported C `enum iio_chan_info_enum` values identifying
        /// the requested channel information.
        ///
        /// Conversion from an unsupported value returns `EINVAL`.
        #[repr(u32)]
        #[derive(Debug, Clone, Copy, PartialEq, Eq)]
        pub enum IioChanInfo {
            $(
                $(#[$meta])*
                $rust_name = crate::bindings::$c_const,
            )*
        }
        impl TryFrom<u32> for IioChanInfo {
            type Error = Error;

            #[inline]
            fn try_from(value: u32) -> Result<Self, Self::Error> {
                match value {
                    $( crate::bindings::$c_const => Ok(IioChanInfo::$rust_name), )*
                    _ => Err(EINVAL),
                }
            }
        }
    };
}

build_iio_chan_info_enum! {
    /// Raw unprocessed value from the channel (`IIO_CHAN_INFO_RAW`).
    ///
    /// For sensors, this is typically the ADC reading or register value
    /// before any scaling or offset correction.
    Raw = iio_chan_info_enum_IIO_CHAN_INFO_RAW,

    /// Scale factor for converting raw values to channel units
    /// (`IIO_CHAN_INFO_SCALE`).
    ///
    /// Apply any offset before scaling: `(raw + offset) * scale`.
    /// The unit is defined by the IIO ABI for the channel type.
    Scale = iio_chan_info_enum_IIO_CHAN_INFO_SCALE,
}

/// Represents the return value of a `read_raw` operation.
///
/// Each variant corresponds to an `IIO_VAL_*` constant and tells the
/// IIO core how to format `val` and `val2` for userspace.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IioVal {
    /// A single integer value.
    Int(i32),

    /// A fractional value represented as `val / val2`.
    /// The denominator is `NonZeroI32` to prevent division-by-zero in
    /// `iio_format_value()`.
    Fractional(i32, NonZeroI32),

    /// An integer part and a fractional part in millionths
    /// (`IIO_VAL_INT_PLUS_MICRO`).
    ///
    /// For negative values, put the sign on the integer part, or on the
    /// fractional part when the integer part is zero. For example,
    /// `IntPlusMicro(-1, 500_000)` represents -1.5, and
    /// `IntPlusMicro(0, -500_000)` represents -0.5.
    /// The fractional part should be in -999_999..=999_999.
    IntPlusMicro(i32, i32),

    /// An integer part and a fractional part in billionths
    /// (`IIO_VAL_INT_PLUS_NANO`).
    ///
    /// Uses the same sign convention as [`IioVal::IntPlusMicro`].
    /// The fractional part should be in -999_999_999..=999_999_999.
    IntPlusNano(i32, i32),
}

/// Trait implemented by IIO driver private data.
///
/// # Safety
///
/// The channel specifications returned by `channels()` must satisfy the
/// IIO core's requirements. Channel types, modifiers, strings, and
/// pointer/count pairs must be valid. Referenced storage must remain
/// valid for every access by the IIO core. In particular, `type_` and
/// (when `modified` is set) `channel2` must be valid enum discriminants,
/// as the IIO core indexes name tables with them without bounds checks.
///
/// Channels must not expose events, buffers, extended attributes,
/// available-value attributes, parent channel links (`parent`), or
/// `has_ext_scan_type` / `ext_scan_type`. All unsupported pointer and flag
/// fields must be null/zero. This abstraction currently supports only
/// channel information handled by its `read_raw` callback.
pub unsafe trait IioDriver: Send + Sync {
    /// Called by the IIO core to read channel information.
    ///
    /// `chan` identifies the channel, and `info` selects the requested
    /// information, such as its raw value or scale. Implementors must
    /// capture bus-specific resources during initialization rather than
    /// deriving them from a generic parent reference.
    fn read_raw(&self, chan: *const iio_chan_spec, info: IioChanInfo) -> Result<IioVal>;

    /// Returns the channel specifications for this driver.
    ///
    /// An empty slice is rejected by `Device::build_device()`.
    fn channels(&self) -> &'static [iio_chan_spec];
}

/// C-compatible trampoline for the `iio_info.read_raw` callback.
///
/// # Safety
///
/// Callers must ensure that:
/// - `indio_dev` points to a valid `iio_dev` allocated with space for `T`.
///   Its private data contains an initialized `T` that remains valid and
///   may be shared for the duration of this callback.
/// - `chan` points to a valid channel specification for `indio_dev`.
/// - `val` and `val2` are non-null, properly aligned pointers to writable
///   `c_int` storage valid for the duration of this callback.
/// - The parent of `indio_dev` remains bound for the entire callback.
///   Registration ownership and callback teardown must enforce this.
unsafe extern "C" fn read_raw_callback<T: IioDriver>(
    indio_dev: *mut iio_dev,
    chan: *const iio_chan_spec,
    val: *mut c_int,
    val2: *mut c_int,
    info: c_long,
) -> c_int {
    // SAFETY: `indio_dev` is valid and was allocated with `sizeof::<T>() > 0`
    // bytes of private data initialized in `Device::build_device()`.
    let priv_ptr = unsafe { iio_priv(indio_dev).cast::<T>() };

    // SAFETY: The callback contract guarantees that `priv_ptr` points to an
    // initialized `T` that remains valid for the duration of this callback.
    let driver = unsafe { &*priv_ptr };

    // `info` is `long` from C. Negative values and values > u32::MAX
    // are unsupported iio_chan_info variants; both map to EINVAL.
    let info_enum = match u32::try_from(info)
        .ok()
        .and_then(|value| IioChanInfo::try_from(value).ok())
    {
        Some(info) => info,
        None => return EINVAL.to_errno(),
    };

    match driver.read_raw(chan, info_enum) {
        Ok(IioVal::Int(v)) => {
            // SAFETY: `val` is valid per the function's Safety contract above.
            // `val2` is not written; `IIO_VAL_INT` signals to the IIO core
            // that only `val` carries meaningful data.
            unsafe {
                *val = v;
            }
            IIO_VAL_INT
        }
        Ok(IioVal::Fractional(v, v2)) => {
            // SAFETY: both `val` and `val2` are valid per the Safety contract.
            unsafe {
                *val = v;
                *val2 = v2.get();
            }
            IIO_VAL_FRACTIONAL
        }
        Ok(IioVal::IntPlusMicro(v, v2)) => {
            // SAFETY: both `val` and `val2` are valid per the Safety contract.
            unsafe {
                *val = v;
                *val2 = v2;
            }
            IIO_VAL_INT_PLUS_MICRO
        }
        Ok(IioVal::IntPlusNano(v, v2)) => {
            // SAFETY: both `val` and `val2` are valid per the Safety contract.
            unsafe {
                *val = v;
                *val2 = v2;
            }
            IIO_VAL_INT_PLUS_NANO
        }
        Err(e) => e.to_errno(),
    }
}

// Device<T, State>: IIO device wrapper with typestate.

/// Marker type for an unregistered IIO device.
pub struct Unregistered;

/// Marker type for a registered IIO device.
pub struct Registered;

/// An initialized IIO device awaiting registration.
///
/// The device borrows its parent for `'parent`. This keeps the parent valid
/// from allocation through registration and until this wrapper is destroyed.
pub struct UnregisteredDevice<'parent, T: IioDriver> {
    device: Device<'parent, T>,
}

/// An owned IIO device with in-place initialized driver data.
///
/// Dropping a registered device unregisters it before destroying the driver
/// data. Dropping either state then releases the allocation reference with
/// `iio_device_free`.
///
/// # Invariants
///
/// - `indio_dev` points to an `iio_dev` allocated by `iio_device_alloc`,
///   and this wrapper owns its allocation reference.
/// - Its private storage contains exactly one initialized `T` that remains
///   at a fixed address until destroyed.
/// - The parent used for allocation remains valid and bound for `'parent`.
/// - `registered` is true exactly when this wrapper owns a successful
///   registration that has not been undone.
/// - While registered, the private data, callback code, vtable, channel
///   specifications, names, and their referenced storage satisfy the
///   publication contract of `UnregisteredDevice::register`.
/// - Registered destruction revokes supported callback access before
///   destroying `T`.
pub struct Device<'parent, T: IioDriver, State = Unregistered> {
    indio_dev: *mut iio_dev,
    registered: bool,
    _parent: PhantomData<&'parent device::Device<Bound>>,
    _data: PhantomData<(T, State)>,
}

// SAFETY:
// - moving the wrapper does not move the separately allocated `iio_dev`
//   or its pinned private `T`;
// - `IioDriver` requires `T: Send`;
// - ownership of registration, private-data destruction, and allocation
//   release moves together with the wrapper;
// - the parent borrow remains valid for `'parent`.
unsafe impl<'parent, T: IioDriver, State> Send for Device<'parent, T, State> {}

// SAFETY:
// - `IioDriver` requires `T: Sync` for shared callback access;
// - the wrapper exposes no mutable projection of `T` or `iio_dev`;
// - shared operations are performed through the IIO core and the
//   synchronization required by the driver's `T` implementation;
// - the parent borrow remains valid for `'parent`.
unsafe impl<'parent, T: IioDriver, State> Sync for Device<'parent, T, State> {}

impl<'parent, T: IioDriver, State> Drop for Device<'parent, T, State> {
    fn drop(&mut self) {
        if self.registered {
            // SAFETY: `__iio_device_register` succeeded.
            //
            // iio_device_unregister() deletes the character device, disables
            // buffers, clears `info` while holding `info_exist_lock`, and removes
            // the remaining buffer sysfs state. Device removal also removes and
            // drains its sysfs files. In-kernel read helpers that use
            // `info_exist_lock` cannot race this `info` teardown.
            //
            // Any callback path not covered by those mechanisms requires a
            // separate teardown proof before this abstraction can expose it.
            unsafe { iio_device_unregister(self.indio_dev) };
        }

        // SAFETY:
        // - Private storage was fully initialized in `build_device()` via
        //   `pin_init::raw_try_init()`.
        // - No `read_raw_callback` can run concurrently: either the device was
        //   never registered (`!self.registered`), or `iio_device_unregister()`
        //   above drained sysfs and cleared `info` under `info_exist_lock`.
        // - `drop_in_place` runs `T`'s destructor with exclusive access.
        // - `iio_device_free` releases this wrapper's kref via `put_device()`;
        //   `iio_dev_release()` does not access private storage even if
        //   external krefs keep `iio_dev` allocated longer.
        unsafe {
            let priv_ptr = iio_priv(self.indio_dev).cast::<T>();
            drop_in_place(priv_ptr);
            iio_device_free(self.indio_dev);
        }
    }
}

impl<'parent, T: IioDriver> Device<'parent, T> {
    // All remaining fields are optional pointers or callback slots initialized
    // to NULL via `pin_init::zeroed()`, which the IIO core checks before use.
    const VTABLE: iio_info = iio_info {
        read_raw: Some(read_raw_callback::<T>),
        ..pin_init::zeroed()
    };

    /// Allocates an unregistered IIO device and initializes its driver data
    /// in place.
    ///
    /// `parent` becomes the IIO device's parent. `name` supplies its name.
    /// Only `INDIO_DIRECT_MODE` is supported.
    ///
    /// Returns `EINVAL` if `modes` is not `INDIO_DIRECT_MODE`, if the
    /// private-data size or channel count cannot be represented by the
    /// corresponding C type, if `T` is zero-sized, if the channel list is
    /// empty, or if the private storage is not suitably aligned.
    /// Allocation and initialization errors are propagated.
    ///
    /// Call [`UnregisteredDevice::register`] to register the device.
    pub fn build_device<E>(
        parent: &'parent device::Device<Bound>,
        name: &'static CStr,
        modes: u32,
        init: impl PinInit<T, E>,
    ) -> Result<UnregisteredDevice<'parent, T>>
    where
        Error: From<E>,
    {
        if modes != INDIO_DIRECT_MODE {
            return Err(EINVAL);
        }

        let modes = c_int::try_from(modes).map_err(|_| EINVAL)?;

        let priv_size = c_int::try_from(size_of::<T>()).map_err(|_| EINVAL)?;
        if priv_size == 0 {
            return Err(EINVAL);
        }

        // SAFETY: `parent.as_raw()` returns a valid `struct device` pointer.
        // `iio_device_alloc` allocates an `iio_dev` with `sizeof(T)` bytes of
        // private data. Returns NULL on failure.
        let indio_dev = unsafe { iio_device_alloc(parent.as_raw(), priv_size) };
        if indio_dev.is_null() {
            return Err(ENOMEM);
        }

        // SAFETY: `indio_dev` is non-null and was allocated by
        // `iio_device_alloc` with `priv_size > 0`, so `iio_priv()` returns a
        // non-null pointer to zeroed memory (`kzalloc`) sized for `T`.
        let priv_ptr = unsafe { iio_priv(indio_dev).cast::<T>() };
        if !priv_ptr.is_aligned() {
            // SAFETY: `indio_dev` was allocated by `iio_device_alloc` and `priv_`
            // has not been initialized, so no destructor needs to run.
            unsafe { iio_device_free(indio_dev) };
            return Err(EINVAL);
        }

        // SAFETY: `priv_ptr` is aligned and points to exclusively owned storage
        // large enough for `T`. The private data remains at a fixed address in
        // the separate IIO allocation until it is dropped. On initialization
        // failure, the error path only frees the allocation.
        let init_result = unsafe { pin_init::raw_try_init(priv_ptr, init) };
        if let Err(e) = init_result {
            // SAFETY: `pin_init` guarantees partial-init rollback internally.
            // `priv_` memory was not fully initialized, so we only free the
            // container without running `T`'s destructor.
            unsafe { iio_device_free(indio_dev) };
            return Err(Error::from(e));
        }

        // INVARIANT:
        // - `indio_dev` points to an allocation returned by `iio_device_alloc`;
        // - this wrapper owns one allocation reference;
        // - its private storage contains one fully initialized, pinned `T`;
        // - `_parent` records the bound parent borrow used for allocation;
        // - `_data` records ownership of `T` and the unregistered typestate;
        // - registration has not succeeded, so `registered` is false.
        let device = Self {
            indio_dev,
            registered: false,
            _parent: PhantomData,
            _data: PhantomData,
        };

        // SAFETY: `priv_ptr` points to the initialized `T` owned by `device`.
        // It remains valid for this shared borrow.
        let channels = unsafe { (*priv_ptr).channels() };
        if channels.is_empty() {
            return Err(EINVAL);
        }

        let num_channels = c_int::try_from(channels.len()).map_err(|_| EINVAL)?;

        // SAFETY: `priv_ptr` is now fully initialized. We set up the IIO
        // device fields:
        // - `name` and `channels` provide static storage references.
        // - The caller of `register()` must uphold the publication lifetime
        //   requirements for module-backed metadata and its referenced storage.
        // - The reference to `VTABLE` is promoted to static storage.
        // - `modes` was checked to be `INDIO_DIRECT_MODE`, so registration
        //   does not expose unsupported buffer or trigger paths.
        // - `T`'s `IioDriver` safety contract guarantees that the channel
        //   specifications and their referenced storage satisfy the IIO
        //   core's requirements.
        unsafe {
            (*indio_dev).name = name.as_char_ptr();
            (*indio_dev).info = &Self::VTABLE;
            (*indio_dev).channels = channels.as_ptr();
            (*indio_dev).num_channels = num_channels;
            (*indio_dev).modes = modes;
        }

        Ok(UnregisteredDevice { device })
    }
}

impl<'parent, T: IioDriver> UnregisteredDevice<'parent, T> {
    /// Registers the IIO device.
    ///
    /// The returned owner unregisters the device when dropped.
    ///
    /// Dropping the returned [`Device`] calls `iio_device_unregister()`, which
    /// drains sysfs callbacks (`device_del()` / `kernfs_drain()`) and clears
    /// `indio_dev->info` under `info_exist_lock` so synchronized in-kernel
    /// `read_raw` consumers cannot race private-data teardown. Note that some
    /// preexisting C `inkern.c` metadata helpers do not take `info_exist_lock`
    /// or a reference on `driver_module`; this abstraction relies on the same
    /// module-lifetime assumptions as C IIO drivers.
    ///
    /// # Safety
    ///
    /// The caller must guarantee all of the following:
    ///
    /// - The returned [`Device`] must not be passed to `core::mem::forget()` or
    ///   otherwise leaked; its destructor must run before `'parent` ends and
    ///   before any resource borrowed by `T` becomes invalid or unbound.
    ///   Note that some buses (such as I2C via `devres_release_group()` in
    ///   `i2c_device_remove()`) release bus-managed devres resources during
    ///   `remove()` before `post_unbind_rust` drops driver data; drivers whose
    ///   callbacks rely on such resources must ensure the [`Device`] is
    ///   dropped (or access revoked) before those resources are released.
    /// - `module` must be the module that defines `T`, its `IioDriver`
    ///   implementation, `name`, and the channel specifications returned by
    ///   `T::channels()`, and the module must not be unloaded while this
    ///   registration remains active (i.e. the returned [`Device`] must be
    ///   dropped during driver unbind / module exit).
    /// - No other code path may unregister or destroy the underlying `iio_dev`.
    #[inline]
    pub unsafe fn register(
        self,
        module: &'static ThisModule,
    ) -> Result<Device<'parent, T, Registered>> {
        let Self { device } = self;

        // SAFETY:
        // - `device.indio_dev` is fully initialized and owns its allocation reference;
        // - its parent remains valid through the borrow recorded by `device`;
        // - name, channels, modes, and the read callback have been installed;
        // - the caller upholds this method's publication and lifetime requirements.
        to_result(unsafe { __iio_device_register(device.indio_dev, module.as_ptr()) })?;

        // INVARIANT:
        // - `__iio_device_register` succeeded exactly once;
        // - ownership of the allocation and initialized `T` transfers from
        //   `device` to `registered`;
        // - the parent borrow and private-data ownership are preserved;
        // - this wrapper exclusively owns unregister, destruction of `T`, and
        //   release of the allocation reference;
        // - `registered` is true exactly while that successful registration is
        //   owned by this wrapper.
        let registered: Device<'parent, T, Registered> = Device {
            indio_dev: device.indio_dev,
            registered: true,
            _parent: PhantomData,
            _data: PhantomData,
        };
        forget(device);

        Ok(registered)
    }
}
