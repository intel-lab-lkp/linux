// SPDX-License-Identifier: GPL-2.0-or-later

//! Gravis Stinger gamepad driver written in safe Rust.
//!
//! Rust port of legacy C driver `drivers/input/joystick/stinger.c`.
//!
//! Authors:
//! - Original C driver: Vojtech Pavlik <vojtech@ucw.cz>, Mark Fletcher
//! - Rust port: Rust for Linux Contributors

use kernel::{
    bindings, //
    device,   //
    input::{
        bus,              //
        event_type,       //
        AllocatedDevice,  //
        RegisteredDevice, //
    }, //
    prelude::*, //
    serio::{
        self,      //
        IrqReturn, //
    }, //
    types::ForeignOwnable, //
};

const DRIVER_NAME: &CStr = c"stinger";
const DRIVER_DESC: &CStr = c"Gravis Stinger";
const DRIVER_SERIO_DESC: &CStr = c"Gravis Stinger gamepad driver";

const STINGER_MAX_LENGTH: usize = 8;

kernel::serio_device_table!(
    STINGER_IDS,
    [serio::DeviceId::new(
        bindings::SERIO_RS232 as u8,
        bindings::SERIO_ANY as u8,
        bindings::SERIO_ANY as u8,
        bindings::SERIO_STINGER as u8,
    )]
);

/// Per-device state for an attached Gravis Stinger gamepad.
struct Stinger {
    input: Option<RegisteredDevice>,
    idx: usize,
    data: [u8; STINGER_MAX_LENGTH],
}

impl Stinger {
    /// Decodes incoming 4-byte packets from the Gravis Stinger and reports input events.
    fn process_packet(&self) {
        let Some(input) = self.input.as_ref() else {
            return;
        };

        if self.idx == 0 {
            return;
        }

        let d0 = i32::from(self.data[0]);
        let d1 = i32::from(self.data[1]);
        let d2 = i32::from(self.data[2]);
        let d3 = i32::from(self.data[3]);

        // Report button states (active high bits in packet)
        input.report_key(bindings::BTN_A, ((d0 & 0x20) >> 5) != 0);
        input.report_key(bindings::BTN_B, ((d0 & 0x10) >> 4) != 0);
        input.report_key(bindings::BTN_C, ((d0 & 0x08) >> 3) != 0);
        input.report_key(bindings::BTN_X, ((d0 & 0x04) >> 2) != 0);
        input.report_key(bindings::BTN_Y, ((d3 & 0x20) >> 5) != 0);
        input.report_key(bindings::BTN_Z, ((d3 & 0x10) >> 4) != 0);
        input.report_key(bindings::BTN_TL, ((d3 & 0x08) >> 3) != 0);
        input.report_key(bindings::BTN_TR, ((d3 & 0x04) >> 2) != 0);
        input.report_key(bindings::BTN_SELECT, ((d3 & 0x02) >> 1) != 0);
        input.report_key(bindings::BTN_START, (d3 & 0x01) != 0);

        // Report 2-axis position: coordinates in range -64..64
        input.report_abs(bindings::ABS_X, (d1 & 0x3f) - ((d0 & 0x01) << 6));
        input.report_abs(bindings::ABS_Y, ((d0 & 0x02) << 5) - (d2 & 0x3f));

        input.sync();
    }
}

/// Serio driver implementation for Gravis Stinger gamepad.
struct StingerDriver;

impl serio::Driver for StingerDriver {
    type Data = KBox<Stinger>;
    type Pending = AllocatedDevice;
    type Published = RegisteredDevice;

    const ID_TABLE: serio::IdTable = &STINGER_IDS;

    fn init(dev: &serio::Device<device::Bound>) -> Result<(Self::Data, Self::Pending)> {
        let mut input_alloc = AllocatedDevice::new()?;

        input_alloc.set_name(DRIVER_DESC);
        input_alloc.set_id(bus::RS232, bindings::SERIO_STINGER as u16, 0x0001, 0x0100);
        input_alloc.set_parent(dev.as_ref());
        input_alloc.set_phys_from_parent(dev.phys())?;

        // Configure supported buttons
        for btn in [
            bindings::BTN_A,
            bindings::BTN_B,
            bindings::BTN_C,
            bindings::BTN_X,
            bindings::BTN_Y,
            bindings::BTN_Z,
            bindings::BTN_TL,
            bindings::BTN_TR,
            bindings::BTN_START,
            bindings::BTN_SELECT,
        ] {
            input_alloc.set_capability(event_type::KEY, btn);
        }

        // Configure 2-axis analog input
        input_alloc.set_abs_params(bindings::ABS_X, -64, 64, 0, 4)?;
        input_alloc.set_abs_params(bindings::ABS_Y, -64, 64, 0, 4)?;

        let stinger = KBox::new(
            Stinger {
                input: None,
                idx: 0,
                data: [0; STINGER_MAX_LENGTH],
            },
            GFP_KERNEL,
        )?;

        Ok((stinger, input_alloc))
    }

    fn start(pending: Self::Pending) -> Result<Self::Published> {
        pending.register()
    }

    fn attach(
        stinger: &mut <Self::Data as ForeignOwnable>::BorrowedMut<'_>,
        published: Self::Published,
    ) {
        stinger.input = Some(published);
    }

    fn interrupt(
        stinger: &mut <Self::Data as ForeignOwnable>::BorrowedMut<'_>,
        data: u8,
        _flags: u32,
    ) -> IrqReturn {
        if stinger.idx < STINGER_MAX_LENGTH {
            stinger.data[stinger.idx] = data;
            stinger.idx += 1;
        }

        if stinger.idx == 4 {
            stinger.process_packet();
            stinger.idx = 0;
        }

        IrqReturn::Handled
    }

    #[inline]
    fn disconnect(_data: Self::Data) {
        // Automatically drops `stinger`, unregistering and freeing the input device.
    }
}

module! {
    type: StingerModule,
    name: "stinger",
    authors: ["Rust for Linux Contributors"],
    description: "Gravis Stinger gamepad driver in safe Rust",
    license: "GPL",
}

struct StingerModule {
    _reg: serio::Registration<StingerDriver>,
}

impl kernel::Module for StingerModule {
    fn init(module: &'static ThisModule) -> Result<Self> {
        let reg =
            serio::Registration::<StingerDriver>::new(DRIVER_NAME, DRIVER_SERIO_DESC, module)?;
        pr_info!("Gravis Stinger safe Rust driver initialized\n");
        Ok(Self { _reg: reg })
    }
}
