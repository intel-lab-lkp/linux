// SPDX-License-Identifier: GPL-2.0
/*
 * Driver for Andes ATCPIT100 PWM, used in Andes AE350 platform and QiLai SoC
 *
 * Copyright (C) 2026 Andes Technology Corporation.
 *
 * Limitations:
 * - Only normal polarity is supported. The PARK bit selects the level of a
 *   disabled channel and which phase is counted first after enabling; it
 *   does not invert the output.
 * - When disabling a channel, the current period is not completed and the
 *   output is driven low.
 * - A new setting takes effect once the running high or low phase has
 *   ended; a change of clock source takes effect immediately.
 * - The hardware cannot run a 0% or 100% relative duty cycle; the driver
 *   emulates these by disabling the channel and parking the output at the
 *   constant level. A 0% duty cycle therefore cannot be told apart from a
 *   disabled channel and is read back as disabled.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/regmap.h>
#include <linux/time.h>
#include <linux/types.h>

#define ATCPIT_PWM_CH_ENABLE		0x1C
#define ATCPIT_PWM_CH_ENABLE_PWM(ch)	BIT(3 + (4 * (ch)))
#define ATCPIT_PWM_CH_ENABLE_MASK(ch)	(GENMASK(3, 0) << (4 * (ch)))

#define ATCPIT_PWM_CH_CTRL(ch)		(0x20 + (0x10 * (ch)))
#define ATCPIT_PWM_CH_CTRL_MODE		GENMASK(2, 0)
#define ATCPIT_PWM_CH_CTRL_MODE_PWM	BIT(2)
#define ATCPIT_PWM_CH_CTRL_CLK		BIT(3)
#define ATCPIT_PWM_CH_CTRL_PARK		BIT(4)
#define ATCPIT_PWM_CH_CTRL_MASK		GENMASK(4, 0)

#define ATCPIT_PWM_CH_RELOAD(ch)	(0x24 + (0x10 * (ch)))
#define ATCPIT_PWM_CH_RELOAD_HIGH	GENMASK(31, 16)
#define ATCPIT_PWM_CH_RELOAD_LOW	GENMASK(15, 0)

#define ATCPIT_PWM_CH_COUNTER(ch)	(0x28 + (0x10 * (ch)))

#define ATCPIT_PWM_CH_MAX		4
#define ATCPIT_PWM_CYCLE_MIN		1
#define ATCPIT_PWM_CYCLE_MAX		0x10000
#define ATCPIT_PWM_PERIOD_MAX		\
	(ATCPIT_PWM_CYCLE_MAX + ATCPIT_PWM_CYCLE_MIN)

struct atcpit_pwm {
	struct regmap *regmap;
	struct clk *pclk;
	struct clk *extclk;
	unsigned int pclk_rate;
	unsigned int extclk_rate;
};

static const struct regmap_config atcpit_pwm_regmap_config = {
	.name = "atcpit100_pwm",
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.pad_bits = 0,
	.max_register = ATCPIT_PWM_CH_COUNTER(ATCPIT_PWM_CH_MAX - 1),
	.cache_type = REGCACHE_NONE,
};

static inline struct atcpit_pwm *atcpit_pwm_from_chip(struct pwm_chip *chip)
{
	return pwmchip_get_drvdata(chip);
}

static int atcpit_pwm_enable(struct pwm_chip *chip, unsigned int channel,
			     bool enable)
{
	struct atcpit_pwm *ap = atcpit_pwm_from_chip(chip);

	return regmap_assign_bits(ap->regmap, ATCPIT_PWM_CH_ENABLE,
				  ATCPIT_PWM_CH_ENABLE_PWM(channel), enable);
}

/*
 * A disabled channel drives its output to the PARK level. While running, PARK
 * is set so that each period starts with the high phase; clear it before
 * disabling the channel so the output is then held low. PARK is only sampled
 * while the channel is disabled, so clearing it first does not disturb the
 * running waveform, and the output goes straight from it to low.
 */
static int atcpit_pwm_disable(struct pwm_chip *chip, unsigned int channel)
{
	struct atcpit_pwm *ap = atcpit_pwm_from_chip(chip);
	int ret;

	ret = regmap_clear_bits(ap->regmap, ATCPIT_PWM_CH_CTRL(channel),
				ATCPIT_PWM_CH_CTRL_PARK);
	if (ret)
		return ret;

	return atcpit_pwm_enable(chip, channel, false);
}

/*
 * Convert @ns to cycles of a clock running at @rate, rounded down and capped at
 * @max_cycles. A zero @rate (clock absent or unusable) yields zero cycles.
 */
static u64 atcpit_pwm_ns_to_cycles(unsigned int rate, u64 ns, u64 max_cycles)
{
	return min_t(u64, mul_u64_u64_div_u64(rate, ns, NSEC_PER_SEC),
		     max_cycles);
}

static int atcpit_pwm_config(struct pwm_chip *chip, unsigned int channel,
			     const struct pwm_state *state)
{
	struct atcpit_pwm *ap = atcpit_pwm_from_chip(chip);
	unsigned int ctrl = ATCPIT_PWM_CH_CTRL_MODE_PWM |
			    ATCPIT_PWM_CH_CTRL_PARK;
	unsigned int reload;
	unsigned int cur;
	u64 pclk_period, pclk_duty;
	u64 ext_period, ext_duty;
	u64 pclk_cmp, ext_cmp;
	u64 period_cycles;
	u64 high_cycles;
	u64 duty_cycles;
	u64 low_cycles;
	bool use_pclk = false;
	int ret;

	/*
	 * Reload register for PWM mode:
	 *
	 *		31 : 16    15 : 0
	 *		PWM16_Hi | PWM16_Lo
	 *
	 * Each phase lasts (PWM16_Hi/Lo + 1) cycles, at most
	 * ATCPIT_PWM_CYCLE_MAX. The period is capped at ATCPIT_PWM_PERIOD_MAX
	 * cycles so that every duty cycle fits in both phases.
	 *
	 * Use the clock giving the longest period not above the request, then
	 * the longest duty cycle. An unusable clock yields zero cycles.
	 */
	ext_period = atcpit_pwm_ns_to_cycles(ap->extclk_rate, state->period,
					     ATCPIT_PWM_PERIOD_MAX);
	ext_duty = atcpit_pwm_ns_to_cycles(ap->extclk_rate, state->duty_cycle,
					   ext_period);
	pclk_period = atcpit_pwm_ns_to_cycles(ap->pclk_rate, state->period,
					      ATCPIT_PWM_PERIOD_MAX);
	pclk_duty = atcpit_pwm_ns_to_cycles(ap->pclk_rate, state->duty_cycle,
					    pclk_period);

	if (!ext_period || !pclk_period) {
		use_pclk = !ext_period;
	} else {
		/*
		 * Compare pclk_period / pclk_rate with ext_period / extclk_rate
		 * by cross-multiplying. The cycle counts fit in 17 bits and the
		 * rates are at most NSEC_PER_SEC (30 bits), so the products do
		 * not overflow.
		 */
		pclk_cmp = pclk_period * ap->extclk_rate;
		ext_cmp = ext_period * ap->pclk_rate;
		if (pclk_cmp == ext_cmp) {
			pclk_cmp = pclk_duty * ap->extclk_rate;
			ext_cmp = ext_duty * ap->pclk_rate;
		}
		use_pclk = pclk_cmp > ext_cmp;
	}

	period_cycles = use_pclk ? pclk_period : ext_period;
	duty_cycles = use_pclk ? pclk_duty : ext_duty;

	/*
	 * A single cycle is still usable: the duty cycle can then only be zero
	 * or one cycle, and both are emitted as a constant level below.
	 */
	if (!period_cycles)
		return -EINVAL;

	/*
	 * The channel may have been left running in a timer mode. Its mode
	 * must not be changed while it is working, so stop all of its timers
	 * before it is switched to PWM mode.
	 */
	ret = regmap_read(ap->regmap, ATCPIT_PWM_CH_CTRL(channel), &cur);
	if (ret)
		return ret;

	if ((cur & ATCPIT_PWM_CH_CTRL_MODE) != ATCPIT_PWM_CH_CTRL_MODE_PWM) {
		ret = regmap_clear_bits(ap->regmap, ATCPIT_PWM_CH_ENABLE,
					ATCPIT_PWM_CH_ENABLE_MASK(channel));
		if (ret)
			return ret;
	}

	high_cycles = duty_cycles;
	low_cycles = period_cycles - high_cycles;

	/*
	 * A zero-length phase means a 0% or 100% relative duty cycle, which the
	 * hardware cannot run. A 0% duty cycle is emitted by disabling the
	 * channel, which holds the output low.
	 */
	if (!high_cycles)
		return atcpit_pwm_disable(chip, channel);

	/*
	 * A 100% duty cycle is emitted by leaving the channel disabled with
	 * PARK set, which holds the output high. The period is still written
	 * to the reload register so that .get_state() can report it, recorded
	 * as high + low - 1 cycles: this covers every period from one cycle up
	 * to ATCPIT_PWM_PERIOD_MAX.
	 */
	if (!low_cycles) {
		high_cycles = min_t(u64, period_cycles, ATCPIT_PWM_CYCLE_MAX);
		low_cycles = period_cycles - high_cycles + 1;
	}

	/*
	 * With PARK set, a stopped channel outputs high and an enabled one
	 * counts the high phase first, so every period starts high as required
	 * for normal polarity.
	 */
	ctrl |= use_pclk ? ATCPIT_PWM_CH_CTRL_CLK : 0;
	ret = regmap_update_bits(ap->regmap, ATCPIT_PWM_CH_CTRL(channel),
				 ATCPIT_PWM_CH_CTRL_MASK, ctrl);
	if (ret)
		return ret;

	reload = FIELD_PREP(ATCPIT_PWM_CH_RELOAD_HIGH, high_cycles - 1) |
		 FIELD_PREP(ATCPIT_PWM_CH_RELOAD_LOW, low_cycles - 1);
	ret = regmap_write(ap->regmap, ATCPIT_PWM_CH_RELOAD(channel), reload);
	if (ret)
		return ret;

	return atcpit_pwm_enable(chip, channel, duty_cycles < period_cycles);
}

static int atcpit_pwm_apply(struct pwm_chip *chip, struct pwm_device *pwm,
			    const struct pwm_state *state)
{
	unsigned int channel = pwm->hwpwm;

	if (!state->enabled) {
		if (pwm->state.enabled)
			return atcpit_pwm_disable(chip, channel);

		return 0;
	}

	if (state->polarity != PWM_POLARITY_NORMAL)
		return -EINVAL;

	return atcpit_pwm_config(chip, channel, state);
}

static int atcpit_pwm_get_state(struct pwm_chip *chip, struct pwm_device *pwm,
				struct pwm_state *state)
{
	struct atcpit_pwm *ap = atcpit_pwm_from_chip(chip);
	unsigned int channel = pwm->hwpwm;
	unsigned int clk_rate;
	unsigned int reload;
	unsigned int ctrl;
	u64 period_cycles;
	u64 high_cycles;
	u64 duty_cycles;
	u64 low_cycles;
	int ret;

	ret = regmap_read(ap->regmap, ATCPIT_PWM_CH_CTRL(channel), &ctrl);
	if (ret)
		return ret;

	state->polarity = PWM_POLARITY_NORMAL;

	clk_rate = FIELD_GET(ATCPIT_PWM_CH_CTRL_CLK, ctrl) ? ap->pclk_rate
							  : ap->extclk_rate;
	if ((ctrl & ATCPIT_PWM_CH_CTRL_MODE) != ATCPIT_PWM_CH_CTRL_MODE_PWM ||
	    !clk_rate) {
		/*
		 * A channel not in PWM mode does not emit a PWM waveform, and a
		 * channel whose clock source is unavailable cannot be running;
		 * report both as disabled, which also avoids the division by
		 * zero below.
		 */
		state->enabled = false;
		state->period = 0;
		state->duty_cycle = 0;

		return 0;
	}

	ret = regmap_test_bits(ap->regmap, ATCPIT_PWM_CH_ENABLE,
			       ATCPIT_PWM_CH_ENABLE_PWM(channel));
	if (ret < 0)
		return ret;

	state->enabled = ret;

	ret = regmap_read(ap->regmap, ATCPIT_PWM_CH_RELOAD(channel), &reload);
	if (ret)
		return ret;

	high_cycles = FIELD_GET(ATCPIT_PWM_CH_RELOAD_HIGH, reload) + 1;
	low_cycles = FIELD_GET(ATCPIT_PWM_CH_RELOAD_LOW, reload) + 1;

	period_cycles = high_cycles + low_cycles;

	/*
	 * A stopped channel with PARK set holds the output high: that is how a
	 * 100% duty cycle is emitted, so report it as enabled. Its period is
	 * recorded as high + low - 1 cycles, see atcpit_pwm_config().
	 */
	if (state->enabled) {
		duty_cycles = high_cycles;
	} else if (FIELD_GET(ATCPIT_PWM_CH_CTRL_PARK, ctrl)) {
		period_cycles--;
		duty_cycles = period_cycles;
	} else {
		duty_cycles = 0;
	}
	state->enabled = duty_cycles > 0;

	/*
	 * high_cycles and low_cycles are each at most ATCPIT_PWM_CYCLE_MAX
	 * (0x10000, 17 bits) and NSEC_PER_SEC is below 2^30, so the products
	 * below are safe from 64-bit overflow.
	 */
	state->duty_cycle = DIV_ROUND_UP_ULL(duty_cycles * NSEC_PER_SEC,
					     clk_rate);
	state->period = DIV_ROUND_UP_ULL(period_cycles * NSEC_PER_SEC,
					 clk_rate);

	return 0;
}

static const struct pwm_ops atcpit_pwm_ops = {
	.apply = atcpit_pwm_apply,
	.get_state = atcpit_pwm_get_state,
};

static int atcpit_pwm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct atcpit_pwm *ap;
	struct pwm_chip *chip;
	unsigned long extclk_rate;
	unsigned long pclk_rate;
	void __iomem *reg_base;
	int ret;

	chip = devm_pwmchip_alloc(dev, ATCPIT_PWM_CH_MAX, sizeof(*ap));
	if (IS_ERR(chip))
		return PTR_ERR(chip);

	ap = atcpit_pwm_from_chip(chip);
	reg_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reg_base))
		return dev_err_probe(dev, PTR_ERR(reg_base),
				     "Failed to map I/O space\n");

	ap->pclk = devm_clk_get_enabled(dev, "pclk");
	if (IS_ERR(ap->pclk))
		return dev_err_probe(dev, PTR_ERR(ap->pclk),
				     "Failed to get APB clock\n");

	ret = devm_clk_rate_exclusive_get(dev, ap->pclk);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to lock APB clock rate\n");

	ap->extclk = devm_clk_get_optional_enabled(dev, "extclk");
	if (IS_ERR(ap->extclk))
		return dev_err_probe(dev, PTR_ERR(ap->extclk),
				     "Failed to get external clock\n");

	ret = devm_clk_rate_exclusive_get(dev, ap->extclk);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to lock external clock rate\n");

	/*
	 * If the clock rate is greater than 10^9, there may be an overflow when
	 * calculating the cycles in atcpit_pwm_config()
	 */
	pclk_rate = clk_get_rate(ap->pclk);
	extclk_rate = clk_get_rate(ap->extclk);

	ap->pclk_rate = pclk_rate > NSEC_PER_SEC ? 0 : pclk_rate;
	ap->extclk_rate = extclk_rate > NSEC_PER_SEC ? 0 : extclk_rate;

	if (!ap->pclk_rate && !ap->extclk_rate)
		return dev_err_probe(dev, -EINVAL,
				     "No usable clock: pclk %lu Hz, extclk %lu Hz\n",
				     pclk_rate, extclk_rate);

	ap->regmap = devm_regmap_init_mmio(dev, reg_base,
					   &atcpit_pwm_regmap_config);
	if (IS_ERR(ap->regmap))
		return dev_err_probe(dev, PTR_ERR(ap->regmap),
				     "Failed to initialize regmap\n");

	chip->ops = &atcpit_pwm_ops;
	chip->atomic = true;

	ret = devm_pwmchip_add(dev, chip);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add PWM chip\n");

	return 0;
}

static const struct of_device_id atcpit_pwm_of_match[] = {
	{ .compatible = "andestech,ae350-pwm" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, atcpit_pwm_of_match);

static struct platform_driver atcpit_pwm_driver = {
	.driver = {
		.name = "atcpit100-pwm",
		.of_match_table = atcpit_pwm_of_match,
	},
	.probe = atcpit_pwm_probe,
};
module_platform_driver(atcpit_pwm_driver);

MODULE_AUTHOR("Ben Zong-You Xie <ben717@andestech.com>");
MODULE_AUTHOR("CL Wang <cl634@andestech.com>");
MODULE_DESCRIPTION("Andes ATCPIT100 PWM driver");
MODULE_LICENSE("GPL");
