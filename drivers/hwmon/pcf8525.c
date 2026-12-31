// SPDX-License-Identifier: GPL-2.0-only
/* NXP PCF8525 temperature sensor */

#include <linux/array_size.h>
#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/hwmon.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/pcf8525.h>
#include <linux/regmap.h>
#include <linux/util_macros.h>

static const int pcf8525_hwmon_interval_ms[] = {
	32 * 60 * 1000,
	16 * 60 * 1000,
	8 * 60 * 1000,
	4 * 60 * 1000,
	2 * 60 * 1000,
	60 * 1000,
};

static int pcf8525_hwmon_read_interval(struct pcf8525_hwmon_data *data, long *val)
{
	unsigned int regval;
	unsigned int tcr;
	int ret;

	lockdep_assert_held(data->io_lock);

	ret = regmap_read(data->regmap, PCF8525_REG_CLKOUT, &regval);
	if (ret)
		return ret;

	/* TCR values 5 to 7 all select a period of one minute. */
	tcr = min_t(unsigned int, FIELD_GET(PCF8525_CLKOUT_TCR_MASK, regval),
		    ARRAY_SIZE(pcf8525_hwmon_interval_ms) - 1);
	*val = pcf8525_hwmon_interval_ms[tcr];

	return 0;
}

static int pcf8525_hwmon_write_interval(struct pcf8525_hwmon_data *data, long val)
{
	unsigned int tcr;

	lockdep_assert_held(data->io_lock);

	val = clamp_val(val, 60 * 1000, 32 * 60 * 1000);

	tcr = find_closest_descending(val, pcf8525_hwmon_interval_ms,
				      ARRAY_SIZE(pcf8525_hwmon_interval_ms));

	return regmap_update_bits(data->regmap, PCF8525_REG_CLKOUT,
				  PCF8525_CLKOUT_TCR_MASK,
				  FIELD_PREP(PCF8525_CLKOUT_TCR_MASK, tcr));
}

static umode_t pcf8525_hwmon_is_visible(const void *data,
					enum hwmon_sensor_types type,
					u32 attr, int channel)
{
	switch (type) {
	case hwmon_chip:
		if (attr == hwmon_chip_update_interval)
			return 0644;
		break;
	case hwmon_temp:
		if (attr == hwmon_temp_input)
			return 0444;
		break;
	default:
		break;
	}

	return 0;
}

static int pcf8525_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long *val)
{
	struct pcf8525_hwmon_data *data = dev_get_drvdata(dev);
	unsigned int regval;
	int ret;

	guard(mutex)(data->io_lock);

	switch (type) {
	case hwmon_chip:
		if (attr == hwmon_chip_update_interval)
			return pcf8525_hwmon_read_interval(data, val);
		break;
	case hwmon_temp:
		if (attr != hwmon_temp_input)
			break;

		ret = regmap_read(data->regmap, PCF8525_REG_TEMP, &regval);
		if (ret)
			return ret;

		*val = (s8)regval * 1000L;
		return 0;
	default:
		break;
	}

	return -EOPNOTSUPP;
}

static int pcf8525_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, long val)
{
	struct pcf8525_hwmon_data *data = dev_get_drvdata(dev);

	guard(mutex)(data->io_lock);

	if (type == hwmon_chip && attr == hwmon_chip_update_interval)
		return pcf8525_hwmon_write_interval(data, val);

	return -EOPNOTSUPP;
}

static const struct hwmon_channel_info * const pcf8525_hwmon_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_UPDATE_INTERVAL),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_ops pcf8525_hwmon_ops = {
	.is_visible = pcf8525_hwmon_is_visible,
	.read = pcf8525_hwmon_read,
	.write = pcf8525_hwmon_write,
};

static const struct hwmon_chip_info pcf8525_hwmon_chip_info = {
	.ops = &pcf8525_hwmon_ops,
	.info = pcf8525_hwmon_info,
};

static int pcf8525_hwmon_probe(struct auxiliary_device *auxdev,
			       const struct auxiliary_device_id *id)
{
	struct device *dev = &auxdev->dev;
	struct pcf8525_hwmon_data *data = dev_get_platdata(dev);
	struct device *hwmon_dev;
	int ret;

	/* Clearing TEMP_RD_EN enables the digital readout. */
	scoped_guard(mutex, data->io_lock)
		ret = regmap_clear_bits(data->regmap, PCF8525_REG_CTRL5,
					PCF8525_CTRL5_TEMP_RD_EN);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable temperature readout\n");

	hwmon_dev = devm_hwmon_device_register_with_info(dev, "pcf8525", data,
							 &pcf8525_hwmon_chip_info,
							 NULL);

	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static const struct auxiliary_device_id pcf8525_hwmon_ids[] = {
	{ .name = "rtc_pcf8525.hwmon" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, pcf8525_hwmon_ids);

static struct auxiliary_driver pcf8525_hwmon_driver = {
	.name = "pcf8525-hwmon",
	.probe = pcf8525_hwmon_probe,
	.id_table = pcf8525_hwmon_ids,
};
module_auxiliary_driver(pcf8525_hwmon_driver);

MODULE_DESCRIPTION("NXP PCF8525 temperature sensor");
MODULE_LICENSE("GPL");
