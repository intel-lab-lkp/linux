// SPDX-License-Identifier: GPL-2.0

//! I2C Driver subsystem

// I2C Driver abstractions.
use crate::{
    acpi,
    device,
    device_id::{
        RawDeviceId,
        RawDeviceIdIndex, //
    },
    devres::Devres,
    driver,
    error::*,
    io::{
        FallibleIoCapable,
        IoBackend,
        IoBase,
        Region, //
    },
    of,
    prelude::*,
    ptr::KnownSize,
    sync::aref::{
        ARef,
        AlwaysRefCounted, //
    },
    types::Opaque, //
};

use core::{
    marker::PhantomData,
    mem::offset_of,
    ptr::{
        from_ref,
        NonNull, //
    }, //
};

/// An I2C device id table.
#[repr(transparent)]
#[derive(Clone, Copy)]
pub struct DeviceId(bindings::i2c_device_id);

impl DeviceId {
    const I2C_NAME_SIZE: usize = 20;

    /// Create a new device id from an I2C 'id' string.
    #[inline(always)]
    pub const fn new(id: &'static CStr) -> Self {
        let src = id.to_bytes_with_nul();
        build_assert!(src.len() <= Self::I2C_NAME_SIZE, "ID exceeds 20 bytes");
        let mut i2c: bindings::i2c_device_id = pin_init::zeroed();
        let mut i = 0;
        while i < src.len() {
            i2c.name[i] = src[i];
            i += 1;
        }

        Self(i2c)
    }
}

// SAFETY: `DeviceId` is a `#[repr(transparent)]` wrapper of `i2c_device_id` and does not add
// additional invariants, so it's safe to transmute to `RawType`.
unsafe impl RawDeviceId for DeviceId {
    type RawType = bindings::i2c_device_id;
}

// SAFETY: `DRIVER_DATA_OFFSET` is the offset to the `driver_data` field.
unsafe impl RawDeviceIdIndex for DeviceId {
    const DRIVER_DATA_OFFSET: usize = core::mem::offset_of!(bindings::i2c_device_id, driver_data);
}

/// IdTable type for I2C
pub type IdTable<T> = &'static dyn kernel::device_id::IdTable<DeviceId, T>;

/// Create a I2C `IdTable` with its alias for modpost.
#[macro_export]
macro_rules! i2c_device_table {
    ($($tt:tt)*) => {
        $crate::module_device_table!("i2c", $crate::i2c::DeviceId, $($tt)*);
    };
}

/// An adapter for the registration of I2C drivers.
pub struct Adapter<T: Driver>(T);

// SAFETY:
// - `bindings::i2c_driver` is a C type declared as `repr(C)`.
// - `T::Data` is the type of the driver's device private data.
// - `struct i2c_driver` embeds a `struct device_driver`.
// - `DEVICE_DRIVER_OFFSET` is the correct byte offset to the embedded `struct device_driver`.
unsafe impl<T: Driver> driver::DriverLayout for Adapter<T> {
    type DriverType = bindings::i2c_driver;
    type DriverData<'bound> = T::Data<'bound>;
    const DEVICE_DRIVER_OFFSET: usize = core::mem::offset_of!(Self::DriverType, driver);
}

// SAFETY: A call to `unregister` for a given instance of `DriverType` is guaranteed to be valid if
// a preceding call to `register` has been successful.
unsafe impl<T: Driver> driver::RegistrationOps for Adapter<T> {
    unsafe fn register(
        idrv: &Opaque<Self::DriverType>,
        name: &'static CStr,
        module: &'static ThisModule,
    ) -> Result {
        build_assert!(
            T::ACPI_ID_TABLE.is_some() || T::OF_ID_TABLE.is_some() || T::I2C_ID_TABLE.is_some(),
            "At least one of ACPI/OF/Legacy tables must be present when registering an i2c driver"
        );

        let i2c_table = match T::I2C_ID_TABLE {
            Some(table) => table.as_ptr(),
            None => core::ptr::null(),
        };

        let of_table = match T::OF_ID_TABLE {
            Some(table) => table.as_ptr(),
            None => core::ptr::null(),
        };

        let acpi_table = match T::ACPI_ID_TABLE {
            Some(table) => table.as_ptr(),
            None => core::ptr::null(),
        };

        // SAFETY: It's safe to set the fields of `struct i2c_client` on initialization.
        unsafe {
            (*idrv.get()).driver.name = name.as_char_ptr();
            (*idrv.get()).probe = Some(Self::probe_callback);
            (*idrv.get()).remove = Some(Self::remove_callback);
            (*idrv.get()).shutdown = Some(Self::shutdown_callback);
            (*idrv.get()).id_table = i2c_table;
            (*idrv.get()).driver.of_match_table = of_table;
            (*idrv.get()).driver.acpi_match_table = acpi_table;
        }

        // SAFETY: `idrv` is guaranteed to be a valid `DriverType`.
        to_result(unsafe { bindings::i2c_register_driver(module.as_ptr(), idrv.get()) })
    }

    unsafe fn unregister(idrv: &Opaque<Self::DriverType>) {
        // SAFETY: `idrv` is guaranteed to be a valid `DriverType`.
        unsafe { bindings::i2c_del_driver(idrv.get()) }
    }
}

impl<T: Driver> Adapter<T> {
    extern "C" fn probe_callback(idev: *mut bindings::i2c_client) -> kernel::ffi::c_int {
        // SAFETY: The I2C bus only ever calls the probe callback with a valid pointer to a
        // `struct i2c_client`.
        //
        // INVARIANT: `idev` is valid for the duration of `probe_callback()`.
        let idev = unsafe { &*idev.cast::<I2cClient<device::CoreInternal<'_>>>() };

        let info = Self::i2c_id_info(idev).or_else(|| {
            // SAFETY: `idev` matched data is of type `Self::IdInfo`.
            unsafe { <Self as driver::Adapter>::id_info(idev.as_ref()) }
        });

        from_result(|| {
            let data = T::probe(idev, info);

            idev.as_ref().set_drvdata(data)?;
            Ok(0)
        })
    }

    extern "C" fn remove_callback(idev: *mut bindings::i2c_client) {
        // SAFETY: `idev` is a valid pointer to a `struct i2c_client`.
        let idev = unsafe { &*idev.cast::<I2cClient<device::CoreInternal<'_>>>() };

        // SAFETY: `remove_callback` is only ever called after a successful call to
        // `probe_callback`, hence it's guaranteed that `I2cClient::set_drvdata()` has been called
        // and stored a `Pin<KBox<T::Data<'_>>>`.
        let data = unsafe { idev.as_ref().drvdata_borrow::<T::Data<'_>>() };

        T::unbind(idev, data);
    }

    extern "C" fn shutdown_callback(idev: *mut bindings::i2c_client) {
        // SAFETY: `shutdown_callback` is only ever called for a valid `idev`
        let idev = unsafe { &*idev.cast::<I2cClient<device::CoreInternal<'_>>>() };

        // SAFETY: `shutdown_callback` is only ever called after a successful call to
        // `probe_callback`, hence it's guaranteed that `Device::set_drvdata()` has been called
        // and stored a `Pin<KBox<T::Data<'_>>>`.
        let data = unsafe { idev.as_ref().drvdata_borrow::<T::Data<'_>>() };

        T::shutdown(idev, data);
    }

    /// The [`i2c::IdTable`] of the corresponding driver.
    fn i2c_id_table() -> Option<IdTable<<Self as driver::Adapter>::IdInfo>> {
        T::I2C_ID_TABLE
    }

    /// Returns the driver's private data from the matching entry in the [`i2c::IdTable`], if any.
    ///
    /// If this returns `None`, it means there is no match with an entry in the [`i2c::IdTable`].
    fn i2c_id_info(dev: &I2cClient) -> Option<&'static <Self as driver::Adapter>::IdInfo> {
        let table = Self::i2c_id_table()?;

        // SAFETY:
        // - `table` has static lifetime, hence it's valid for reads
        // - `dev` is guaranteed to be valid while it's alive, and so is `dev.as_raw()`.
        let raw_id = unsafe { bindings::i2c_match_id(table.as_ptr(), dev.as_raw()) };

        if raw_id.is_null() {
            return None;
        }

        // SAFETY: `DeviceId` is a `#[repr(transparent)` wrapper of `struct i2c_device_id` and
        // does not add additional invariants, so it's safe to transmute.
        let id = unsafe { &*raw_id.cast::<DeviceId>() };

        // SAFETY: `id` comes from `table` which is of type `IdArray<_, Self::IdInfo>`.
        Some(unsafe { id.info_unchecked::<T::IdInfo>() })
    }
}

impl<T: Driver> driver::Adapter for Adapter<T> {
    type IdInfo = T::IdInfo;

    fn of_id_table() -> Option<of::IdTable<Self::IdInfo>> {
        T::OF_ID_TABLE
    }

    fn acpi_id_table() -> Option<acpi::IdTable<Self::IdInfo>> {
        T::ACPI_ID_TABLE
    }
}

/// Declares a kernel module that exposes a single i2c driver.
///
/// # Examples
///
/// ```ignore
/// kernel::module_i2c_driver! {
///     type: MyDriver,
///     name: "Module name",
///     authors: ["Author name"],
///     description: "Description",
///     license: "GPL v2",
/// }
/// ```
#[macro_export]
macro_rules! module_i2c_driver {
    ($($f:tt)*) => {
        $crate::module_driver!(<T>, $crate::i2c::Adapter<T>, { $($f)* });
    };
}

/// The i2c driver trait.
///
/// Drivers must implement this trait in order to get a i2c driver registered.
///
/// # Example
///
///```
/// # use kernel::{acpi, bindings, device::Core, i2c, of};
///
/// struct MyDriver;
///
/// kernel::acpi_device_table!(
///     ACPI_TABLE,
///     <MyDriver as i2c::Driver>::IdInfo,
///     [
///         (acpi::DeviceId::new(c"LNUXBEEF"), ())
///     ]
/// );
///
/// kernel::i2c_device_table!(
///     I2C_TABLE,
///     <MyDriver as i2c::Driver>::IdInfo,
///     [
///          (i2c::DeviceId::new(c"rust_driver_i2c"), ())
///     ]
/// );
///
/// kernel::of_device_table!(
///     OF_TABLE,
///     <MyDriver as i2c::Driver>::IdInfo,
///     [
///         (of::DeviceId::new(c"test,device"), ())
///     ]
/// );
///
/// impl i2c::Driver for MyDriver {
///     type IdInfo = ();
///     type Data<'bound> = Self;
///     const I2C_ID_TABLE: Option<i2c::IdTable<Self::IdInfo>> = Some(&I2C_TABLE);
///     const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);
///     const ACPI_ID_TABLE: Option<acpi::IdTable<Self::IdInfo>> = Some(&ACPI_TABLE);
///
///     fn probe<'bound>(
///         _idev: &'bound i2c::I2cClient<Core<'_>>,
///         _id_info: Option<&'bound Self::IdInfo>,
///     ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
///         Err(ENODEV)
///     }
///
///     fn shutdown<'bound>(
///         _idev: &'bound i2c::I2cClient<Core<'_>>,
///         this: Pin<&Self::Data<'bound>>,
///     ) {
///     }
/// }
///```
pub trait Driver {
    /// The type holding information about each device id supported by the driver.
    // TODO: Use `associated_type_defaults` once stabilized:
    //
    // ```
    // type IdInfo: 'static = ();
    // ```
    type IdInfo: 'static;

    /// The type of the driver's bus device private data.
    type Data<'bound>: Send + 'bound;

    /// The table of device ids supported by the driver.
    const I2C_ID_TABLE: Option<IdTable<Self::IdInfo>> = None;

    /// The table of OF device ids supported by the driver.
    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = None;

    /// The table of ACPI device ids supported by the driver.
    const ACPI_ID_TABLE: Option<acpi::IdTable<Self::IdInfo>> = None;

    /// I2C driver probe.
    ///
    /// Called when a new i2c client is added or discovered.
    /// Implementers should attempt to initialize the client here.
    fn probe<'bound>(
        dev: &'bound I2cClient<device::Core<'_>>,
        id_info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound;

    /// I2C driver shutdown.
    ///
    /// Called by the kernel during system reboot or power-off to allow the [`Driver`] to bring the
    /// [`I2cClient`] into a safe state. Implementing this callback is optional.
    ///
    /// Typical actions include stopping transfers, disabling interrupts, or resetting the hardware
    /// to prevent undesired behavior during shutdown.
    ///
    /// This callback is distinct from final resource cleanup, as the driver instance remains valid
    /// after it returns. Any deallocation or teardown of driver-owned resources should instead be
    /// handled in `Drop`.
    fn shutdown<'bound>(dev: &'bound I2cClient<device::Core<'_>>, this: Pin<&Self::Data<'bound>>) {
        let _ = (dev, this);
    }

    /// I2C driver unbind.
    ///
    /// Called when the [`I2cClient`] is unbound from its bound [`Driver`]. Implementing this
    /// callback is optional.
    ///
    /// This callback serves as a place for drivers to perform teardown operations that require a
    /// `&Device<Core>` or `&Device<Bound>` reference. For instance, drivers may try to perform I/O
    /// operations to gracefully tear down the device.
    ///
    /// Otherwise, release operations for driver resources should be performed in `Drop`.
    fn unbind<'bound>(dev: &'bound I2cClient<device::Core<'_>>, this: Pin<&Self::Data<'bound>>) {
        let _ = (dev, this);
    }
}

/// The i2c adapter representation.
///
/// This structure represents the Rust abstraction for a C `struct i2c_adapter`. The
/// implementation abstracts the usage of an existing C `struct i2c_adapter` that
/// gets passed from the C side
///
/// # Invariants
///
/// A [`I2cAdapter`] instance represents a valid `struct i2c_adapter` created by the C portion of
/// the kernel.
#[repr(transparent)]
pub struct I2cAdapter<Ctx: device::DeviceContext = device::Normal>(
    Opaque<bindings::i2c_adapter>,
    PhantomData<Ctx>,
);

impl<Ctx: device::DeviceContext> I2cAdapter<Ctx> {
    fn as_raw(&self) -> *mut bindings::i2c_adapter {
        self.0.get()
    }
}

impl I2cAdapter {
    /// Returns the I2C Adapter index.
    #[inline]
    pub fn index(&self) -> i32 {
        // SAFETY: `self.as_raw` is a valid pointer to a `struct i2c_adapter`.
        unsafe { (*self.as_raw()).nr }
    }

    /// Gets pointer to an `i2c_adapter` by index.
    #[inline]
    pub fn get(index: i32) -> Result<ARef<Self>> {
        // SAFETY: `index` must refer to a valid I2C adapter; the kernel
        // guarantees that `i2c_get_adapter(index)` returns either a valid
        // pointer or NULL. `NonNull::new` guarantees the correct check.
        let adapter = NonNull::new(unsafe { bindings::i2c_get_adapter(index) }).ok_or(ENODEV)?;

        // SAFETY: `adapter` is non-null and points to a live `i2c_adapter`.
        // `I2cAdapter` is #[repr(transparent)], so this cast is valid.
        // `i2c_get_adapter` returned the adapter with an incremented refcount, which we pass to
        // the `ARef`.
        Ok(unsafe { ARef::from_raw(adapter.cast::<I2cAdapter<device::Normal>>()) })
    }
}

// SAFETY: `I2cAdapter` is a transparent wrapper of a type that doesn't depend on
// `I2cAdapter`'s generic argument.
kernel::impl_device_context_deref!(unsafe { I2cAdapter });
kernel::impl_device_context_into_aref!(I2cAdapter);

// SAFETY: Instances of `I2cAdapter` are always reference-counted.
unsafe impl AlwaysRefCounted for I2cAdapter {
    #[inline]
    fn inc_ref(&self) {
        // SAFETY: The existence of a shared reference guarantees that the refcount is non-zero.
        unsafe { bindings::i2c_get_adapter(self.index()) };
    }

    #[inline]
    unsafe fn dec_ref(obj: NonNull<Self>) {
        // SAFETY: The safety requirements guarantee that the refcount is non-zero.
        unsafe { bindings::i2c_put_adapter(obj.as_ref().as_raw()) }
    }
}

/// The i2c board info representation
///
/// This structure represents the Rust abstraction for a C `struct i2c_board_info` structure,
/// which is used for manual I2C client creation.
#[repr(transparent)]
pub struct I2cBoardInfo(bindings::i2c_board_info);

impl I2cBoardInfo {
    const I2C_TYPE_SIZE: usize = 20;
    /// Create a new [`I2cBoardInfo`] for a kernel driver.
    #[inline(always)]
    pub const fn new(type_: &'static CStr, addr: u16) -> Self {
        let src = type_.to_bytes_with_nul();
        build_assert!(src.len() <= Self::I2C_TYPE_SIZE, "Type exceeds 20 bytes");
        let mut i2c_board_info: bindings::i2c_board_info = pin_init::zeroed();
        let mut i: usize = 0;
        while i < src.len() {
            i2c_board_info.type_[i] = src[i];
            i += 1;
        }

        i2c_board_info.addr = addr;
        Self(i2c_board_info)
    }

    fn as_raw(&self) -> *const bindings::i2c_board_info {
        from_ref(&self.0)
    }
}

/// The i2c client representation.
///
/// This structure represents the Rust abstraction for a C `struct i2c_client`. The
/// implementation abstracts the usage of an existing C `struct i2c_client` that
/// gets passed from the C side
///
/// # Invariants
///
/// A [`I2cClient`] instance represents a valid `struct i2c_client` created by the C portion of
/// the kernel.
#[repr(transparent)]
pub struct I2cClient<Ctx: device::DeviceContext = device::Normal>(
    Opaque<bindings::i2c_client>,
    PhantomData<Ctx>,
);

impl<Ctx: device::DeviceContext> I2cClient<Ctx> {
    fn as_raw(&self) -> *mut bindings::i2c_client {
        self.0.get()
    }
}

// SAFETY: `I2cClient` is a transparent wrapper of `struct i2c_client`.
// The offset is guaranteed to point to a valid device field inside `I2cClient`.
unsafe impl<Ctx: device::DeviceContext> device::AsBusDevice<Ctx> for I2cClient<Ctx> {
    const OFFSET: usize = offset_of!(bindings::i2c_client, dev);
}

// SAFETY: `I2cClient` is a transparent wrapper of a type that doesn't depend on
// `I2cClient`'s generic argument.
kernel::impl_device_context_deref!(unsafe { I2cClient });
kernel::impl_device_context_into_aref!(I2cClient);

// SAFETY: Instances of `I2cClient` are always reference-counted.
unsafe impl AlwaysRefCounted for I2cClient {
    fn inc_ref(&self) {
        // SAFETY: The existence of a shared reference guarantees that the refcount is non-zero.
        unsafe { bindings::get_device(self.as_ref().as_raw()) };
    }

    unsafe fn dec_ref(obj: NonNull<Self>) {
        // SAFETY: The safety requirements guarantee that the refcount is non-zero.
        unsafe { bindings::put_device(&raw mut (*obj.as_ref().as_raw()).dev) }
    }
}

impl<Ctx: device::DeviceContext> AsRef<device::Device<Ctx>> for I2cClient<Ctx> {
    fn as_ref(&self) -> &device::Device<Ctx> {
        let raw = self.as_raw();
        // SAFETY: By the type invariant of `Self`, `self.as_raw()` is a pointer to a valid
        // `struct i2c_client`.
        let dev = unsafe { &raw mut (*raw).dev };

        // SAFETY: `dev` points to a valid `struct device`.
        unsafe { device::Device::from_raw(dev) }
    }
}

// SAFETY: A `I2cClient` is always reference-counted and can be released from any thread.
unsafe impl Send for I2cClient {}

// SAFETY: `I2cClient` can be shared among threads because all methods of `I2cClient`
// (i.e. `I2cClient<Normal>`) are thread safe.
unsafe impl Sync for I2cClient {}

// SAFETY: `I2cClient<Bound>` exposes only thread-safe `&self` operations:
// SMBus transfers serialize via the I2C core bus lock and read only immutable
// client fields (`adapter`, `addr`, `flags`), and dereferencing to
// `I2cClient<Normal>` or `AsRef<Device<Bound>>` inherits their `Sync` impls.
unsafe impl Sync for I2cClient<device::Bound> {}

/// The registration of an i2c client device.
///
/// This type represents the registration of a [`struct i2c_client`]. When an instance of this
/// type is dropped, its respective i2c client device will be unregistered from the system.
///
/// # Invariants
///
/// `self.0` always holds a valid pointer to an initialized and registered
/// [`struct i2c_client`].
#[repr(transparent)]
pub struct Registration(NonNull<bindings::i2c_client>);

impl Registration {
    /// The C `i2c_new_client_device` function wrapper for manual I2C client creation.
    pub fn new<'a>(
        i2c_adapter: &I2cAdapter,
        i2c_board_info: &I2cBoardInfo,
        parent_dev: &'a device::Device<device::Bound>,
    ) -> impl PinInit<Devres<Self>, Error> + 'a {
        Devres::new(parent_dev, Self::try_new(i2c_adapter, i2c_board_info))
    }

    fn try_new(i2c_adapter: &I2cAdapter, i2c_board_info: &I2cBoardInfo) -> Result<Self> {
        // SAFETY: the kernel guarantees that `i2c_new_client_device()` returns either a valid
        // pointer or NULL. `from_err_ptr` separates errors. Following `NonNull::new`
        // checks for NULL.
        let raw_dev = from_err_ptr(unsafe {
            bindings::i2c_new_client_device(i2c_adapter.as_raw(), i2c_board_info.as_raw())
        })?;

        let dev_ptr = NonNull::new(raw_dev).ok_or(ENODEV)?;

        Ok(Self(dev_ptr))
    }
}

impl Drop for Registration {
    fn drop(&mut self) {
        // SAFETY: `Drop` is only called for a valid `Registration`, which by invariant
        // always contains a non-null pointer to an `i2c_client`.
        unsafe { bindings::i2c_unregister_device(self.0.as_ptr()) }
    }
}

// SAFETY: A `Registration` of a `struct i2c_client` can be released from any thread.
unsafe impl Send for Registration {}

// SAFETY: `Registration` offers no interior mutability (no mutation through &self
// and no mutable access is exposed)
unsafe impl Sync for Registration {}

/// I/O backend for SMBus register access via I2C.
///
/// This backend implements only [`FallibleIoCapable`] and not
/// [`crate::io::IoCapable`], because I2C/SMBus transactions can fail
/// regardless of address validity. The infallible [`crate::io::Io::read`],
/// [`crate::io::Io::write`], and [`crate::io::Io::update`] methods are
/// therefore unavailable for this backend.
pub struct I2cBackend;

/// An SMBus view associated with a bound I2C client.
///
/// The pointer encodes a command offset and is never dereferenced as
/// memory. Its type and, for dynamically sized targets, metadata describe
/// the extent of the view.
///
/// # Invariants
///
/// The view is derived from the client's SMBus command region.
/// Projections preserve the bounds of the source view.
/// `client` remains valid and bound for the lifetime of the view.
pub struct I2cView<'a, T: ?Sized> {
    client: &'a I2cClient<device::Bound>,
    ptr: *mut T,
}

impl<T: ?Sized> Copy for I2cView<'_, T> {}

impl<T: ?Sized> Clone for I2cView<'_, T> {
    #[inline]
    fn clone(&self) -> Self {
        *self
    }
}

impl IoBackend for I2cBackend {
    type View<'a, T: ?Sized + KnownSize> = I2cView<'a, T>;

    #[inline]
    fn as_ptr<'a, T: ?Sized + KnownSize>(view: Self::View<'a, T>) -> *mut T {
        view.ptr
    }

    #[inline]
    unsafe fn project_view<'a, T: ?Sized + KnownSize, U: ?Sized + KnownSize>(
        view: Self::View<'a, T>,
        ptr: *mut U,
    ) -> Self::View<'a, U> {
        // INVARIANT: Per safety requirement.
        I2cView {
            client: view.client,
            ptr,
        }
    }
}

impl FallibleIoCapable<u8> for I2cBackend {
    #[inline]
    fn io_try_read<'a>(view: I2cView<'a, u8>) -> Result<u8> {
        // By `I2cView`'s invariant, `addr() + 1 <= 256`, so `addr()` is at most
        // 255 and the `as u8` cast is lossless.
        let reg = Self::as_ptr(view).addr() as u8;
        view.client.smbus_read_byte(reg)
    }

    #[inline]
    fn io_try_write<'a>(view: I2cView<'a, u8>, value: u8) -> Result {
        // By `I2cView`'s invariant, `addr() + 1 <= 256`, so `addr()` is at most
        // 255 and the `as u8` cast is lossless.
        let reg = Self::as_ptr(view).addr() as u8;
        view.client.smbus_write_byte(reg, value)
    }
}

/// The `Region<256>` view is byte-addressed. Consequently, its generic
/// 16-bit operations reject odd command bytes and command byte `0xFF`.
/// Devices whose command bytes each select an independent 16-bit register
/// should use [`I2cClient::smbus_read_word`] or
/// [`I2cClient::smbus_read_word_swapped`] directly.
impl FallibleIoCapable<u16> for I2cBackend {
    #[inline]
    fn io_try_read<'a>(view: I2cView<'a, u16>) -> Result<u16> {
        // By `I2cView`'s invariant, `addr() + 2 <= 256`, so `addr()` is at most
        // 254 and the `as u8` cast is lossless.
        let reg = Self::as_ptr(view).addr() as u8;
        view.client.smbus_read_word(reg)
    }

    #[inline]
    fn io_try_write<'a>(view: I2cView<'a, u16>, value: u16) -> Result {
        // By `I2cView`'s invariant, `addr() + 2 <= 256`, so `addr()` is at most
        // 254 and the `as u8` cast is lossless.
        let reg = Self::as_ptr(view).addr() as u8;
        view.client.smbus_write_word(reg, value)
    }
}

impl<'a, T: ?Sized + KnownSize> IoBase<'a> for I2cView<'a, T> {
    type Backend = I2cBackend;
    type Target = T;

    #[inline]
    fn as_view(self) -> I2cView<'a, T> {
        self
    }
}

// SAFETY: The bound client borrow remains valid when the view is moved
// between threads. The view exposes only SMBus transactions, which use
// the I2C core's bus locking, and pointer projections that never
// dereference the encoded address as memory. `T: Sync` preserves the
// shared-view restriction.
unsafe impl<T: ?Sized + Sync> Send for I2cView<'_, T> {}

// SAFETY: Sharing a view permits concurrent SMBus transactions, which
// use the I2C core's bus locking. The bound client remains valid for
// the view's lifetime, and the encoded pointer is never dereferenced
// as memory. `T: Sync` preserves the shared-view restriction.
unsafe impl<T: ?Sized + Sync> Sync for I2cView<'_, T> {}

impl I2cClient<device::Bound> {
    /// Returns an I/O handle for SMBus register access on this I2C client.
    ///
    /// The returned handle provides fallible read and write methods for the
    /// SMBus command byte range (`0x00..=0xFF`). A command byte is a data byte which
    /// often selects a register on the device. The 7-bit device address is handled
    /// separately by the I2C core.
    ///
    /// [`crate::io::Io::try_read16`] and
    /// [`crate::io::Io::try_write16`] on the returned handle reject
    /// odd offsets because the [`Region`]-based bounds check requires
    /// `offset % 2 == 0`. This model does not cover every SMBus register layout,
    /// including layouts where auto-increment or auto-decrement results in command
    /// bytes that appear unaligned. Use [`Self::smbus_read_word`] or
    /// [`Self::smbus_read_word_swapped`] for word access at an odd command byte.
    #[inline]
    pub fn smbus_io(&self) -> I2cView<'_, Region<256>> {
        // INVARIANT: The view borrows this bound client and covers the 256-byte
        // SMBus command region.
        //
        // The provenance-free pointer encodes a command offset rather than a
        // memory address. Its initial address is zero, and the region metadata
        // supplies the length used for bounds checks. Projections select command
        // offsets; SMBus accessors extract those offsets without dereferencing
        // the pointer.
        I2cView {
            client: self,
            ptr: Region::<256>::ptr_from_raw_parts_mut(core::ptr::without_provenance_mut(0), 256),
        }
    }

    #[inline]
    fn smbus_read_byte(&self, reg: u8) -> Result<u8> {
        // SAFETY: `self.as_raw()` returns a valid `*mut struct i2c_client`
        // pointer as guaranteed by the type invariant of `I2cClient`.
        // `i2c_smbus_read_byte_data` accepts any u8 command byte.
        let ret = unsafe { bindings::i2c_smbus_read_byte_data(self.as_raw(), reg) };
        to_result(ret)?;
        Ok(ret as u8)
    }

    #[inline]
    fn smbus_write_byte(&self, reg: u8, value: u8) -> Result {
        // SAFETY: `self.as_raw()` returns a valid `*mut struct i2c_client`
        // pointer as guaranteed by the type invariant of `I2cClient`.
        // `i2c_smbus_write_byte_data` accepts any u8 command byte and value.
        let ret = unsafe { bindings::i2c_smbus_write_byte_data(self.as_raw(), reg, value) };
        to_result(ret)
    }

    /// Reads the 16-bit SMBus word value returned for a command.
    ///
    /// Wraps `i2c_smbus_read_word_data`. The `reg` parameter is the SMBus
    /// command byte (`0x00..=0xFF`), a data byte which often selects a register on
    /// the device. SMBus transmits the low byte first.
    ///
    /// Use [`Self::smbus_read_word_swapped`] for devices that transmit the
    /// high byte of a multi-byte value first.
    ///
    /// Returns `Err` if the bus transaction fails, for example because of a
    /// NACK, arbitration loss, or timeout.
    #[inline]
    pub fn smbus_read_word(&self, reg: u8) -> Result<u16> {
        // SAFETY: `self.as_raw()` returns a valid `*mut struct i2c_client`
        // pointer as guaranteed by the type invariant of `I2cClient`.
        // `i2c_smbus_read_word_data` is safe to call with any valid client
        // pointer and any u8 command byte.
        let ret = unsafe { bindings::i2c_smbus_read_word_data(self.as_raw(), reg) };
        to_result(ret)?;
        Ok(ret as u16)
    }

    #[inline]
    fn smbus_write_word(&self, reg: u8, value: u16) -> Result {
        // SAFETY: `self.as_raw()` returns a valid `*mut struct i2c_client`
        // pointer as guaranteed by the type invariant of `I2cClient`.
        // `i2c_smbus_write_word_data` accepts any u8 command byte and u16 value.
        let ret = unsafe { bindings::i2c_smbus_write_word_data(self.as_raw(), reg, value) };
        to_result(ret)
    }

    /// Reads a 16-bit word from an SMBus command and swaps its two bytes.
    ///
    /// Wraps `i2c_smbus_read_word_data` and applies [`u16::swap_bytes`] to the
    /// result. The `reg` parameter is the SMBus command byte (`0x00..=0xFF`), a data
    /// byte which often selects a register on the device.
    ///
    /// SMBus transmits the low byte first. This method swaps the returned bytes
    /// for devices that transmit the high byte of a multi-byte value first.
    ///
    /// Returns `Err` if the bus transaction fails, for example because of a
    /// NACK, arbitration loss, or timeout.
    ///
    /// # Examples
    ///
    /// ```no_run
    /// use kernel::{device::Bound, i2c::I2cClient, prelude::*};
    ///
    /// # fn test(client: &I2cClient<Bound>) -> Result<u16> {
    /// // Read a word from a device that transmits its high byte first.
    /// client.smbus_read_word_swapped(0x0c)
    /// # }
    /// ```
    #[inline]
    pub fn smbus_read_word_swapped(&self, reg: u8) -> Result<u16> {
        self.smbus_read_word(reg).map(u16::swap_bytes)
    }
}
