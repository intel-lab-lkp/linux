// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * Limitations:
 * - The controller has a shared output-enable register (TOPCTL0) and up to
 *   ten frames, each with its own register block and its own period, duty
 *   cycle and polarity configuration.
 * - Period and duty cycle are counted in cycles of the shared core clock. The
 *   period is 2 to 65536 cycles and the duty cycle is at most one cycle less
 *   than the period.
 * - Changes to the period and duty cycle are latched into the hardware by
 *   writing the UPDATE register.
 * - The frame reset register is not implemented, so the period of a frame can
 *   only be set once until the PWM is freed again.
 * - A waveform with an offset is only supported if the active phase extends to
 *   the end of the period, which is configured as inversed polarity.
 * - The AHB and core clocks are kept enabled while an output is enabled.
 * - All outputs are disabled at probe time.
 */

#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/ioport.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/regmap.h>

/* Shared registers */
#define QCOM_PWM_TOPCTL0			0x0

#define QCOM_PWM_FRAME_STRIDE			0x1000

/* Offsets within each frame */
#define QCOM_PWM_CTL0				0x0
#define QCOM_PWM_CTL0_POLARITY			BIT(0)
#define QCOM_PWM_CTL0_ROLLOVER_CNT		BIT(4)
#define QCOM_PWM_CTL1				0x4
#define QCOM_PWM_CTL2				0x8
#define QCOM_PWM_CYC_CFG			0xc
#define QCOM_PWM_UPDATE				0x10
#define QCOM_PWM_UPDATE_FRAME_UPDATE		BIT(0)

/* All per-frame 16-bit value fields (CYC_CFG, CTL1, CTL2). */
#define QCOM_PWM_VAL_MASK			GENMASK(15, 0)

#define QCOM_PWM_NUM_FRAMES			10

/*
 * struct qcom_pwm_frames - Information regarding per PWM frame
 * @cycles: period (in core clock cycles) last programmed, valid if @freq_set.
 * @is_enabled: whether the output is enabled, in which case the clocks are
 *	held by this frame.
 * @freq_set: whether the period has been programmed since the frame was
 *	requested. It cannot be changed afterwards.
 */
struct qcom_pwm_frames {
	u32 cycles;
	bool is_enabled;
	bool freq_set;
};

/*
 * struct qcom_pwm_chip - Information regarding per PWM block
 * @regmap: regmap covering the shared control and all PWM frames.
 * @frames: structure for all frames of each PWM block.
 * @ahb: AHB clock providing access to the PDM block.
 * @core: shared clock providing the PWM frame rate.
 */
struct qcom_pwm_chip {
	struct regmap *regmap;
	struct qcom_pwm_frames *frames;
	struct clk *ahb;
	struct clk *core;
};

/*
 * struct qcom_pwm_waveform - hardware representation of a waveform
 * @cycles: period in core clock cycles, in [2, 65536]. 0 means disabled.
 * @duty_cycles: value for QCOM_PWM_CTL1, in [0, @cycles - 1]. With normal
 *	polarity this is the high time, with inversed polarity the low time.
 * @inversed: value for the polarity bit.
 */
struct qcom_pwm_waveform {
	u32 cycles;
	u32 duty_cycles;
	bool inversed;
};

static inline struct qcom_pwm_chip *qcom_pwm_from_chip(struct pwm_chip *chip)
{
	return pwmchip_get_drvdata(chip);
}

static unsigned int qcom_pwm_frame_offset(unsigned int channel)
{
	/* Frame 0 follows the shared control block. */
	return (channel + 1) * QCOM_PWM_FRAME_STRIDE;
}

static int qcom_pwm_clks_enable(struct qcom_pwm_chip *qpwm)
{
	int ret;

	ret = clk_prepare_enable(qpwm->ahb);
	if (ret)
		return ret;

	ret = clk_prepare_enable(qpwm->core);
	if (ret)
		clk_disable_unprepare(qpwm->ahb);

	return ret;
}

static void qcom_pwm_clks_disable(struct qcom_pwm_chip *qpwm)
{
	clk_disable_unprepare(qpwm->core);
	clk_disable_unprepare(qpwm->ahb);
}

static u64 qcom_pwm_cycles_to_ns(u32 cycles, unsigned long rate)
{
	return DIV_ROUND_UP_ULL((u64)cycles * NSEC_PER_SEC, rate);
}

static void qcom_pwm_hw_to_wf(const struct qcom_pwm_waveform *wfhw,
			      unsigned long rate, struct pwm_waveform *wf)
{
	u64 period, duty;

	if (!wfhw->cycles) {
		*wf = (struct pwm_waveform){ };
		return;
	}

	period = qcom_pwm_cycles_to_ns(wfhw->cycles, rate);
	duty = qcom_pwm_cycles_to_ns(wfhw->duty_cycles, rate);

	wf->period_length_ns = period;
	if (wfhw->inversed) {
		wf->duty_length_ns = period - duty;
		wf->duty_offset_ns = duty;
	} else {
		wf->duty_length_ns = duty;
		wf->duty_offset_ns = 0;
	}
}

static int qcom_pwm_round_waveform_tohw(struct pwm_chip *chip,
					struct pwm_device *pwm,
					const struct pwm_waveform *wf,
					void *_wfhw)
{
	struct qcom_pwm_chip *qpwm = qcom_pwm_from_chip(chip);
	struct qcom_pwm_waveform *wfhw = _wfhw;
	struct pwm_waveform wf_rounded;
	unsigned long rate;
	u64 cycles, duty;
	int ret = 0;

	if (!wf->period_length_ns) {
		*wfhw = (struct qcom_pwm_waveform){ };
		return 0;
	}

	rate = clk_get_rate(qpwm->core);
	if (!rate)
		return -EINVAL;

	/*
	 * Number of core clock cycles in one period, rounded down. QCOM_PWM_CYC_CFG
	 * holds (cycles - 1) in 16 bits, so cycles is limited to [2, 65536].
	 */
	cycles = mul_u64_u64_div_u64(wf->period_length_ns, rate, NSEC_PER_SEC);
	cycles = min_t(u64, cycles, QCOM_PWM_VAL_MASK + 1);
	if (cycles < 2) {
		/* Period too short, use the shortest possible one. */
		cycles = 2;
		ret = 1;
	}

	wfhw->cycles = cycles;

	/*
	 * The hardware only knows the polarity bit, a duty cycle that starts
	 * after an offset is only representable if it extends to the end of the
	 * period (inversed polarity). Other offsets are rounded down to 0.
	 */
	if (wf->duty_offset_ns &&
	    wf->duty_length_ns + wf->duty_offset_ns >= wf->period_length_ns) {
		wfhw->inversed = true;
		duty = wf->duty_offset_ns;
	} else {
		wfhw->inversed = false;
		duty = wf->duty_length_ns;
	}

	/*
	 * QCOM_PWM_CTL1 has to be smaller than the period, so a duty cycle of 100%
	 * (or 0% with inversed polarity) is limited to cycles - 1.
	 */
	duty = mul_u64_u64_div_u64(duty, rate, NSEC_PER_SEC);
	wfhw->duty_cycles = min_t(u64, duty, cycles - 1);

	/* Report if anything was rounded up or can't be represented. */
	qcom_pwm_hw_to_wf(wfhw, rate, &wf_rounded);
	if (wf_rounded.period_length_ns > wf->period_length_ns ||
	    wf_rounded.duty_length_ns > wf->duty_length_ns ||
	    wf_rounded.duty_offset_ns > wf->duty_offset_ns)
		ret = 1;

	return ret;
}

static int qcom_pwm_round_waveform_fromhw(struct pwm_chip *chip,
					  struct pwm_device *pwm,
					  const void *wfhw, struct pwm_waveform *wf)
{
	struct qcom_pwm_chip *qpwm = qcom_pwm_from_chip(chip);
	unsigned long rate = clk_get_rate(qpwm->core);

	if (!rate)
		return -EINVAL;

	qcom_pwm_hw_to_wf(wfhw, rate, wf);

	return 0;
}

static int qcom_pwm_read_waveform(struct pwm_chip *chip,
				  struct pwm_device *pwm, void *_wfhw)
{
	struct qcom_pwm_chip *qpwm = qcom_pwm_from_chip(chip);
	struct qcom_pwm_frames *frame = &qpwm->frames[pwm->hwpwm];
	unsigned int offset = qcom_pwm_frame_offset(pwm->hwpwm);
	struct qcom_pwm_waveform *wfhw = _wfhw;
	u32 ctl0, ctl1, cyc_cfg;
	int ret;

	/* The clocks are only held, and the registers accessible, if enabled. */
	if (!frame->is_enabled) {
		*wfhw = (struct qcom_pwm_waveform){ };
		return 0;
	}

	ret = regmap_read(qpwm->regmap, offset + QCOM_PWM_CTL0, &ctl0);
	if (ret)
		return ret;

	ret = regmap_read(qpwm->regmap, offset + QCOM_PWM_CTL1, &ctl1);
	if (ret)
		return ret;

	ret = regmap_read(qpwm->regmap, offset + QCOM_PWM_CYC_CFG, &cyc_cfg);
	if (ret)
		return ret;

	wfhw->cycles = (cyc_cfg & QCOM_PWM_VAL_MASK) + 1;
	wfhw->duty_cycles = min(ctl1 & QCOM_PWM_VAL_MASK, wfhw->cycles - 1);
	wfhw->inversed = ctl0 & QCOM_PWM_CTL0_POLARITY;

	return 0;
}

static int qcom_pwm_frame_config(struct qcom_pwm_chip *qpwm, unsigned int channel,
				 const struct qcom_pwm_waveform *wfhw)
{
	struct qcom_pwm_frames *frame = &qpwm->frames[channel];
	unsigned int offset = qcom_pwm_frame_offset(channel);
	struct regmap *regmap = qpwm->regmap;
	int ret;

	if (!frame->freq_set) {
		ret = regmap_update_bits(regmap, offset + QCOM_PWM_CYC_CFG,
					 QCOM_PWM_VAL_MASK, wfhw->cycles - 1);
		if (ret)
			return ret;

		frame->cycles = wfhw->cycles;
		frame->freq_set = true;
	}

	ret = regmap_assign_bits(regmap, offset + QCOM_PWM_CTL0,
				 QCOM_PWM_CTL0_POLARITY, wfhw->inversed);
	if (ret)
		return ret;

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_CTL2, QCOM_PWM_VAL_MASK, 0);
	if (ret)
		return ret;

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_CTL1,
				 QCOM_PWM_VAL_MASK, wfhw->duty_cycles);
	if (ret)
		return ret;

	return regmap_set_bits(regmap, offset + QCOM_PWM_UPDATE,
			       QCOM_PWM_UPDATE_FRAME_UPDATE);
}

static int qcom_pwm_frame_disable(struct qcom_pwm_chip *qpwm, unsigned int channel)
{
	struct qcom_pwm_frames *frame = &qpwm->frames[channel];
	int ret;

	ret = regmap_clear_bits(qpwm->regmap, QCOM_PWM_TOPCTL0, BIT(channel));
	if (ret)
		return ret;

	frame->is_enabled = false;
	qcom_pwm_clks_disable(qpwm);

	return 0;
}

static int qcom_pwm_write_waveform(struct pwm_chip *chip,
				   struct pwm_device *pwm, const void *_wfhw)
{
	struct qcom_pwm_chip *qpwm = qcom_pwm_from_chip(chip);
	struct qcom_pwm_frames *frame = &qpwm->frames[pwm->hwpwm];
	const struct qcom_pwm_waveform *wfhw = _wfhw;
	bool was_enabled = frame->is_enabled;
	int ret;

	if (!wfhw->cycles) {
		if (was_enabled)
			return qcom_pwm_frame_disable(qpwm, pwm->hwpwm);

		return 0;
	}

	/* The period of a frame can only be programmed once. */
	if (frame->freq_set && wfhw->cycles != frame->cycles)
		return -EINVAL;

	/* The clocks are held for as long as the output is enabled. */
	if (!was_enabled) {
		ret = qcom_pwm_clks_enable(qpwm);
		if (ret)
			return ret;
	}

	ret = qcom_pwm_frame_config(qpwm, pwm->hwpwm, wfhw);
	if (ret)
		goto err_clks;

	if (!was_enabled) {
		ret = regmap_set_bits(qpwm->regmap, QCOM_PWM_TOPCTL0, BIT(pwm->hwpwm));
		if (ret)
			goto err_clks;

		frame->is_enabled = true;
	}

	return 0;

err_clks:
	if (!was_enabled)
		qcom_pwm_clks_disable(qpwm);

	return ret;
}

/*
 * Reset the software state and the frame's own registers (the same
 * QCOM_PWM_CTL0/QCOM_PWM_CTL1/QCOM_PWM_CYC_CFG registers qcom_pwm_read_waveform()
 * reads back) to their power-on defaults, and disable an active PWM frame.
 */
static void qcom_pwm_free(struct pwm_chip *chip, struct pwm_device *pwm)
{
	struct qcom_pwm_chip *qpwm = qcom_pwm_from_chip(chip);
	struct qcom_pwm_frames *frame = &qpwm->frames[pwm->hwpwm];
	unsigned int offset = qcom_pwm_frame_offset(pwm->hwpwm);
	struct regmap *regmap = qpwm->regmap;
	int ret;

	if (frame->is_enabled) {
		ret = qcom_pwm_frame_disable(qpwm, pwm->hwpwm);
		if (ret) {
			dev_err(pwmchip_parent(chip),
				"Failed to disable PWM on free\n");
			return;
		}
	}

	ret = qcom_pwm_clks_enable(qpwm);
	if (ret) {
		dev_err(pwmchip_parent(chip),
			"Failed to enable clocks on free\n");
		return;
	}

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_CTL0,
				 QCOM_PWM_CTL0_POLARITY | QCOM_PWM_CTL0_ROLLOVER_CNT, 0);
	if (ret)
		goto out;

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_CTL1, QCOM_PWM_VAL_MASK, 0);
	if (ret)
		goto out;

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_CTL2, QCOM_PWM_VAL_MASK, 0);
	if (ret)
		goto out;

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_CYC_CFG, QCOM_PWM_VAL_MASK, 0);
	if (ret)
		goto out;

	ret = regmap_update_bits(regmap, offset + QCOM_PWM_UPDATE,
				 QCOM_PWM_UPDATE_FRAME_UPDATE,
				 QCOM_PWM_UPDATE_FRAME_UPDATE);
	if (ret)
		goto out;

	frame->freq_set = false;
	frame->cycles = 0;
out:
	qcom_pwm_clks_disable(qpwm);

	if (ret)
		dev_err(pwmchip_parent(chip),
			"Failed to reset PWM registers on free\n");
}

static const struct pwm_ops qcom_pwm_ops = {
	.free = qcom_pwm_free,
	.sizeof_wfhw = sizeof(struct qcom_pwm_waveform),
	.round_waveform_tohw = qcom_pwm_round_waveform_tohw,
	.round_waveform_fromhw = qcom_pwm_round_waveform_fromhw,
	.read_waveform = qcom_pwm_read_waveform,
	.write_waveform = qcom_pwm_write_waveform,
};

static const struct regmap_config qcom_pwm_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.fast_io = true,
};

static int qcom_pwm_parse_dt(struct platform_device *pdev,
			     struct pwm_chip *chip,
			     struct qcom_pwm_chip *qpwm)
{
	struct device *dev = pwmchip_parent(chip);
	unsigned int last_reg = qcom_pwm_frame_offset(QCOM_PWM_NUM_FRAMES - 1) +
				QCOM_PWM_UPDATE;
	struct resource *res;
	void __iomem *base;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < last_reg + sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "Incomplete PWM register range\n");

	base = devm_ioremap_resource(dev, res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	qpwm->regmap = devm_regmap_init_mmio(dev, base, &qcom_pwm_regmap_config);
	if (IS_ERR(qpwm->regmap))
		return dev_err_probe(dev, PTR_ERR(qpwm->regmap),
				"Failed to initialise regmap\n");

	qpwm->ahb = devm_clk_get(dev, "ahb");
	if (IS_ERR(qpwm->ahb))
		return dev_err_probe(dev, PTR_ERR(qpwm->ahb),
				"Failed to get ahb clock\n");

	qpwm->core = devm_clk_get(dev, "core");
	if (IS_ERR(qpwm->core))
		return dev_err_probe(dev, PTR_ERR(qpwm->core),
				"Failed to get core clock\n");

	qpwm->frames = devm_kzalloc_objs(dev, *qpwm->frames, QCOM_PWM_NUM_FRAMES);
	if (!qpwm->frames)
		return -ENOMEM;

	/* The hardware requires all PWM outputs to be disabled at probe. */
	ret = qcom_pwm_clks_enable(qpwm);
	if (ret)
		return ret;

	ret = regmap_update_bits(qpwm->regmap, QCOM_PWM_TOPCTL0,
				 GENMASK(QCOM_PWM_NUM_FRAMES - 1, 0), 0);

	qcom_pwm_clks_disable(qpwm);

	return ret;
}

static const struct of_device_id qcom_pwm_of_match[] = {
	{ .compatible = "qcom,shikra-pwm" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_pwm_of_match);

static int qcom_pwm_probe(struct platform_device *pdev)
{
	struct pwm_chip *chip;
	struct qcom_pwm_chip *qpwm;
	int rc;

	chip = devm_pwmchip_alloc(&pdev->dev, QCOM_PWM_NUM_FRAMES, sizeof(*qpwm));
	if (IS_ERR(chip))
		return PTR_ERR(chip);

	qpwm = qcom_pwm_from_chip(chip);

	chip->ops = &qcom_pwm_ops;

	rc = qcom_pwm_parse_dt(pdev, chip, qpwm);
	if (rc)
		return rc;

	rc = devm_pwmchip_add(&pdev->dev, chip);
	if (rc)
		return rc;

	return 0;
}

static struct platform_driver qcom_pwm_driver = {
	.driver = {
		.name = "qcom-pwm",
		.of_match_table = qcom_pwm_of_match,
	},
	.probe = qcom_pwm_probe,
};

module_platform_driver(qcom_pwm_driver);

MODULE_DESCRIPTION("Qualcomm PWM driver");
MODULE_LICENSE("GPL");
