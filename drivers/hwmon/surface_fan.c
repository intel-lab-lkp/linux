// SPDX-License-Identifier: GPL-2.0+
/*
 * Surface Fan driver for Surface System Aggregator Module. It provides access
 * to the fan's rpm through the hwmon system.
 *
 * Copyright (C) 2023 Ivor Wanders <ivor@iwanders.net>
 */

#include <linux/hwmon.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/surface_aggregator/device.h>
#include <linux/types.h>

// SSAM
SSAM_DEFINE_SYNC_REQUEST_CL_R(__ssam_fan_rpm_get, __le16, {
	.target_category = SSAM_SSH_TC_FAN,
	.command_id      = 0x01,
});

SSAM_DEFINE_SYNC_REQUEST_CL_W(__ssam_fan_min_rpm_set, __le16, {
	.target_category = SSAM_SSH_TC_FAN,
	.command_id      = 0x0b,
});

struct surface_fan {
	struct ssam_device *sdev;
	u16 min_rpm;
	bool has_fan_min;
};

static int surface_fan_hwmon_read(struct device *dev,
				  enum hwmon_sensor_types type, u32 attr,
				  int channel, long *val)
{
	struct surface_fan *fan = dev_get_drvdata(dev);
	int ret;
	__le16 value;

	if (type != hwmon_fan)
		return -EOPNOTSUPP;

	if (channel != 0)
		return -EOPNOTSUPP;

	if (attr != hwmon_fan_input && attr != hwmon_fan_min)
		return -EOPNOTSUPP;

	if (attr == hwmon_fan_min) {
		*val = fan->min_rpm;
		return 0;
	}

	ret = __ssam_fan_rpm_get(fan->sdev, &value);
	if (ret)
		return ret;

	*val = le16_to_cpu(value);

	return 0;
}

static int surface_fan_hwmon_write(struct device *dev,
				   enum hwmon_sensor_types type, u32 attr,
				   int channel, long val)
{
	struct surface_fan *fan = dev_get_drvdata(dev);
	__le16 value;
	int ret;

	if (type != hwmon_fan || channel != 0 || attr != hwmon_fan_min)
		return -EOPNOTSUPP;

	if (!fan->has_fan_min)
		return -EOPNOTSUPP;

	if (val < 0 || val > U16_MAX)
		return -EINVAL;

	value = cpu_to_le16((u16)val);
	ret = __ssam_fan_min_rpm_set(fan->sdev, &value);
	if (!ret)
		fan->min_rpm = val;
	return ret;
}

static umode_t surface_fan_hwmon_is_visible(const void *drvdata,
					    enum hwmon_sensor_types type,
					    u32 attr, int channel)
{
	if (channel != 0)
		return 0;

	if (type != hwmon_fan)
		return 0;

	if (attr == hwmon_fan_min) {
		const struct surface_fan *fan = drvdata;

		return fan->has_fan_min ? 0644 : 0;
	}

	return attr == hwmon_fan_input ? 0444 : 0;
}

static const struct hwmon_channel_info *const surface_fan_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_MIN),
	NULL
};

static const struct hwmon_ops surface_fan_hwmon_ops = {
	.is_visible = surface_fan_hwmon_is_visible,
	.read = surface_fan_hwmon_read,
	.write = surface_fan_hwmon_write,
};

static const struct hwmon_chip_info surface_fan_chip_info = {
	.ops = &surface_fan_hwmon_ops,
	.info = surface_fan_info,
};

static int surface_fan_probe(struct ssam_device *sdev)
{
	struct surface_fan *fan;
	struct device *hdev;

	fan = devm_kzalloc(&sdev->dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;

	fan->sdev = sdev;
	fan->has_fan_min = device_property_read_bool(&sdev->dev, "has_fan_min");

	hdev = devm_hwmon_device_register_with_info(&sdev->dev,
						    "surface_fan", fan,
						    &surface_fan_chip_info,
						    NULL);

	return PTR_ERR_OR_ZERO(hdev);
}

static const struct ssam_device_id ssam_fan_match[] = {
	{ SSAM_SDEV(FAN, SAM, 0x01, 0x01) },
	{},
};
MODULE_DEVICE_TABLE(ssam, ssam_fan_match);

static struct ssam_device_driver surface_fan = {
	.probe = surface_fan_probe,
	.match_table = ssam_fan_match,
	.driver = {
		.name = "surface_fan",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};
module_ssam_device_driver(surface_fan);

MODULE_AUTHOR("Ivor Wanders <ivor@iwanders.net>");
MODULE_DESCRIPTION("Fan Driver for Surface System Aggregator Module");
MODULE_LICENSE("GPL");
