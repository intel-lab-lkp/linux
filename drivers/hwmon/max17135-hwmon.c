// SPDX-License-Identifier: GPL-2.0-only
/*
 * Temperature sensor of the Maxim MAX17135 E-paper display PMIC
 *
 * Copyright (C) 2026 Michiel van Beers
 */

#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/hwmon.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/regulator/max17135.h>
#include <linux/types.h>

#define MAX17135_REG_STATUS	0x05
#define MAX17135_STATUS_OPEN	BIT(1)
#define MAX17135_STATUS_SHORT	BIT(2)

struct max17135_hwmon {
	struct device *chip;
	struct regmap *regmap;
};

static int max17135_hwmon_diode_fault(struct max17135_hwmon *hwmon, long *val)
{
	unsigned int status;
	int ret;

	ret = regmap_read(hwmon->regmap, MAX17135_REG_STATUS, &status);
	if (ret)
		return ret;

	*val = !!(status & (MAX17135_STATUS_OPEN | MAX17135_STATUS_SHORT));

	return 0;
}

static int max17135_hwmon_read_input(struct max17135_hwmon *hwmon, int channel,
				     long *val)
{
	long fault;
	int ret;

	if (channel == 0)
		return max17135_read_temp(hwmon->chip, MAX17135_TEMP_INTERNAL,
					  val);

	/* Without a working diode the register holds a dummy value. */
	ret = max17135_hwmon_diode_fault(hwmon, &fault);
	if (ret)
		return ret;
	if (fault)
		return -ENODATA;

	return max17135_read_temp(hwmon->chip, MAX17135_TEMP_EXTERNAL, val);
}

static int max17135_hwmon_read(struct device *dev,
			       enum hwmon_sensor_types type, u32 attr,
			       int channel, long *val)
{
	struct max17135_hwmon *hwmon = dev_get_drvdata(dev);

	switch (attr) {
	case hwmon_temp_input:
		return max17135_hwmon_read_input(hwmon, channel, val);
	case hwmon_temp_fault:
		return max17135_hwmon_diode_fault(hwmon, val);
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_channel_info * const max17135_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT,
			   HWMON_T_INPUT | HWMON_T_FAULT),
	NULL
};

static const struct hwmon_ops max17135_hwmon_ops = {
	.visible = 0444,
	.read = max17135_hwmon_read,
};

static const struct hwmon_chip_info max17135_hwmon_chip_info = {
	.ops = &max17135_hwmon_ops,
	.info = max17135_hwmon_info,
};

static int max17135_hwmon_probe(struct auxiliary_device *adev,
				const struct auxiliary_device_id *id)
{
	struct device *dev = &adev->dev;
	struct max17135_hwmon *hwmon;
	struct device *hwmon_dev;

	hwmon = devm_kzalloc_obj(dev, *hwmon);
	if (!hwmon)
		return -ENOMEM;

	hwmon->chip = dev->parent;
	hwmon->regmap = dev_get_regmap(dev->parent, NULL);
	if (!hwmon->regmap)
		return -ENODEV;

	hwmon_dev = devm_hwmon_device_register_with_info(dev, "max17135",
							 hwmon,
							 &max17135_hwmon_chip_info,
							 NULL);

	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static const struct auxiliary_device_id max17135_hwmon_ids[] = {
	{ .name = "max17135.hwmon" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, max17135_hwmon_ids);

static struct auxiliary_driver max17135_hwmon_driver = {
	.probe = max17135_hwmon_probe,
	.id_table = max17135_hwmon_ids,
};
module_auxiliary_driver(max17135_hwmon_driver);

MODULE_AUTHOR("Michiel van Beers <michielvanbeers@gmail.com>");
MODULE_DESCRIPTION("Maxim MAX17135 temperature sensor driver");
MODULE_IMPORT_NS("MAX17135");
MODULE_LICENSE("GPL");
