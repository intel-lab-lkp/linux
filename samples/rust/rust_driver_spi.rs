// SPDX-License-Identifier: GPL-2.0

//! Rust SPI driver sample.

use kernel::{
    device::Core,
    of,
    prelude::*,
    spi, //
};

struct SampleDriver;

kernel::spi_device_table! {
    SPI_TABLE,
    <SampleDriver as spi::Driver>::IdInfo,
    [(spi::DeviceId::new(c"rust_driver_spi"), 0)]
}

kernel::of_device_table! {
    OF_TABLE,
    <SampleDriver as spi::Driver>::IdInfo,
    [(of::DeviceId::new(c"test,rust_driver_spi"), 0)]
}

impl spi::Driver for SampleDriver {
    type IdInfo = u32;
    type Data<'bound> = Self;

    const SPI_ID_TABLE: Option<spi::IdTable<Self::IdInfo>> = Some(&SPI_TABLE);
    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    fn probe<'bound>(
        sdev: &'bound spi::SpiDevice<Core<'_>>,
        info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self, Error> + 'bound {
        let dev = sdev.as_ref();

        dev_info!(dev, "Probe Rust SPI driver sample.\n");
        dev_info!(dev, "max_speed_hz: {}.\n", sdev.max_speed_hz());
        dev_info!(dev, "bits_per_word: {}.\n", sdev.bits_per_word());
        dev_info!(dev, "mode: {:#x}.\n", sdev.mode());

        if let Some(info) = info {
            dev_info!(dev, "Probed with info: '{}'.\n", info);
        }

        Ok(Self)
    }

    fn shutdown<'bound>(sdev: &'bound spi::SpiDevice<Core<'_>>, _this: Pin<&Self>) {
        dev_info!(sdev.as_ref(), "Shutdown Rust SPI driver sample.\n");
    }

    fn unbind<'bound>(sdev: &'bound spi::SpiDevice<Core<'_>>, _this: Pin<&Self>) {
        dev_info!(sdev.as_ref(), "Unbind Rust SPI driver sample.\n");
    }
}

kernel::module_spi_driver! {
    type: SampleDriver,
    name: "rust_driver_spi",
    authors: ["Shuai Liu"],
    description: "Rust SPI driver",
    license: "GPL v2",
}
