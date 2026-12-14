// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fan monitoring and full-speed control for the Bitland embedded controller
 * of the Lenovo ThinkBook 16p Gen 2
 *
 * Binds to the auxiliary device created by the bitland-ec platform driver,
 * which only creates it on the machine and EC firmware analysed.
 *
 * EC RAM:
 *   0x8830-31 / 0x8832-33  fan 1 / fan 2 speed in RPM, big-endian. The
 *                          firmware clamps the reading at 4000.
 *   0x883E / 0x883F        fan 1 / fan 2 duty override. 0 selects the EC
 *                          fan curve; any other value makes the EC drive
 *                          the PWM at min(value, cycle).
 *   0x1805 / 0x1804        fan 1 / fan 2 PWM duty, 0x1841 PWM cycle.
 *
 * Only full speed (0xFF) or the EC curve (0x00) is ever written to the
 * overrides. A lower manual duty is deliberately not supported: once an
 * override is set the EC firmware has no thermal fallback, and only sleep
 * or power-off clears it.
 */

#include <linux/array_size.h>
#include <linux/auxiliary_bus.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/hwmon.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_data/x86/bitland-ec.h>
#include <linux/pm.h>
#include <linux/types.h>

#define BITLAND_EC_FAN_OVERRIDE_FULL	0xFF
#define BITLAND_EC_FAN_OVERRIDE_AUTO	0x00
#define BITLAND_EC_PWM_ENABLE_FULL	0
#define BITLAND_EC_PWM_ENABLE_AUTO	2
#define BITLAND_EC_PWM_CYCLE		0x1841

static const u16 bitland_ec_fan_rpm[] = { 0x8830, 0x8832 };
static const u16 bitland_ec_fan_override[] = { 0x883E, 0x883F };
static const u16 bitland_ec_fan_duty[] = { 0x1805, 0x1804 };

struct bitland_ec_hwmon {
	struct device *hwmon;
	bool shutdown;		/* set under the hwmon lock; no more fan writes */
};

static int bitland_ec_set_fan_override(int channel, u8 val)
{
	u16 addr = bitland_ec_fan_override[channel];
	u8 back;
	int ret;

	ret = bitland_ec_write(addr, val);
	if (ret)
		return ret;

	ret = bitland_ec_read(addr, &back);
	if (ret)
		return ret;

	return back == val ? 0 : -EIO;
}

/* The EC updates the two bytes separately; re-read until the high byte is stable. */
static int bitland_ec_read_rpm(int channel, long *val)
{
	u16 addr = bitland_ec_fan_rpm[channel];
	unsigned int tries = 3;
	u8 hi, lo, hi2;
	int ret;

	do {
		ret = bitland_ec_read(addr, &hi);
		if (ret)
			return ret;
		ret = bitland_ec_read(addr + 1, &lo);
		if (ret)
			return ret;
		ret = bitland_ec_read(addr, &hi2);
		if (ret)
			return ret;
	} while (hi != hi2 && --tries);

	if (hi != hi2)
		return -EIO;

	*val = (hi2 << 8) | lo;
	return 0;
}

/* Current PWM duty scaled to the hwmon 0-255 range. */
static int bitland_ec_read_pwm(int channel, long *val)
{
	u8 duty, cycle;
	int ret;

	ret = bitland_ec_read(bitland_ec_fan_duty[channel], &duty);
	if (ret)
		return ret;
	ret = bitland_ec_read(BITLAND_EC_PWM_CYCLE, &cycle);
	if (ret)
		return ret;

	*val = cycle ? min(255, duty * 255 / cycle) : 0;
	return 0;
}

static umode_t bitland_ec_hwmon_is_visible(const void *drvdata,
					   enum hwmon_sensor_types type,
					   u32 attr, int channel)
{
	switch (type) {
	case hwmon_fan:
		return attr == hwmon_fan_input ? 0444 : 0;
	case hwmon_pwm:
		if (attr == hwmon_pwm_input)
			return 0444;
		if (attr == hwmon_pwm_enable)
			return 0644;
		return 0;
	default:
		return 0;
	}
}

static int bitland_ec_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
				 u32 attr, int channel, long *val)
{
	u8 override;
	int ret;

	switch (type) {
	case hwmon_fan:
		if (attr == hwmon_fan_input)
			return bitland_ec_read_rpm(channel, val);
		break;
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			return bitland_ec_read_pwm(channel, val);
		case hwmon_pwm_enable:
			/* Report the EC state: resume clears the override. */
			ret = bitland_ec_read(bitland_ec_fan_override[channel], &override);
			if (ret)
				return ret;
			*val = override ? BITLAND_EC_PWM_ENABLE_FULL : BITLAND_EC_PWM_ENABLE_AUTO;
			return 0;
		default:
			break;
		}
		break;
	default:
		break;
	}

	return -EOPNOTSUPP;
}

static int bitland_ec_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
				  u32 attr, int channel, long val)
{
	struct bitland_ec_hwmon *data = dev_get_drvdata(dev);

	if (type != hwmon_pwm || attr != hwmon_pwm_enable)
		return -EOPNOTSUPP;

	/* The hwmon core holds the hwmon lock, which shutdown also takes. */
	if (data->shutdown)
		return -ESHUTDOWN;

	switch (val) {
	case BITLAND_EC_PWM_ENABLE_FULL:
		return bitland_ec_set_fan_override(channel, BITLAND_EC_FAN_OVERRIDE_FULL);
	case BITLAND_EC_PWM_ENABLE_AUTO:
		return bitland_ec_set_fan_override(channel, BITLAND_EC_FAN_OVERRIDE_AUTO);
	default:
		return -EINVAL;
	}
}

static const struct hwmon_ops bitland_ec_hwmon_ops = {
	.is_visible = bitland_ec_hwmon_is_visible,
	.read = bitland_ec_hwmon_read,
	.write = bitland_ec_hwmon_write,
};

static const struct hwmon_channel_info *const bitland_ec_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL
};

static const struct hwmon_chip_info bitland_ec_chip_info = {
	.ops = &bitland_ec_hwmon_ops,
	.info = bitland_ec_hwmon_info,
};

static void bitland_ec_fans_auto(struct device *dev)
{
	unsigned int ch;

	for (ch = 0; ch < ARRAY_SIZE(bitland_ec_fan_override); ch++)
		if (bitland_ec_set_fan_override(ch, BITLAND_EC_FAN_OVERRIDE_AUTO))
			dev_warn(dev, "fan %u left at full speed\n", ch + 1);
}

static void bitland_ec_fans_auto_action(void *dev)
{
	bitland_ec_fans_auto(dev);
}

static int bitland_ec_hwmon_probe(struct auxiliary_device *auxdev,
				  const struct auxiliary_device_id *id)
{
	struct device *dev = &auxdev->dev;
	struct bitland_ec_hwmon *data;
	int ret;

	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	/* Registered first so it runs after the hwmon device is gone. */
	ret = devm_add_action_or_reset(dev, bitland_ec_fans_auto_action, dev);
	if (ret)
		return ret;

	data->hwmon = devm_hwmon_device_register_with_info(dev, "bitland_ec", data,
							   &bitland_ec_chip_info, NULL);
	if (IS_ERR(data->hwmon))
		return PTR_ERR(data->hwmon);

	auxiliary_set_drvdata(auxdev, data);
	return 0;
}

/* The firmware clears the overrides on S3; do it for every sleep state. */
static int bitland_ec_hwmon_suspend(struct device *dev)
{
	bitland_ec_fans_auto(dev);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(bitland_ec_hwmon_pm_ops, bitland_ec_hwmon_suspend, NULL);

/* Block further fan writes, then restore the EC curve, under the hwmon lock. */
static void bitland_ec_hwmon_shutdown(struct auxiliary_device *auxdev)
{
	struct bitland_ec_hwmon *data = auxiliary_get_drvdata(auxdev);

	guard(hwmon_lock)(data->hwmon);
	data->shutdown = true;
	bitland_ec_fans_auto(&auxdev->dev);
}

static const struct auxiliary_device_id bitland_ec_hwmon_id_table[] = {
	{ .name = "bitland_ec." BITLAND_EC_AUX_FAN },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, bitland_ec_hwmon_id_table);

static struct auxiliary_driver bitland_ec_hwmon_driver = {
	.driver = {
		.pm = pm_sleep_ptr(&bitland_ec_hwmon_pm_ops),
	},
	.probe = bitland_ec_hwmon_probe,
	.shutdown = bitland_ec_hwmon_shutdown,
	.id_table = bitland_ec_hwmon_id_table,
};
module_auxiliary_driver(bitland_ec_hwmon_driver);

MODULE_AUTHOR("Luis Felipe Domínguez Vega <ldominguezvega@gmail.com>");
MODULE_DESCRIPTION("Bitland EC fan driver for the Lenovo ThinkBook 16p Gen 2");
MODULE_LICENSE("GPL");
