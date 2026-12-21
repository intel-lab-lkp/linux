// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 Muchamad Coirul Anwar <muchamadcoirulanwar@gmail.com>
//! ams AS5600 12-bit magnetic rotary position sensor driver.
//!
//! Exposes `in_angl_raw` and `in_angl_scale` through the IIO sysfs interface
//! in `INDIO_DIRECT_MODE`.
//!
//! Datasheet: AS5600, document DS000365.

use kernel::{
    bindings::{
        iio_chan_info_enum_IIO_CHAN_INFO_RAW,
        iio_chan_info_enum_IIO_CHAN_INFO_SCALE,
        iio_chan_spec,
        iio_chan_type_IIO_ANGL,
        INDIO_DIRECT_MODE, //
    },
    bits::{
        bit_u8,
        bit_usize,
        genmask_u16, //
    },
    device::{
        Bound,
        Core, //
    },
    i2c::{
        DeviceId,
        Driver,
        I2cClient,
        IdTable, //
    },
    i2c_device_table,
    iio::{
        Device,
        IioChanInfo,
        IioDriver,
        IioVal,
        Registered, //
    },
    io::Io,
    module_i2c_driver,
    of,
    of_device_table,
    prelude::*,
    sync::{
        new_mutex,
        Mutex, //
    }, //
};

const AS5600_REG_STATUS: u8 = 0x0B;
const AS5600_REG_RAW_ANGLE_H: u8 = 0x0C;

const AS5600_STATUS_MD: u8 = bit_u8(5);
const AS5600_RAW_ANGLE_BITS: u32 = 12;
const AS5600_RAW_ANGLE_MASK: u16 = genmask_u16(0..=(AS5600_RAW_ANGLE_BITS - 1));

// Scale factor: radians per LSB = 2 * pi / 4096 = pi / 2048.
// PI scaled by 10^9 (nano precision), shifted right
// by log2(2048).
const AS5600_PI_NANO: u32 = 3_141_592_654;
const AS5600_SCALE_SHIFT: u32 = AS5600_RAW_ANGLE_BITS - 1; // log2(2048)
const AS5600_SCALE_NANO: i32 =
    ((AS5600_PI_NANO + (1 << (AS5600_SCALE_SHIFT - 1))) >> AS5600_SCALE_SHIFT) as i32;

module_i2c_driver! {
    type: As5600,
    name: "as5600",
    authors: ["Muchamad Coirul Anwar"],
    description: "ams AS5600 12-bit magnetic rotary position sensor",
    license: "GPL",
}

i2c_device_table!(
    I2C_TABLE,
    <As5600 as Driver>::IdInfo,
    [(DeviceId::new(c"as5600"), ())]
);

of_device_table!(
    OF_TABLE,
    <As5600 as Driver>::IdInfo,
    [(of::DeviceId::new(c"ams,as5600"), ())]
);

struct As5600Channels([iio_chan_spec; 1]);

// SAFETY: `iio_chan_spec` is a plain C struct with no interior mutability.
// All pointer fields (`event_spec`, `ext_info`, `extend_name`, etc.) are
// NULL - set via `zeroed()` and never reassigned - so no shared mutable
// state exists behind them. The static is a compile-time constant with no
// `&mut` access path, making concurrent shared access safe.
unsafe impl Sync for As5600Channels {}

static AS5600_CHANNELS: As5600Channels = As5600Channels({
    let mut chan: iio_chan_spec = pin_init::zeroed();
    chan.type_ = iio_chan_type_IIO_ANGL;
    chan.info_mask_separate = bit_usize(iio_chan_info_enum_IIO_CHAN_INFO_RAW)
        | bit_usize(iio_chan_info_enum_IIO_CHAN_INFO_SCALE);
    [chan]
});

#[pin_data]
struct As5600Priv<'a> {
    client: &'a I2cClient<Bound>,
    #[pin]
    io_lock: Mutex<()>,
}

// SAFETY: AS5600_CHANNELS contains one valid, immutable IIO_ANGL channel
// exposing only RAW and SCALE. It has no event or extension callbacks,
// and all optional pointer fields are null.
unsafe impl IioDriver for As5600Priv<'_> {
    fn read_raw(&self, _chan: *const iio_chan_spec, info: IioChanInfo) -> Result<IioVal> {
        match info {
            IioChanInfo::Raw => {
                let _guard = self.io_lock.lock();
                let client = self.client;

                let io = client.smbus_io();
                // Read status register to verify magnet presence before
                // reading the angle.
                let status = io.try_read8(usize::from(AS5600_REG_STATUS))?;

                if (status & AS5600_STATUS_MD) == 0 {
                    return Err(ENODATA);
                }

                // Word read at register 0x0C returns big-endian data.
                // smbus_read_word_swapped() handles the byte swap.
                let raw = client.smbus_read_word_swapped(AS5600_REG_RAW_ANGLE_H)?;
                let angle = raw & AS5600_RAW_ANGLE_MASK;
                Ok(IioVal::Int(i32::from(angle)))
            }

            IioChanInfo::Scale => Ok(IioVal::IntPlusNano(0, AS5600_SCALE_NANO)),
        }
    }

    fn channels(&self) -> &'static [iio_chan_spec] {
        &AS5600_CHANNELS.0
    }
}

struct As5600;

#[pin_data]
struct As5600Data<'bound> {
    _iio_dev: Device<'bound, As5600Priv<'bound>, Registered>,
}

impl Driver for As5600 {
    type IdInfo = ();
    type Data<'bound> = As5600Data<'bound>;

    const I2C_ID_TABLE: Option<IdTable<Self::IdInfo>> = Some(&I2C_TABLE);
    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    // `try_pin_init!` returns a concrete anonymous type that may expose more
    // bounds than the trait signature declares (e.g. auto-traits like `Send`).
    // This refinement of the RPITIT return type is intentional.
    #[allow(refining_impl_trait)]
    fn probe<'bound>(
        dev: &'bound I2cClient<Core<'_>>,
        _id_info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
        try_pin_init!(As5600Data {
            _iio_dev: {
                // Deref coercion: I2cClient<Core<'_>> -> I2cClient<Bound>.
                let client: &'bound I2cClient<Bound> = dev;

                let priv_init = pin_init!(As5600Priv {
                    client,
                    io_lock <- new_mutex!(()),
                });

                let unregistered =
                    Device::build_device(dev.as_ref(), c"as5600", INDIO_DIRECT_MODE, priv_init)?;

                // SAFETY:
                // - The returned `Device` is stored directly inside `As5600Data<'bound>`,
                //   which `i2c::Adapter` owns via `set_drvdata()` and drops in
                //   `post_unbind_rust` (both on unbind and on post-probe failure in
                //   `really_probe()`); it is never leaked or exposed to safe callers.
                // - Dropping `As5600Data<'bound>` runs `iio_device_unregister()` before
                //   destroying `As5600Priv<'bound>` and before `'bound` ends (`dev->driver`
                //   and `i2c_client` remain valid until after `post_unbind_rust`;
                //   `As5600Priv` uses no bus-managed devres resources torn down by
                //   `i2c_device_remove()`).
                // - `LocalModule` is this module (`as5600`), which defines `As5600Priv`,
                //   `AS5600_CHANNELS`, and `c"as5600"`; `module_i2c_driver!` unregisters
                //   the I2C driver (unbinding all devices) before module unload.
                // - Nothing else holds a raw pointer to unregister or free this `iio_dev`.
                unsafe {
                    unregistered.register(kernel::module::this_module::<crate::LocalModule>())?
                }
            }
        })
    }
}
