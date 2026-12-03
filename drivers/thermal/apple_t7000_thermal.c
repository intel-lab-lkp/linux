// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple T7000 (A8) on-die temperature sensors.
 *
 * Copyright (C) 2026 Jeroen Trappers <jeroen.trappers@gmail.com>
 *
 * Adapted from the out-of-tree Apple S8003 (A9) temperature sensor driver
 * by Berkay Kösebay (GPL-2.0), which drives the same block.
 *
 * The block is the one iOS drives with its AppleT700XTempSensor class; the
 * per-sensor register offsets are the "sensor-offset-*" properties of the
 * tempsensor0..4 nodes in the iPhone 6 device tree. The hardware converts
 * with the calibration the boot chain programs: this driver never writes the
 * trims, CTL1/CTL2, the alarm registers or the SoCHOT thresholds, and never
 * sets a sensor's enable bit (a sensor the boot chain left disabled is
 * skipped). Only 32-bit accesses are made.
 *
 * Each sensor accumulates samples between a "start" (CTL0 set, bit 3) and a
 * "freeze" (CTL0 clear, bit 3). A read freezes the accumulator, reads the
 * result word (bit 31 valid, signed Q6 degrees Celsius in the low bits) and
 * the sample count, and starts the next interval, as iOS's timer callback
 * does.
 */

#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

#include "thermal_hwmon.h"

#define T7000_CTL0_ENABLE	BIT(0)
#define T7000_CTL0_ACCUMULATE	BIT(3)
#define T7000_BK_VALID		BIT(31)
/*
 * Every read restarts the accumulator, and the thermal core, sysfs and hwmon
 * may all read a zone: readers within this interval get the last sample, so
 * each one still averages over a useful window (about 400 samples a second).
 */
#define T7000_MIN_INTERVAL_MS	100

enum t7000_page {
	T7000_PAGE_SOC,		/* power manager sensors */
	T7000_PAGE_TCC,		/* CPU complex sensors */
	T7000_PAGES,
};

/**
 * struct t7000_sensor_desc - one sensor channel
 * @page: register page
 * @ctl_set: CTL0 set register
 * @ctl_clear: CTL0 clear register
 * @bk: result register
 * @count: accumulated sample count
 * @sign_bit: sign bit of the Q6 value (14 for sensor-accuracy 2, else 15)
 */
struct t7000_sensor_desc {
	enum t7000_page page;
	u16 ctl_set;
	u16 ctl_clear;
	u16 bk;
	u16 count;
	u8 sign_bit;
};

/* Sensor IDs are the device tree's tempsensor indices (see the binding). */
static const struct t7000_sensor_desc t7000_sensors[] = {
	[0] = { .page = T7000_PAGE_SOC, .ctl_set = 0x000, .ctl_clear = 0x004,
		.bk = 0x018, .count = 0x024, .sign_bit = 14 },
	[1] = { .page = T7000_PAGE_SOC, .ctl_set = 0x044, .ctl_clear = 0x048,
		.bk = 0x05c, .count = 0x068, .sign_bit = 14 },
	[2] = { .page = T7000_PAGE_TCC, .ctl_set = 0x000, .ctl_clear = 0x408,
		.bk = 0x020, .count = 0x038, .sign_bit = 15 },
	[3] = { .page = T7000_PAGE_TCC, .ctl_set = 0x040, .ctl_clear = 0x438,
		.bk = 0x060, .count = 0x078, .sign_bit = 15 },
	[4] = { .page = T7000_PAGE_TCC, .ctl_set = 0x200, .ctl_clear = 0x468,
		.bk = 0x220, .count = 0x238, .sign_bit = 15 },
};

/**
 * struct t7000_sensor - one registered sensor
 * @base: its register page
 * @desc: its registers
 * @sampled: jiffies of the last valid sample
 * @temp: the last valid sample, millidegrees Celsius
 * @valid: whether @temp holds a sample
 *
 * The thermal core serializes the get_temp() calls of a zone.
 */
struct t7000_sensor {
	void __iomem *base;
	const struct t7000_sensor_desc *desc;
	unsigned long sampled;
	int temp;
	bool valid;
};

static int t7000_sample(struct t7000_sensor *s)
{
	const struct t7000_sensor_desc *d = s->desc;
	u32 ctl, bk, count;
	int temp;

	writel(T7000_CTL0_ACCUMULATE, s->base + d->ctl_clear);
	ctl = readl(s->base + d->ctl_set);
	bk = readl(s->base + d->bk);
	count = readl(s->base + d->count);
	writel(T7000_CTL0_ACCUMULATE, s->base + d->ctl_set);

	if (!(ctl & T7000_CTL0_ENABLE) || !(bk & T7000_BK_VALID) || !count)
		return -EAGAIN;

	temp = DIV_ROUND_CLOSEST(sign_extend32(bk, d->sign_bit) * 1000, 64);
	/* An impossible code is a glitch; iOS substitutes 30 C instead. */
	if (temp < -40000 || temp > 150000)
		return -EAGAIN;

	s->temp = temp;
	s->sampled = jiffies;
	s->valid = true;
	return 0;
}

static int t7000_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct t7000_sensor *s = thermal_zone_device_priv(tz);
	int ret = 0;

	if (!s->valid ||
	    time_after_eq(jiffies, s->sampled + msecs_to_jiffies(T7000_MIN_INTERVAL_MS)))
		ret = t7000_sample(s);
	/* No new sample (an interval without one, or a glitch): keep the last one. */
	if (ret == -EAGAIN && s->valid)
		ret = 0;
	if (!ret)
		*temp = s->temp;

	return ret;
}

static const struct thermal_zone_device_ops t7000_thermal_ops = {
	.get_temp = t7000_get_temp,
};

/* On unbind, stop accumulating: the sensor is left as the boot chain left it. */
static void t7000_sensor_stop(void *data)
{
	struct t7000_sensor *s = data;

	writel(T7000_CTL0_ACCUMULATE, s->base + s->desc->ctl_clear);
}

static int t7000_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void __iomem *page[T7000_PAGES] = { };
	struct resource *res;
	unsigned int i;
	int ret;

	page[T7000_PAGE_SOC] = devm_platform_ioremap_resource_byname(pdev, "soc");
	if (IS_ERR(page[T7000_PAGE_SOC]))
		return PTR_ERR(page[T7000_PAGE_SOC]);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "tcc");
	if (res) {
		page[T7000_PAGE_TCC] = devm_ioremap_resource(dev, res);
		if (IS_ERR(page[T7000_PAGE_TCC]))
			return PTR_ERR(page[T7000_PAGE_TCC]);
	}

	for (i = 0; i < ARRAY_SIZE(t7000_sensors); i++) {
		const struct t7000_sensor_desc *d = &t7000_sensors[i];
		struct thermal_zone_device *tz;
		struct t7000_sensor *s;

		if (!page[d->page])
			continue;
		if (!(readl(page[d->page] + d->ctl_set) & T7000_CTL0_ENABLE)) {
			dev_dbg(dev, "sensor %u not enabled by the boot chain\n", i);
			continue;
		}

		s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
		if (!s)
			return -ENOMEM;
		s->base = page[d->page];
		s->desc = d;

		/* Start accumulating, as iOS does, before the zone's first read. */
		writel(T7000_CTL0_ACCUMULATE, s->base + d->ctl_set);
		ret = devm_add_action_or_reset(dev, t7000_sensor_stop, s);
		if (ret)
			return ret;

		tz = devm_thermal_of_zone_register(dev, i, s, &t7000_thermal_ops);
		if (IS_ERR(tz)) {
			/* No zone uses this sensor: leave it alone. */
			if (PTR_ERR(tz) == -ENODEV) {
				devm_release_action(dev, t7000_sensor_stop, s);
				continue;
			}
			return dev_err_probe(dev, PTR_ERR(tz),
					     "failed to register sensor %u\n", i);
		}

		ret = devm_thermal_add_hwmon_sysfs(dev, tz);
		if (ret)
			dev_warn(dev, "failed to add hwmon for sensor %u: %d\n",
				 i, ret);
	}

	return 0;
}

static const struct of_device_id t7000_thermal_of_match[] = {
	{ .compatible = "apple,t7000-thermal" },
	{ }
};
MODULE_DEVICE_TABLE(of, t7000_thermal_of_match);

static struct platform_driver t7000_thermal_driver = {
	.probe = t7000_thermal_probe,
	.driver = {
		.name = "apple-t7000-thermal",
		.of_match_table = t7000_thermal_of_match,
	},
};
module_platform_driver(t7000_thermal_driver);

MODULE_AUTHOR("Jeroen Trappers <jeroen.trappers@gmail.com>");
MODULE_DESCRIPTION("Apple T7000 on-die temperature sensors");
MODULE_LICENSE("GPL");
