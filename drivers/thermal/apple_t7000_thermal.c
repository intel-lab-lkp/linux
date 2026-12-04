// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple T7000 (A8) on-die temperature sensors.
 *
 * Copyright (C) 2026 Jeroen Trappers <jeroen.trappers@gmail.com>
 *
 * Adapted from the out-of-tree Apple S8003 (A9) temperature sensor driver
 * by Berkay Kösebay (GPL-2.0), which drives the same block.
 *
 * The blocks are the ones iOS drives with its AppleT700XTempSensor class;
 * the per-sensor register offsets are the "sensor-offset-*" properties of
 * the tempsensor0..4 nodes in the iPhone 6 device tree: tempsensor0..1 in the
 * power manager (PMGR) page, tempsensor2..4 in the CPU complex (TCC) page.
 * The hardware converts with the calibration the boot chain programs: this
 * driver never writes the trims, CTL1/CTL2, the alarm registers or the
 * SoCHOT thresholds, and never sets a sensor's enable bit (a sensor the boot
 * chain left disabled is skipped). Only 32-bit accesses are made.
 *
 * Each sensor accumulates samples between a "start" (CTL0 set, bit 3) and a
 * "freeze" (CTL0 clear, bit 3). A read freezes the accumulator, reads the
 * result word (bit 31 valid, signed Q6 degrees Celsius in the low bits) and
 * the sample count, and starts the next interval, as iOS's timer callback
 * does.
 */

#include <linux/array_size.h>
#include <asm/barrier.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

#include "thermal_hwmon.h"

#define T7000_CTL0_ENABLE	BIT(0)
#define T7000_CTL0_ACCUMULATE	BIT(3)
#define T7000_BK_VALID		BIT(31)
/*
 * Every sample restarts the accumulator, and the thermal core, sysfs and
 * hwmon may all read a zone: an accumulation interval is never cut shorter
 * than this, so each sample averages over a useful window (about 400
 * samples a second); readers within it get the last sample.
 */
#define T7000_MIN_INTERVAL_MS	100
/* Without a valid sample for this long, the sensor is reported broken. */
#define T7000_STALE_MS		5000

/**
 * struct t7000_sensor_desc - one sensor channel
 * @ctl_set: CTL0 set register
 * @ctl_clear: CTL0 clear register
 * @bk: result register
 * @count: accumulated sample count
 */
struct t7000_sensor_desc {
	u16 ctl_set;
	u16 ctl_clear;
	u16 bk;
	u16 count;
};

/**
 * struct t7000_block - one sensor block (register page)
 * @sensors: its sensors, by the binding's sensor index
 * @num_sensors: number of sensors
 * @sign_bit: sign bit of the Q6 value (14 for sensor-accuracy 2, else 15)
 */
struct t7000_block {
	const struct t7000_sensor_desc *sensors;
	unsigned int num_sensors;
	u8 sign_bit;
};

static const struct t7000_sensor_desc t7000_pmgr_sensors[] = {
	{ .ctl_set = 0x000, .ctl_clear = 0x004, .bk = 0x018, .count = 0x024 },
	{ .ctl_set = 0x044, .ctl_clear = 0x048, .bk = 0x05c, .count = 0x068 },
};

static const struct t7000_sensor_desc t7000_tcc_sensors[] = {
	{ .ctl_set = 0x000, .ctl_clear = 0x408, .bk = 0x020, .count = 0x038 },
	{ .ctl_set = 0x040, .ctl_clear = 0x438, .bk = 0x060, .count = 0x078 },
	{ .ctl_set = 0x200, .ctl_clear = 0x468, .bk = 0x220, .count = 0x238 },
};

static const struct t7000_block t7000_pmgr = {
	.sensors = t7000_pmgr_sensors,
	.num_sensors = ARRAY_SIZE(t7000_pmgr_sensors),
	.sign_bit = 14,
};

static const struct t7000_block t7000_tcc = {
	.sensors = t7000_tcc_sensors,
	.num_sensors = ARRAY_SIZE(t7000_tcc_sensors),
	.sign_bit = 15,
};

/**
 * struct t7000_sensor - one registered sensor
 * @base: its block's register page
 * @desc: its registers
 * @sign_bit: sign bit of its Q6 value
 * @started: whether this driver started its accumulation
 * @restarted: jiffies of the last start of an accumulation interval
 * @sampled: jiffies of the last valid sample (of the start before the first)
 * @temp: the last valid sample, millidegrees Celsius
 * @valid: whether @temp holds a sample
 *
 * The thermal core serializes the get_temp() calls of a zone.
 */
struct t7000_sensor {
	void __iomem *base;
	const struct t7000_sensor_desc *desc;
	u8 sign_bit;
	bool started;
	unsigned long restarted;
	unsigned long sampled;
	int temp;
	bool valid;
};

/* Start an accumulation interval. */
static void t7000_start(struct t7000_sensor *s)
{
	writel(T7000_CTL0_ACCUMULATE, s->base + s->desc->ctl_set);
	s->restarted = jiffies;
}

static int t7000_sample(struct t7000_sensor *s)
{
	const struct t7000_sensor_desc *d = s->desc;
	u32 bk, count;
	int temp;

	/* Disabled since probe: report it, and do not start it again. */
	if (!(readl(s->base + d->ctl_set) & T7000_CTL0_ENABLE))
		return -ENODEV;

	writel(T7000_CTL0_ACCUMULATE, s->base + d->ctl_clear);
	bk = readl(s->base + d->bk);
	count = readl(s->base + d->count);
	t7000_start(s);

	if (!(bk & T7000_BK_VALID) || !count)
		return -EAGAIN;

	temp = DIV_ROUND_CLOSEST(sign_extend32(bk, s->sign_bit) * 1000, 64);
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
	int ret = -EAGAIN;

	/*
	 * The zone may be read before the sensor is started; the acquire pairs
	 * with the release in probe, so @restarted and @sampled are seen once @started is.
	 */
	if (!smp_load_acquire(&s->started))
		return -EAGAIN;

	if (time_after_eq(jiffies, s->restarted + msecs_to_jiffies(T7000_MIN_INTERVAL_MS))) {
		ret = t7000_sample(s);
		if (ret == -ENODEV)
			return ret;
	}
	if (!ret) {
		*temp = s->temp;
		return 0;
	}

	/*
	 * No new sample (too early, an interval without one, or a glitch).
	 * @sampled is the last valid sample, or the start if there was none:
	 * the sensor reads broken until it delivers again.
	 */
	if (time_after(jiffies, s->sampled + msecs_to_jiffies(T7000_STALE_MS)))
		return -EIO;
	if (!s->valid)
		return -EAGAIN;
	*temp = s->temp;
	return 0;
}

static const struct thermal_zone_device_ops t7000_thermal_ops = {
	.get_temp = t7000_get_temp,
};

/* On unbind, stop what this driver started: the sensor is left as the boot chain left it. */
static void t7000_sensor_stop(void *data)
{
	struct t7000_sensor *s = data;

	if (s->started)
		writel(T7000_CTL0_ACCUMULATE, s->base + s->desc->ctl_clear);
}

static int t7000_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct t7000_block *block;
	void __iomem *base;
	unsigned int i;
	int ret;

	block = of_device_get_match_data(dev);
	if (!block)
		return -EINVAL;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	for (i = 0; i < block->num_sensors; i++) {
		const struct t7000_sensor_desc *d = &block->sensors[i];
		struct thermal_zone_device *tz;
		struct t7000_sensor *s;

		if (!(readl(base + d->ctl_set) & T7000_CTL0_ENABLE)) {
			dev_dbg(dev, "sensor %u not enabled by the boot chain\n", i);
			continue;
		}

		s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
		if (!s)
			return -ENOMEM;
		s->base = base;
		s->desc = d;
		s->sign_bit = block->sign_bit;

		/* Added before the zone, so that unbind stops the sensor after the zone is gone. */
		ret = devm_add_action_or_reset(dev, t7000_sensor_stop, s);
		if (ret)
			return ret;

		tz = devm_thermal_of_zone_register(dev, i, s, &t7000_thermal_ops);
		if (IS_ERR(tz)) {
			/* No zone uses this sensor: leave it untouched. */
			if (PTR_ERR(tz) == -ENODEV) {
				devm_remove_action(dev, t7000_sensor_stop, s);
				devm_kfree(dev, s);
				continue;
			}
			return dev_err_probe(dev, PTR_ERR(tz),
					     "failed to register sensor %u\n", i);
		}

		/* Start accumulating, as iOS does; the zone's first reads see no sample yet. */
		t7000_start(s);
		s->sampled = s->restarted;
		/* Publishes @restarted and @sampled to t7000_get_temp(). */
		smp_store_release(&s->started, true);

		ret = devm_thermal_add_hwmon_sysfs(dev, tz);
		if (ret)
			dev_warn(dev, "failed to add hwmon for sensor %u: %d\n",
				 i, ret);
	}

	return 0;
}

static const struct of_device_id t7000_thermal_of_match[] = {
	{ .compatible = "apple,t7000-pmgr-thermal", .data = &t7000_pmgr },
	{ .compatible = "apple,t7000-tcc-thermal", .data = &t7000_tcc },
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
