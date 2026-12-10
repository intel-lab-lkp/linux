// SPDX-License-Identifier: GPL-2.0-only
/*
 * StarFive JHB100 heartbeat LED controller driver
 *
 * The hardware can only blink. A brightness of 1 runs the heartbeat and 0
 * stops it, so triggers that switch the LED on and off, such as
 * "heartbeat" or "netdev", do not give the expected result. Use the
 * "timer" trigger, or no trigger, with this LED.
 *
 * Copyright (C) 2025 StarFive Technology Co., Ltd.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/leds.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/reset.h>
#include <linux/spinlock.h>
#include <linux/time64.h>
#include <linux/types.h>

#define HEARTBEAT_SYSCFG0			0x0
#define HEARTBEAT_SYSCFG0_ENABLE		BIT(0)
#define HEARTBEAT_SYSCFG0_PULSE_DURATION_MASK	GENMASK(20, 1)
#define HEARTBEAT_SYSCFG0_PULSE_DURATION_MAX \
	FIELD_MAX(HEARTBEAT_SYSCFG0_PULSE_DURATION_MASK)
#define HEARTBEAT_SYSCFG1			0x4
#define HEARTBEAT_SYSCFG1_NORMAL_PERIOD_MASK	GENMASK(19, 0)
#define HEARTBEAT_SYSCFG1_NORMAL_PERIOD_MAX \
	FIELD_MAX(HEARTBEAT_SYSCFG1_NORMAL_PERIOD_MASK)
#define HEARTBEAT_SYSCFG2			0x8

/*
 * Timing model, with "rate" being the heartbeat clock rate in Hz and
 * PULSE_DURATION / NORMAL_PERIOD the register fields:
 *
 *   on time [ms] = 40 + PULSE_DURATION * 16 * 1000 / rate
 *   period  [ms] = 80 + NORMAL_PERIOD  * 32 * 1000 / rate
 *
 * The normal period is only used while the hardware sees bus activity from
 * the CPUs. Without activity it uses the abnormal period in SYSCFG2 (base
 * 1280 ms, divider 512) instead, which this driver does not touch.
 */
#define HEARTBEAT_PULSE_DURATION_BASE_MS	40UL
#define HEARTBEAT_PULSE_DURATION_CLK_DIV	16
#define HEARTBEAT_NORMAL_PERIOD_BASE_MS		80UL
#define HEARTBEAT_NORMAL_PERIOD_CLK_DIV		32

/* Used for an unspecified blink request and as the probe-time timing */
#define HEARTBEAT_DEFAULT_ON_MS			500
#define HEARTBEAT_DEFAULT_OFF_MS		500

struct jhb100_led_cnt {
	u32 pulse_duration;
	u32 normal_period;
};

struct jhb100_led {
	void __iomem		*base;
	unsigned long		rate;
	spinlock_t		lock;	/* protects cnt and the registers */
	struct jhb100_led_cnt	cnt;	/* last applied timing */
	struct led_classdev	cdev;
};

static struct jhb100_led *to_jhb100_led(struct led_classdev *cdev)
{
	return container_of(cdev, struct jhb100_led, cdev);
}

/* Longest time in ms that @base plus @max counts of a /@div counter give */
static u64 jhb100_led_max_ms(const struct jhb100_led *led, u64 base, u32 max,
			     u32 div)
{
	return base + div64_ul((u64)max * div * MSEC_PER_SEC, led->rate);
}

/* @ms must be within [@base, jhb100_led_max_ms()] */
static u32 jhb100_led_ms_to_cnt(const struct jhb100_led *led, u64 ms, u64 base,
				u32 div)
{
	return div_u64((ms - base) * led->rate, div * MSEC_PER_SEC);
}

/*
 * Convert a non-zero on/off request in ms into counter values. The request is
 * clamped to what the hardware can do and the result is written back.
 */
static void jhb100_led_calc(const struct jhb100_led *led,
			    unsigned long *on, unsigned long *off,
			    struct jhb100_led_cnt *cnt)
{
	u64 max_on, max_period, on_ms, off_ms, period_ms;

	max_on = jhb100_led_max_ms(led, HEARTBEAT_PULSE_DURATION_BASE_MS,
				   HEARTBEAT_SYSCFG0_PULSE_DURATION_MAX,
				   HEARTBEAT_PULSE_DURATION_CLK_DIV);
	max_period = jhb100_led_max_ms(led, HEARTBEAT_NORMAL_PERIOD_BASE_MS,
				       HEARTBEAT_SYSCFG1_NORMAL_PERIOD_MAX,
				       HEARTBEAT_NORMAL_PERIOD_CLK_DIV);

	/*
	 * max_period is always larger than max_on, so the room left for the
	 * off time cannot underflow, and on_ms + off_ms cannot wrap.
	 */
	on_ms = clamp(*on, HEARTBEAT_PULSE_DURATION_BASE_MS, max_on);
	off_ms = min(*off, max_period - on_ms);
	period_ms = max(on_ms + off_ms, HEARTBEAT_NORMAL_PERIOD_BASE_MS);

	cnt->pulse_duration =
		jhb100_led_ms_to_cnt(led, on_ms,
				     HEARTBEAT_PULSE_DURATION_BASE_MS,
				     HEARTBEAT_PULSE_DURATION_CLK_DIV);
	cnt->normal_period =
		jhb100_led_ms_to_cnt(led, period_ms,
				     HEARTBEAT_NORMAL_PERIOD_BASE_MS,
				     HEARTBEAT_NORMAL_PERIOD_CLK_DIV);

	*on = on_ms;
	*off = period_ms - on_ms;
}

/* Apply @cnt (or the last applied timing if NULL) and start/stop the LED */
static void jhb100_led_control(struct jhb100_led *led,
			       const struct jhb100_led_cnt *cnt, bool enable)
{
	unsigned long flags;
	u32 ctrl;

	spin_lock_irqsave(&led->lock, flags);

	if (cnt)
		led->cnt = *cnt;

	ctrl = FIELD_PREP(HEARTBEAT_SYSCFG0_PULSE_DURATION_MASK,
			  led->cnt.pulse_duration);

	if (enable)
		ctrl |= HEARTBEAT_SYSCFG0_ENABLE;

	/* Program the period before (re)enabling with the new pulse width */
	writel(FIELD_PREP(HEARTBEAT_SYSCFG1_NORMAL_PERIOD_MASK,
			  led->cnt.normal_period),
	       led->base + HEARTBEAT_SYSCFG1);
	writel(ctrl, led->base + HEARTBEAT_SYSCFG0);

	spin_unlock_irqrestore(&led->lock, flags);
}

static int jhb100_led_blink_set(struct led_classdev *cdev,
				unsigned long *delay_on,
				unsigned long *delay_off)
{
	struct jhb100_led *led = to_jhb100_led(cdev);
	struct jhb100_led_cnt cnt;

	if (!*delay_on && !*delay_off) {
		*delay_on = HEARTBEAT_DEFAULT_ON_MS;
		*delay_off = HEARTBEAT_DEFAULT_OFF_MS;
	}

	/*
	 * The LED core falls back to a plain brightness on error: 0 for
	 * "never on", which stops the heartbeat, and 1 for "never off",
	 * which runs it with the last applied timing, as the hardware
	 * cannot hold the LED permanently on.
	 */
	if (!*delay_on || !*delay_off)
		return -EINVAL;

	jhb100_led_calc(led, delay_on, delay_off, &cnt);
	jhb100_led_control(led, &cnt, true);

	return 0;
}

static enum led_brightness jhb100_led_brightness_get(struct led_classdev *cdev)
{
	struct jhb100_led *led = to_jhb100_led(cdev);

	return !!(readl(led->base + HEARTBEAT_SYSCFG0) &
		  HEARTBEAT_SYSCFG0_ENABLE);
}

/*
 * The hardware can only blink: brightness = 1 runs the heartbeat with the
 * last applied timing, brightness = 0 stops it.
 */
static void jhb100_led_brightness_set(struct led_classdev *cdev,
				      enum led_brightness value)
{
	jhb100_led_control(to_jhb100_led(cdev), NULL, value);
}

static int jhb100_led_probe(struct platform_device *pdev)
{
	unsigned long def_on = HEARTBEAT_DEFAULT_ON_MS;
	unsigned long def_off = HEARTBEAT_DEFAULT_OFF_MS;
	struct device *dev = &pdev->dev;
	struct led_init_data init_data = { .fwnode = dev_fwnode(dev) };
	struct reset_control *rst;
	struct jhb100_led *led;
	struct clk *clk;
	u32 ctrl;
	int ret;

	led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(led->base))
		return PTR_ERR(led->base);

	spin_lock_init(&led->lock);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "Failed to get clock\n");

	rst = devm_reset_control_get_exclusive_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "Failed to get reset\n");

	/* The programmed timings are only valid for the current clock rate */
	ret = devm_clk_rate_exclusive_get(dev, clk);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to lock clock rate\n");

	led->rate = clk_get_rate(clk);
	if (!led->rate)
		return dev_err_probe(dev, -EINVAL, "Invalid clock rate\n");

	jhb100_led_calc(led, &def_on, &def_off, &led->cnt);

	led->cdev.max_brightness = 1;
	led->cdev.brightness_get = jhb100_led_brightness_get;
	led->cdev.brightness_set = jhb100_led_brightness_set;
	led->cdev.blink_set = jhb100_led_blink_set;

	switch (led_init_default_state_get(init_data.fwnode)) {
	case LEDS_DEFSTATE_ON:
		jhb100_led_brightness_set(&led->cdev, 1);
		break;
	case LEDS_DEFSTATE_KEEP:
		/* Keep the timing of a heartbeat that is already running */
		ctrl = readl(led->base + HEARTBEAT_SYSCFG0);
		if (ctrl & HEARTBEAT_SYSCFG0_ENABLE) {
			led->cnt.pulse_duration =
				FIELD_GET(HEARTBEAT_SYSCFG0_PULSE_DURATION_MASK,
					  ctrl);
			led->cnt.normal_period =
				FIELD_GET(HEARTBEAT_SYSCFG1_NORMAL_PERIOD_MASK,
					  readl(led->base + HEARTBEAT_SYSCFG1));
		}
		break;
	default:
		jhb100_led_brightness_set(&led->cdev, 0);
		break;
	}

	ret = devm_led_classdev_register_ext(dev, &led->cdev, &init_data);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register LED\n");

	return 0;
}

static const struct of_device_id jhb100_led_dt_ids[] = {
	{ .compatible = "starfive,jhb100-leds" },
	{ }
};
MODULE_DEVICE_TABLE(of, jhb100_led_dt_ids);

static struct platform_driver jhb100_led_driver = {
	.driver = {
		.name = "jhb100-leds",
		.of_match_table = jhb100_led_dt_ids,
	},
	.probe = jhb100_led_probe,
};
module_platform_driver(jhb100_led_driver);

MODULE_AUTHOR("Lianfeng Ouyang <lianfeng.ouyang@starfivetech.com>");
MODULE_DESCRIPTION("StarFive JHB100 heartbeat LED driver");
MODULE_LICENSE("GPL");
