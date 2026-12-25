// SPDX-License-Identifier: GPL-2.0
/*
 * DesignWare PWM Controller driver core
 *
 * Copyright (C) 2018-2020 Intel Corporation
 *
 * Author: Felipe Balbi (Intel)
 * Author: Jarkko Nikula <jarkko.nikula@linux.intel.com>
 * Author: Raymond Tan <raymond.tan@intel.com>
 */

#define DEFAULT_SYMBOL_NAMESPACE "dwc_pwm"

#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/pwm.h>

#include "pwm-dwc.h"

struct dwc_pwm_waveform {
	u32 ctrl;
	u32 ld_cnt;
	u32 ld_cnt2;
};

/* Both the low and the high phase are between 1 and 2^32 clock ticks long */
#define DWC_TIM_PHASE_MIN	1ULL
#define DWC_TIM_PHASE_MAX	BIT_ULL(32)

static u64 dwc_pwm_ns_to_ticks(struct dwc_pwm *dwc, u64 ns)
{
	return div_u64(ns, dwc->clk_ns);
}

static u64 dwc_pwm_ticks_to_ns(struct dwc_pwm *dwc, u64 ticks)
{
	return ticks * dwc->clk_ns;
}

/*
 * The hardware emits the low phase first and then the high phase. As the
 * start of a period is arbitrary, the waveform is described relative to
 * the rising edge (duty_offset_ns = 0), which makes normal polarity
 * representable. A requested non-zero duty offset is rounded down to 0;
 * requests that need an exact offset are rejected by the PWM core.
 */
static int dwc_pwm_round_waveform_tohw(struct pwm_chip *chip,
				       struct pwm_device *pwm,
				       const struct pwm_waveform *wf,
				       void *_wfhw)
{
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	struct dwc_pwm_waveform *wfhw = _wfhw;
	u64 period, duty, high, low;
	int ret = 0;

	if (wf->period_length_ns == 0) {
		*wfhw = (struct dwc_pwm_waveform){
			.ctrl = 0,
		};

		return 0;
	}

	period = dwc_pwm_ns_to_ticks(dwc, wf->period_length_ns);
	duty = dwc_pwm_ns_to_ticks(dwc, wf->duty_length_ns);

	if (period < 2 * DWC_TIM_PHASE_MIN) {
		/*
		 * The requested period is too short for the hardware, pick the
		 * smallest possible one.
		 */
		period = 2 * DWC_TIM_PHASE_MIN;
		ret = 1;
	} else if (period > 2 * DWC_TIM_PHASE_MAX) {
		period = 2 * DWC_TIM_PHASE_MAX;
	}

	/*
	 * The high phase must leave room for a valid low phase and the other
	 * way around.
	 */
	high = min3(duty, period - DWC_TIM_PHASE_MIN, DWC_TIM_PHASE_MAX);
	if (high < DWC_TIM_PHASE_MIN ||
	    period - high > DWC_TIM_PHASE_MAX) {
		/*
		 * Pick the shortest high phase that fits into the period
		 * together with a valid low phase. Note that
		 * period - DWC_TIM_PHASE_MAX must not be evaluated for a
		 * period shorter than DWC_TIM_PHASE_MAX as it would wrap
		 * around.
		 */
		if (period > DWC_TIM_PHASE_MAX)
			high = period - DWC_TIM_PHASE_MAX;
		else
			high = DWC_TIM_PHASE_MIN;
		ret = 1;
	}
	low = period - high;

	*wfhw = (struct dwc_pwm_waveform){
		.ctrl = DWC_TIM_CTRL_EN | DWC_TIM_CTRL_MODE_USER |
			DWC_TIM_CTRL_PWM,
		.ld_cnt = low - 1,
		.ld_cnt2 = high - 1,
	};

	dev_dbg(&chip->dev, "pwm#%u: %llu/%llu [+%llu] -> CTRL: %08x, LD_CNT: %08x, LD_CNT2: %08x\n",
		pwm->hwpwm, wf->duty_length_ns, wf->period_length_ns,
		wf->duty_offset_ns, wfhw->ctrl, wfhw->ld_cnt, wfhw->ld_cnt2);

	return ret;
}

static int dwc_pwm_round_waveform_fromhw(struct pwm_chip *chip,
					 struct pwm_device *pwm,
					 const void *_wfhw,
					 struct pwm_waveform *wf)
{
	const struct dwc_pwm_waveform *wfhw = _wfhw;
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	u64 high, low;

	if (!(wfhw->ctrl & DWC_TIM_CTRL_EN)) {
		*wf = (struct pwm_waveform){
			.period_length_ns = 0,
		};

		return 0;
	}

	low = (u64)wfhw->ld_cnt + 1;

	/*
	 * If we're not in PWM, technically the output is a 50-50
	 * based on the timer load-count only.
	 */
	if (wfhw->ctrl & DWC_TIM_CTRL_PWM)
		high = (u64)wfhw->ld_cnt2 + 1;
	else
		high = low;

	/*
	 * Report the waveform relative to the rising edge, consistent with
	 * dwc_pwm_round_waveform_tohw().
	 */
	*wf = (struct pwm_waveform){
		.period_length_ns = dwc_pwm_ticks_to_ns(dwc, low + high),
		.duty_length_ns = dwc_pwm_ticks_to_ns(dwc, high),
		.duty_offset_ns = 0,
	};

	return 0;
}

static int dwc_pwm_read_waveform(struct pwm_chip *chip, struct pwm_device *pwm,
				 void *_wfhw)
{
	struct dwc_pwm_waveform *wfhw = _wfhw;
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	int ret;

	ret = pm_runtime_resume_and_get(pwmchip_parent(chip));
	if (ret < 0)
		return ret;

	wfhw->ctrl = dwc_pwm_readl(dwc, DWC_TIM_CTRL(pwm->hwpwm));
	wfhw->ld_cnt = dwc_pwm_readl(dwc, DWC_TIM_LD_CNT(pwm->hwpwm));
	wfhw->ld_cnt2 = dwc_pwm_readl(dwc, DWC_TIM_LD_CNT2(pwm->hwpwm));

	pm_runtime_put_sync(pwmchip_parent(chip));

	return 0;
}

static int dwc_pwm_write_waveform(struct pwm_chip *chip, struct pwm_device *pwm,
				  const void *_wfhw)
{
	const struct dwc_pwm_waveform *wfhw = _wfhw;
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	bool was_enabled;
	u32 ctrl;
	int ret;

	ret = pm_runtime_resume_and_get(pwmchip_parent(chip));
	if (ret < 0)
		return ret;

	/*
	 * Determine the enabled state from the control register rather than
	 * pwm->state.enabled, which the PWM core only initializes from the
	 * hardware when a consumer requests a channel.
	 */
	ctrl = dwc_pwm_readl(dwc, DWC_TIM_CTRL(pwm->hwpwm));
	was_enabled = ctrl & DWC_TIM_CTRL_EN;

	if (!(wfhw->ctrl & DWC_TIM_CTRL_EN)) {
		if (was_enabled) {
			dwc_pwm_writel(dwc, ctrl & ~DWC_TIM_CTRL_EN,
				       DWC_TIM_CTRL(pwm->hwpwm));
			pm_runtime_put_noidle(pwmchip_parent(chip));
		}

		pm_runtime_put_sync(pwmchip_parent(chip));

		return 0;
	}

	if (!was_enabled)
		pm_runtime_get_noresume(pwmchip_parent(chip));

	/*
	 * Specification says timer usage flow is to disable timer, then
	 * program it followed by enable. It also says Load Count is loaded
	 * into timer after it is enabled - either after a disable or
	 * a reset. Based on measurements it happens also without disable
	 * whenever Load Count is updated. But follow the specification.
	 */
	dwc_pwm_writel(dwc, ctrl & ~DWC_TIM_CTRL_EN, DWC_TIM_CTRL(pwm->hwpwm));

	/*
	 * Write Load Count and Load Count 2 registers. Former defines the
	 * width of low period and latter the width of high period in terms
	 * multiple of input clock periods:
	 * Width = ((Count + 1) * input clock period).
	 */
	dwc_pwm_writel(dwc, wfhw->ld_cnt, DWC_TIM_LD_CNT(pwm->hwpwm));
	dwc_pwm_writel(dwc, wfhw->ld_cnt2, DWC_TIM_LD_CNT2(pwm->hwpwm));

	/*
	 * Set user-defined mode, timer reloads from Load Count registers
	 * when it counts down to 0.
	 * Set PWM mode, it makes output to toggle and width of low and high
	 * periods are set by Load Count registers.
	 */
	dwc_pwm_writel(dwc, wfhw->ctrl & ~DWC_TIM_CTRL_EN,
		       DWC_TIM_CTRL(pwm->hwpwm));

	/*
	 * Enable timer. Output starts from low period.
	 */
	dwc_pwm_writel(dwc, wfhw->ctrl, DWC_TIM_CTRL(pwm->hwpwm));

	pm_runtime_put_sync(pwmchip_parent(chip));

	return 0;
}

static const struct pwm_ops dwc_pwm_ops = {
	.sizeof_wfhw = sizeof(struct dwc_pwm_waveform),
	.round_waveform_tohw = dwc_pwm_round_waveform_tohw,
	.round_waveform_fromhw = dwc_pwm_round_waveform_fromhw,
	.read_waveform = dwc_pwm_read_waveform,
	.write_waveform = dwc_pwm_write_waveform,
};

struct pwm_chip *dwc_pwm_alloc(struct device *dev)
{
	struct pwm_chip *chip;
	struct dwc_pwm *dwc;

	chip = devm_pwmchip_alloc(dev, DWC_TIMERS_TOTAL, sizeof(*dwc));
	if (IS_ERR(chip))
		return chip;
	dwc = to_dwc_pwm(chip);

	dwc->clk_ns = 10;
	chip->ops = &dwc_pwm_ops;

	return chip;
}
EXPORT_SYMBOL_GPL(dwc_pwm_alloc);

MODULE_AUTHOR("Felipe Balbi (Intel)");
MODULE_AUTHOR("Jarkko Nikula <jarkko.nikula@linux.intel.com>");
MODULE_AUTHOR("Raymond Tan <raymond.tan@intel.com>");
MODULE_DESCRIPTION("DesignWare PWM Controller");
MODULE_LICENSE("GPL");
