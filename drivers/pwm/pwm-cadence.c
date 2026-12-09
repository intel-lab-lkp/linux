// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Cadence TTC PWM driver
 *
 * Configures Cadence Triple Timer Counter channels as PWM outputs.
 * Binds to auxiliary-bus devices created by the TTC clocksource driver.
 *
 * Limitations:
 * - When PWM is stopped, timer counter gets stopped immediately. This
 *   doesn't allow the current PWM period to complete and stops abruptly.
 * - The output may remain at its last level when PWM is disabled.
 * - When user requests a change in any parameter of PWM (period/duty cycle/
 *   polarity) while PWM is in enabled state:
 *	- PWM is stopped abruptly.
 *	- Requested parameter is changed.
 *	- Fresh PWM cycle is started.
 * - The rising edge can occur only at the beginning of a period or at
 *   period - duty. Unsupported duty offsets are rounded down.
 *
 * Copyright (C) 2026, Advanced Micro Devices, Inc.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pwm.h>
#include <linux/timer-cadence-ttc.h>

struct cdns_ttc_pwm {
	const struct ttc_shared_data	*sd;
	u32				max_count;
};

/*
 * Hardware representation of a TTC PWM waveform, shared by the
 * four waveform callbacks.
 */
struct cdns_ttc_pwm_wfhw {
	u32	interval;	/* Period in counter ticks */
	u32	match;		/* Waveform transition point in ticks */
	u32	psv;		/* Clock divider: 2^(psv + 1) */
	bool	use_prescaler;
	bool	enabled;
	bool	inverted;	/* WAVE_POL is cleared */
};

static inline struct cdns_ttc_pwm *to_cdns_ttc_pwm(struct pwm_chip *chip)
{
	return pwmchip_get_drvdata(chip);
}

static int cdns_ttc_pwm_round_waveform_tohw(struct pwm_chip *chip,
					    struct pwm_device *pwm,
					    const struct pwm_waveform *wf,
					    void *_wfhw)
{
	struct cdns_ttc_pwm *priv = to_cdns_ttc_pwm(chip);
	u64 period_cycles, duty_cycles, offset_cycles;
	struct cdns_ttc_pwm_wfhw *wfhw = _wfhw;
	unsigned long rate = priv->sd->rate;
	unsigned int shift;

	*wfhw = (struct cdns_ttc_pwm_wfhw){ };

	if (!wf->period_length_ns)
		return 0;

	wfhw->enabled = true;

	period_cycles = mul_u64_u64_div_u64(wf->period_length_ns, rate,
					    NSEC_PER_SEC);
	if (!period_cycles) {
		/* Requested period is shorter than one tick, round up. */
		wfhw->interval = 1;
		return 1;
	}

	/*
	 * Use the smallest prescaler that makes the period fit into the
	 * counter. This gives the longest period not exceeding the request
	 * and the finest duty resolution.
	 */
	shift = min_t(unsigned int,
		      fls64(period_cycles >> priv->sd->timer_width),
		      TTC_CLK_CNTRL_PSV_MAX + 1);
	if (shift) {
		wfhw->use_prescaler = true;
		wfhw->psv = shift - 1;
	}

	wfhw->interval = min_t(u64, period_cycles >> shift, priv->max_count);

	duty_cycles = mul_u64_u64_div_u64(wf->duty_length_ns, rate,
					  NSEC_PER_SEC) >> shift;
	duty_cycles = min_t(u64, duty_cycles, wfhw->interval);

	offset_cycles = mul_u64_u64_div_u64(wf->duty_offset_ns, rate,
					    NSEC_PER_SEC) >> shift;

	/*
	 * The rising edge occurs at the start of the period (WAVE_POL set)
	 * or at interval - duty_cycles (WAVE_POL cleared). Select the latter
	 * only if it does not exceed the requested offset.
	 *
	 * Use match = 0 for constant outputs to avoid a one-tick pulse
	 * at the period boundary.
	 */
	if (duty_cycles && offset_cycles >= wfhw->interval - duty_cycles) {
		wfhw->inverted = true;
		wfhw->match = wfhw->interval - duty_cycles;
	} else {
		wfhw->match = duty_cycles;
	}

	return 0;
}

static int cdns_ttc_pwm_round_waveform_fromhw(struct pwm_chip *chip,
					      struct pwm_device *pwm,
					      const void *_wfhw,
					      struct pwm_waveform *wf)
{
	struct cdns_ttc_pwm *priv = to_cdns_ttc_pwm(chip);
	const struct cdns_ttc_pwm_wfhw *wfhw = _wfhw;
	unsigned long rate = priv->sd->rate;
	u64 period_ticks, match_ticks;
	unsigned int shift;

	*wf = (struct pwm_waveform){ };

	if (!wfhw->enabled)
		return 0;

	shift = wfhw->use_prescaler ? wfhw->psv + 1 : 0;
	period_ticks = (u64)wfhw->interval << shift;
	match_ticks = (u64)wfhw->match << shift;

	/*
	 * Round up, so that passing the result to .round_waveform_tohw()
	 * yields the same register values again.
	 */
	wf->period_length_ns = mul_u64_u64_div_u64_roundup(period_ticks,
							   NSEC_PER_SEC, rate);

	if (wfhw->inverted) {
		wf->duty_length_ns =
			mul_u64_u64_div_u64_roundup(period_ticks - match_ticks,
						    NSEC_PER_SEC, rate);

		/* A constant low output has no rising edge. */
		if (wfhw->match < wfhw->interval)
			wf->duty_offset_ns =
				mul_u64_u64_div_u64_roundup(match_ticks,
							    NSEC_PER_SEC, rate);
	} else {
		wf->duty_length_ns = mul_u64_u64_div_u64_roundup(match_ticks,
								 NSEC_PER_SEC,
								 rate);
	}

	return 0;
}

static int cdns_ttc_pwm_read_waveform(struct pwm_chip *chip,
				      struct pwm_device *pwm,
				      void *_wfhw)
{
	struct cdns_ttc_pwm *priv = to_cdns_ttc_pwm(chip);
	struct cdns_ttc_pwm_wfhw *wfhw = _wfhw;
	unsigned int hwpwm = pwm->hwpwm;
	u32 ctrl, clk_ctrl;

	*wfhw = (struct cdns_ttc_pwm_wfhw){ };

	ctrl = ttc_ch_readl(priv->sd, hwpwm, TTC_CNT_CNTRL_OFFSET);

	if (ctrl & (TTC_CNT_CNTRL_DISABLE_MASK | TTC_CNT_CNTRL_WAVE_EN))
		return 0;

	wfhw->enabled = true;
	wfhw->inverted = !(ctrl & TTC_CNT_CNTRL_WAVE_POL);

	clk_ctrl = ttc_ch_readl(priv->sd, hwpwm, TTC_CLK_CNTRL_OFFSET);
	if (clk_ctrl & TTC_CLK_CNTRL_PS_EN) {
		wfhw->use_prescaler = true;
		wfhw->psv = FIELD_GET(TTC_CLK_CNTRL_PSV_MASK, clk_ctrl);
	}

	wfhw->interval = ttc_ch_readl(priv->sd, hwpwm, TTC_INTR_VAL_OFFSET);
	wfhw->match = ttc_ch_readl(priv->sd, hwpwm, TTC_MATCH_CNT_VAL_OFFSET);

	/* A match value beyond the interval is never reached. */
	if (wfhw->match > wfhw->interval)
		wfhw->match = wfhw->interval;

	return 0;
}

static int cdns_ttc_pwm_write_waveform(struct pwm_chip *chip,
				       struct pwm_device *pwm,
				       const void *_wfhw)
{
	struct cdns_ttc_pwm *priv = to_cdns_ttc_pwm(chip);
	const struct cdns_ttc_pwm_wfhw *wfhw = _wfhw;
	unsigned int hwpwm = pwm->hwpwm;
	u32 ctrl;

	/* Disable the channel before reconfiguring */
	ctrl = ttc_ch_readl(priv->sd, hwpwm, TTC_CNT_CNTRL_OFFSET);
	ctrl |= TTC_CNT_CNTRL_DISABLE_MASK;
	ttc_ch_writel(priv->sd, hwpwm, TTC_CNT_CNTRL_OFFSET, ctrl);

	if (!wfhw->enabled)
		return 0;

	/* Set polarity */
	if (wfhw->inverted)
		ctrl &= ~TTC_CNT_CNTRL_WAVE_POL;
	else
		ctrl |= TTC_CNT_CNTRL_WAVE_POL;
	ttc_ch_writel(priv->sd, hwpwm, TTC_CNT_CNTRL_OFFSET, ctrl);

	/* Program interval and match registers */
	ttc_ch_writel(priv->sd, hwpwm, TTC_INTR_VAL_OFFSET, wfhw->interval);
	ttc_ch_writel(priv->sd, hwpwm, TTC_MATCH_CNT_VAL_OFFSET, wfhw->match);

	/* Configure prescaler */
	ctrl = ttc_ch_readl(priv->sd, hwpwm, TTC_CLK_CNTRL_OFFSET);
	if (wfhw->use_prescaler) {
		ctrl &= ~TTC_CLK_CNTRL_PSV_MASK;
		ctrl |= FIELD_PREP(TTC_CLK_CNTRL_PSV_MASK, wfhw->psv);
		ctrl |= TTC_CLK_CNTRL_PS_EN;
	} else {
		ctrl &= ~TTC_CLK_CNTRL_PS_EN;
	}
	ttc_ch_writel(priv->sd, hwpwm, TTC_CLK_CNTRL_OFFSET, ctrl);

	ctrl = ttc_ch_readl(priv->sd, hwpwm, TTC_CNT_CNTRL_OFFSET);
	ctrl |= TTC_CNT_CNTRL_INT | TTC_CNT_CNTRL_MATCH | TTC_CNT_CNTRL_RST;
	ctrl &= ~(TTC_CNT_CNTRL_DISABLE_MASK | TTC_CNT_CNTRL_WAVE_EN);
	ttc_ch_writel(priv->sd, hwpwm, TTC_CNT_CNTRL_OFFSET, ctrl);

	return 0;
}

static const struct pwm_ops cdns_ttc_pwm_ops = {
	.sizeof_wfhw = sizeof(struct cdns_ttc_pwm_wfhw),
	.round_waveform_tohw = cdns_ttc_pwm_round_waveform_tohw,
	.round_waveform_fromhw = cdns_ttc_pwm_round_waveform_fromhw,
	.read_waveform = cdns_ttc_pwm_read_waveform,
	.write_waveform = cdns_ttc_pwm_write_waveform,
};

static int cdns_ttc_pwm_probe(struct auxiliary_device *auxdev,
			      const struct auxiliary_device_id *id)
{
	const struct ttc_shared_data *sd = dev_get_platdata(&auxdev->dev);
	struct device *dev = &auxdev->dev;
	struct cdns_ttc_pwm *priv;
	struct pwm_chip *chip;
	int ret;

	if (!sd)
		return -EINVAL;

	chip = devm_pwmchip_alloc(dev, TTC_NUM_CHANNELS, sizeof(*priv));
	if (IS_ERR(chip))
		return PTR_ERR(chip);

	priv = to_cdns_ttc_pwm(chip);
	priv->sd = sd;
	priv->max_count = BIT_ULL(sd->timer_width) - 1;

	ret = devm_clk_rate_exclusive_get(dev, sd->clk);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to lock clock rate\n");

	chip->ops = &cdns_ttc_pwm_ops;

	ret = devm_pwmchip_add(dev, chip);
	if (ret)
		return dev_err_probe(dev, ret, "could not register PWM chip\n");

	return 0;
}

static const struct auxiliary_device_id cdns_ttc_pwm_id_table[] = {
	{ .name = "timer_cadence_ttc.pwm" },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, cdns_ttc_pwm_id_table);

static struct auxiliary_driver cdns_ttc_pwm_driver = {
	.name     = "cdns_ttc_pwm",
	.probe    = cdns_ttc_pwm_probe,
	.id_table = cdns_ttc_pwm_id_table,
};
module_auxiliary_driver(cdns_ttc_pwm_driver);

MODULE_AUTHOR("Mubin Sayyed <mubin.sayyed@amd.com>");
MODULE_AUTHOR("Meher Thanmaiee <meherthanmaiee.vanukuri@amd.com>");
MODULE_DESCRIPTION("Cadence TTC PWM driver");
MODULE_LICENSE("GPL");
