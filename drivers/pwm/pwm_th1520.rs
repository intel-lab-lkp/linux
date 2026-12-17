// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Samsung Electronics Co., Ltd.
// Author: Michal Wilczynski <m.wilczynski@samsung.com>

//! Rust T-HEAD TH1520 PWM driver
//!
//! Limitations:
//! - The period and duty cycle are controlled by 32-bit hardware registers,
//!   limiting the maximum resolution.
//! - The driver supports continuous output mode only; one-shot mode is not
//!   implemented.
//! - The controller hardware provides up to 6 PWM channels.
//! - Reconfiguration is glitch free - new period and duty cycle values are
//!   latched and take effect at the start of the next period.
//! - Polarity is handled via a simple hardware inversion bit; arbitrary
//!   duty cycle offsets are not supported.
//! - Polarity can only be changed before a channel has been started for the first time.
//!   Configured channels are conservatively treated as having started on probe.
//! - Disabling a channel is achieved by configuring a static low output
//!   according to its latched polarity. Clearing the `start` does not reliably
//!   force the static inactive level defined by the `INACTOUT` bit. Hence
//!   this method is not used in this driver.
//!

use kernel::{
    clk::Clk,
    device::{
        Bound,
        Core,
        Device, //
    },
    io::{
        mem::DevresIoMem,
        Io, //
    },
    new_mutex,
    of,
    platform,
    prelude::*,
    pwm,
    sync::Mutex,
    time, //
};

const TH1520_MAX_PWM_NUM: u32 = 6;

// Register offsets
const fn th1520_pwm_chn_base(n: u32) -> usize {
    (n * 0x20) as usize
}

const fn th1520_pwm_ctrl(n: u32) -> usize {
    th1520_pwm_chn_base(n)
}

const fn th1520_pwm_per(n: u32) -> usize {
    th1520_pwm_chn_base(n) + 0x08
}

const fn th1520_pwm_fp(n: u32) -> usize {
    th1520_pwm_chn_base(n) + 0x0c
}

// Control register bits
const TH1520_PWM_START: u32 = 1 << 0;
const TH1520_PWM_CFG_UPDATE: u32 = 1 << 2;
const TH1520_PWM_CONTINUOUS_MODE: u32 = 1 << 5;
const TH1520_PWM_FPOUT: u32 = 1 << 8;

const TH1520_PWM_REG_SIZE: usize = 0xB0;

fn ns_to_cycles(ns: u64, rate_hz: u64) -> u64 {
    const NSEC_PER_SEC_U64: u64 = time::NSEC_PER_SEC as u64;

    ns.saturating_mul(rate_hz) / NSEC_PER_SEC_U64
}

fn cycles_to_ns(cycles: u32, rate_hz: u64) -> u64 {
    const NSEC_PER_SEC_U64: u64 = time::NSEC_PER_SEC as u64;

    (u64::from(cycles) * NSEC_PER_SEC_U64).div_ceil(rate_hz)
}

/// Hardware-specific waveform representation for TH1520.
#[derive(Copy, Clone, Debug, Default)]
struct Th1520WfHw {
    period_cycles: u32,
    duty_cycles: u32,
    ctrl_val: u32,
    enabled: bool,
}

/// Polarity and requested output state for one channel.
#[derive(Copy, Clone, Default)]
struct ChannelState {
    started: bool,
    inverted: bool,
    enabled: bool,
}

/// The driver's private data struct. It holds all necessary devres managed resources.
#[pin_data(PinnedDrop)]
struct Th1520PwmDriverData {
    #[pin]
    iomem: DevresIoMem<TH1520_PWM_REG_SIZE>,
    clk: Clk,
    #[pin]
    channels: Mutex<[ChannelState; TH1520_MAX_PWM_NUM as usize]>,
}

impl pwm::PwmOps for Th1520PwmDriverData {
    type WfHw = Th1520WfHw;

    fn round_waveform_tohw(
        chip: &pwm::Chip<Self>,
        pwm: &pwm::Device,
        wf: &pwm::Waveform,
    ) -> Result<pwm::RoundedWaveform<Self::WfHw>> {
        let data = chip.drvdata();
        let mut status = 0;

        if wf.period_length_ns == 0 {
            dev_dbg!(chip.device(), "Requested period is 0, disabling PWM.\n");

            return Ok(pwm::RoundedWaveform {
                status: 0,
                hardware_waveform: Th1520WfHw {
                    enabled: false,
                    ..Default::default()
                },
            });
        }

        let rate_hz = data.clk.rate().as_hz() as u64;

        let mut period_cycles = ns_to_cycles(wf.period_length_ns, rate_hz).min(u64::from(u32::MAX));

        if period_cycles == 0 {
            dev_dbg!(
                chip.device(),
                "Requested period {} ns is too small for clock rate {} Hz, rounding up.\n",
                wf.period_length_ns,
                rate_hz
            );

            period_cycles = 1;
            status = 1;
        }

        let mut duty_cycles = ns_to_cycles(wf.duty_length_ns, rate_hz).min(u64::from(u32::MAX));
        let offset_cycles = ns_to_cycles(wf.duty_offset_ns, rate_hz).min(u64::from(u32::MAX));

        let mut ctrl_val = TH1520_PWM_CONTINUOUS_MODE;

        // A channel's polarity is latched by its first start. Apply the constraint here
        // so that the rounding and write callbacks describe the same configurations.
        let channel = data.channels.lock()[pwm.hwpwm() as usize];
        let is_inversed = if channel.started {
            channel.inverted
        } else {
            duty_cycles > 0
                && duty_cycles < period_cycles
                && offset_cycles > 0
                && duty_cycles + offset_cycles >= period_cycles
        };
        if is_inversed {
            duty_cycles = period_cycles - duty_cycles;
            // The offset is unique once the period, high time and polarity are fixed.
            // Constant levels have no edge and use the canonical zero offset.
            if duty_cycles > 0
                && duty_cycles < period_cycles
                && cycles_to_ns(duty_cycles as u32, rate_hz) > wf.duty_offset_ns
            {
                status = 1;
            }
        } else {
            ctrl_val |= TH1520_PWM_FPOUT;
        }

        let wfhw = Th1520WfHw {
            // The cast is safe because the value was clamped with `.min(u64::from(u32::MAX))`.
            period_cycles: period_cycles as u32,
            duty_cycles: duty_cycles as u32,
            ctrl_val,
            enabled: true,
        };

        dev_dbg!(
            chip.device(),
            "Requested: {}/{} ns [+{} ns] -> HW: {}/{} cycles, ctrl 0x{:x}, rate {} Hz\n",
            wf.duty_length_ns,
            wf.period_length_ns,
            wf.duty_offset_ns,
            wfhw.duty_cycles,
            wfhw.period_cycles,
            wfhw.ctrl_val,
            rate_hz
        );

        Ok(pwm::RoundedWaveform {
            status,
            hardware_waveform: wfhw,
        })
    }

    fn round_waveform_fromhw(
        chip: &pwm::Chip<Self>,
        _pwm: &pwm::Device,
        wfhw: &Self::WfHw,
        wf: &mut pwm::Waveform,
    ) -> Result {
        let data = chip.drvdata();
        let rate_hz = data.clk.rate().as_hz() as u64;

        if !wfhw.enabled || wfhw.period_cycles == 0 {
            dev_dbg!(
                chip.device(),
                "HW state has zero period, reporting as disabled.\n"
            );
            *wf = pwm::Waveform::default();
            return Ok(());
        }

        wf.period_length_ns = cycles_to_ns(wfhw.period_cycles, rate_hz);

        let duty_cycles = wfhw.duty_cycles;

        if (wfhw.ctrl_val & TH1520_PWM_FPOUT) != 0 {
            wf.duty_length_ns = cycles_to_ns(duty_cycles, rate_hz);
            wf.duty_offset_ns = 0;
        } else {
            let period_cycles = wfhw.period_cycles;
            let original_duty_cycles = period_cycles.saturating_sub(duty_cycles);

            // For an inverted signal, `duty_length_ns` is the high time (period - low_time).
            wf.duty_length_ns = cycles_to_ns(original_duty_cycles, rate_hz);
            // The offset is the initial low time, which is what the hardware register provides.
            wf.duty_offset_ns = if original_duty_cycles == 0 || duty_cycles == 0 {
                0
            } else {
                cycles_to_ns(duty_cycles, rate_hz)
            };
        }

        Ok(())
    }

    fn read_waveform(
        chip: &pwm::Chip<Self>,
        pwm: &pwm::Device,
        parent_dev: &Device<Bound>,
    ) -> Result<Self::WfHw> {
        let data = chip.drvdata();
        let hwpwm = pwm.hwpwm();
        let iomap = data.iomem.access(parent_dev)?;

        let ctrl = iomap.try_read32(th1520_pwm_ctrl(hwpwm))?;
        let period_cycles = iomap.try_read32(th1520_pwm_per(hwpwm))?;
        let duty_cycles = iomap.try_read32(th1520_pwm_fp(hwpwm))?;

        let wfhw = Th1520WfHw {
            period_cycles,
            duty_cycles,
            ctrl_val: ctrl,
            enabled: data.channels.lock()[hwpwm as usize].enabled,
        };

        dev_dbg!(
            chip.device(),
            "PWM-{}: read_waveform: Read hw state - period: {}, duty: {}, ctrl: 0x{:x}, enabled: {}",
            hwpwm,
            wfhw.period_cycles,
            wfhw.duty_cycles,
            wfhw.ctrl_val,
            wfhw.enabled
        );

        Ok(wfhw)
    }

    fn write_waveform(
        chip: &pwm::Chip<Self>,
        pwm: &pwm::Device,
        wfhw: &Self::WfHw,
        parent_dev: &Device<Bound>,
    ) -> Result {
        let data = chip.drvdata();
        let hwpwm = pwm.hwpwm();
        let iomap = data.iomem.access(parent_dev)?;
        let ctrl = iomap.try_read32(th1520_pwm_ctrl(hwpwm))?;
        let mut channels = data.channels.lock();
        let channel = &mut channels[hwpwm as usize];
        let was_started = channel.started;
        let was_enabled = channel.enabled;

        if !wfhw.enabled {
            if was_started {
                // Keep the latched polarity and never issue START together with CFG_UPDATE.
                let ctrl = ctrl & !(TH1520_PWM_START | TH1520_PWM_CFG_UPDATE);
                let period = iomap.try_read32(th1520_pwm_per(hwpwm))?;
                let low_cycles = if channel.inverted { period } else { 0 };
                iomap.try_write32(ctrl, th1520_pwm_ctrl(hwpwm))?;
                iomap.try_write32(low_cycles, th1520_pwm_fp(hwpwm))?;
                iomap.try_write32(ctrl | TH1520_PWM_CFG_UPDATE, th1520_pwm_ctrl(hwpwm))?;
            }
            channel.enabled = false;
            return Ok(());
        }

        let inverted = wfhw.ctrl_val & TH1520_PWM_FPOUT == 0;
        if was_started && channel.inverted != inverted {
            return Err(EINVAL);
        }

        iomap.try_write32(wfhw.ctrl_val, th1520_pwm_ctrl(hwpwm))?;
        iomap.try_write32(wfhw.period_cycles, th1520_pwm_per(hwpwm))?;
        iomap.try_write32(wfhw.duty_cycles, th1520_pwm_fp(hwpwm))?;
        iomap.try_write32(
            wfhw.ctrl_val | TH1520_PWM_CFG_UPDATE,
            th1520_pwm_ctrl(hwpwm),
        )?;

        // Issue START separately when enabling. FP == 0 can also mean constant high.
        if !was_enabled {
            iomap.try_write32(wfhw.ctrl_val | TH1520_PWM_START, th1520_pwm_ctrl(hwpwm))?;
        }

        channel.started = true;
        channel.inverted = inverted;
        channel.enabled = true;

        dev_dbg!(
            chip.device(),
            "PWM-{}: Wrote {}/{} cycles",
            hwpwm,
            wfhw.duty_cycles,
            wfhw.period_cycles,
        );

        Ok(())
    }
}

#[pinned_drop]
impl PinnedDrop for Th1520PwmDriverData {
    fn drop(self: Pin<&mut Self>) {
        self.clk.disable_unprepare();
    }
}

struct Th1520PwmPlatformDriver;

kernel::of_device_table!(
    OF_TABLE,
    <Th1520PwmPlatformDriver as platform::Driver>::IdInfo,
    [(of::DeviceId::new(c"thead,th1520-pwm"), ())]
);

impl platform::Driver for Th1520PwmPlatformDriver {
    type IdInfo = ();
    type Data<'bound> = Self;
    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    fn probe<'bound>(
        pdev: &'bound platform::Device<Core<'_>>,
        _id_info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self, Error> + 'bound {
        let dev = pdev.as_ref();
        let request = pdev.io_request_by_index(0).ok_or(ENODEV)?;

        let clk = Clk::get(dev, None)?;

        clk.prepare_enable()?;

        // TODO: Get exclusive ownership of the clock to prevent rate changes.
        // The Rust equivalent of `clk_rate_exclusive_get()` is not yet available.
        // This should be updated once it is implemented.
        let rate_hz = clk.rate().as_hz();
        if rate_hz == 0 {
            dev_err!(dev, "Clock rate is zero\n");
            return Err(EINVAL);
        }

        if rate_hz > time::NSEC_PER_SEC as usize {
            dev_err!(
                dev,
                "Clock rate {} Hz is too high, not supported.\n",
                rate_hz
            );
            return Err(EINVAL);
        }

        let iomap = request.iomap_sized::<TH1520_PWM_REG_SIZE>()?;

        // START is not a persistent history bit. Live updates can clear it and a
        // zero-duty output can clear FP, so also recognize retained configuration.
        // Treating configured channels as started avoids changing a latched polarity
        // after unbind/rebind. A completely reset register bank starts afresh.
        let mut channels = [ChannelState::default(); TH1520_MAX_PWM_NUM as usize];
        for channel in 0..TH1520_MAX_PWM_NUM {
            let ctrl = iomap.try_read32(th1520_pwm_ctrl(channel))?;
            let period = iomap.try_read32(th1520_pwm_per(channel))?;
            let duty = iomap.try_read32(th1520_pwm_fp(channel))?;
            channels[channel as usize] = ChannelState {
                started: ctrl
                    & (TH1520_PWM_START | TH1520_PWM_CFG_UPDATE | TH1520_PWM_CONTINUOUS_MODE)
                    != 0
                    || period != 0
                    || duty != 0,
                inverted: ctrl & TH1520_PWM_FPOUT == 0,
                enabled: period != 0,
            };
        }

        let chip = pwm::Chip::new(
            dev,
            TH1520_MAX_PWM_NUM,
            try_pin_init!(Th1520PwmDriverData {
                iomem <- iomap.into_devres(),
                clk <- clk,
                channels <- new_mutex!(channels),
            }),
        )?;

        chip.register()?;

        Ok(Th1520PwmPlatformDriver)
    }
}

kernel::module_pwm_platform_driver! {
    type: Th1520PwmPlatformDriver,
    name: "pwm-th1520",
    authors: ["Michal Wilczynski <m.wilczynski@samsung.com>"],
    description: "T-HEAD TH1520 PWM driver",
    license: "GPL v2",
}
