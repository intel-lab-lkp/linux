// SPDX-License-Identifier: GPL-2.0+
/*
 * Dasharo ACPI Driver
 */

#include <linux/acpi.h>
#include <linux/array_size.h>
#include <linux/hwmon-sysfs.h>
#include <linux/hwmon.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/units.h>

enum dasharo_feature {
	DASHARO_FEATURE_TEMPERATURE = 0,
	DASHARO_FEATURE_FAN_PWM,
	DASHARO_FEATURE_FAN_TACH,
	DASHARO_FEATURE_FAN_POINTS,
	DASHARO_FEATURE_FAN_MODE,
	DASHARO_FEATURE_MAX
};

enum dasharo_temperature {
	DASHARO_TEMPERATURE_CPU_PACKAGE = 0,
	DASHARO_TEMPERATURE_CPU_CORE,
	DASHARO_TEMPERATURE_GPU,
	DASHARO_TEMPERATURE_BOARD,
	DASHARO_TEMPERATURE_CHASSIS,
	DASHARO_TEMPERATURE_MAX
};

enum dasharo_fan {
	DASHARO_FAN_CPU = 0,
	DASHARO_FAN_GPU,
	DASHARO_FAN_CHASSIS,
	DASHARO_FAN_MAX
};

#define MAX_GROUPS_PER_FEAT 8

static const char * const dasharo_group_names[DASHARO_FEATURE_MAX][MAX_GROUPS_PER_FEAT] = {
	[DASHARO_FEATURE_TEMPERATURE] = {
		[DASHARO_TEMPERATURE_CPU_PACKAGE] = "CPU Package",
		[DASHARO_TEMPERATURE_CPU_CORE] = "CPU Core",
		[DASHARO_TEMPERATURE_GPU] = "GPU",
		[DASHARO_TEMPERATURE_BOARD] = "Board",
		[DASHARO_TEMPERATURE_CHASSIS] = "Chassis",
	},
	[DASHARO_FEATURE_FAN_PWM] = {
		[DASHARO_FAN_CPU] = "CPU",
		[DASHARO_FAN_GPU] = "GPU",
		[DASHARO_FAN_CHASSIS] = "Chassis",
	},
	[DASHARO_FEATURE_FAN_TACH] = {
		[DASHARO_FAN_CPU] = "CPU",
		[DASHARO_FAN_GPU] = "GPU",
		[DASHARO_FAN_CHASSIS] = "Chassis",
	},
	[DASHARO_FEATURE_FAN_MODE] = {
		[DASHARO_FAN_CPU] = "CPU",
		[DASHARO_FAN_GPU] = "GPU",
		[DASHARO_FAN_CHASSIS] = "Chassis",
	},
	[DASHARO_FEATURE_FAN_POINTS] = {
		[DASHARO_FAN_CPU] = "CPU",
		[DASHARO_FAN_GPU] = "GPU",
		[DASHARO_FAN_CHASSIS] = "Chassis",
	},
};

struct dasharo_capability {
	unsigned int group;
	unsigned int index;
	char name[16];
};

#define MAX_CAPS_PER_FEAT 24

struct dasharo_data {
	struct platform_device *pdev;
	struct device *hwmon;
	int caps_found[DASHARO_FEATURE_MAX];
	struct dasharo_capability capabilities[DASHARO_FEATURE_MAX][MAX_CAPS_PER_FEAT];
};

static int dasharo_get_feature_cap_count(struct dasharo_data *data, enum dasharo_feature feat, int cap)
{
	struct acpi_object_list obj_list;
	union acpi_object obj[2];
	acpi_handle handle;
	acpi_status status;
	u64 count;

	obj[0].type = ACPI_TYPE_INTEGER;
	obj[0].integer.value = feat;
	obj[1].type = ACPI_TYPE_INTEGER;
	obj[1].integer.value = cap;
	obj_list.count = 2;
	obj_list.pointer = &obj[0];

	handle = ACPI_HANDLE(&data->pdev->dev);
	status = acpi_evaluate_integer(handle, "GFCP", &obj_list, &count);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	return count;
}

/*
 * Evaluate a DASH method taking the group and index of a channel, followed by
 * up to two more integer arguments, and returning an integer.
 */
static int dasharo_call(struct dasharo_data *data, const char *method, enum dasharo_feature feat,
			int channel, const u64 *args, unsigned int n_args, u64 *ret)
{
	struct acpi_object_list obj_list;
	union acpi_object obj[4];
	acpi_handle handle;
	acpi_status status;
	unsigned int i;

	if (feat >= ARRAY_SIZE(data->capabilities))
		return -EINVAL;

	if (channel >= data->caps_found[feat])
		return -EINVAL;

	if (n_args > ARRAY_SIZE(obj) - 2) // 2 fixed args always at obj[0] and obj[1]
		return -EINVAL;

	obj[0].type = ACPI_TYPE_INTEGER;
	obj[0].integer.value = data->capabilities[feat][channel].group;
	obj[1].type = ACPI_TYPE_INTEGER;
	obj[1].integer.value = data->capabilities[feat][channel].index;
	for (i = 0; i < n_args; ++i) {
		obj[2 + i].type = ACPI_TYPE_INTEGER;
		obj[2 + i].integer.value = args[i];
	}
	obj_list.count = 2 + n_args;
	obj_list.pointer = obj;

	handle = ACPI_HANDLE(&data->pdev->dev);
	status = acpi_evaluate_integer(handle, (acpi_string)method, &obj_list, ret);
	return ACPI_FAILURE(status) ? -ENODEV : 0;
}

static int dasharo_read_channel(struct dasharo_data *data, const char *method,
				enum dasharo_feature feat, int channel, long *value)
{
	u64 val;
	int ret;

	ret = dasharo_call(data, method, feat, channel, NULL, 0, &val);
	if (!ret)
		*value = val;
	return ret;
}

static int dasharo_write_channel(struct dasharo_data *data, const char *method,
				 enum dasharo_feature feat, int channel, long value)
{
	u64 arg = value;
	u64 ret;
	int err;

	err = dasharo_call(data, method, feat, channel, &arg, 1, &ret);
	if (err)
		return err;

	/* Non-zero status from the method means the EC refused the write */
	return ret ? -EPERM : 0;
}

static int dasharo_fan_channel(const struct dasharo_data *data, enum dasharo_feature feat,
			       int pwm_channel)
{
	const struct dasharo_capability *fan;
	int i;

	if (pwm_channel >= data->caps_found[DASHARO_FEATURE_FAN_PWM])
		return -EINVAL;

	fan = &data->capabilities[DASHARO_FEATURE_FAN_PWM][pwm_channel];
	for (i = 0; i < data->caps_found[feat]; i++) {
		if (data->capabilities[feat][i].group == fan->group &&
		    data->capabilities[feat][i].index == fan->index)
			return i;
	}

	return -ENODEV;
}

static int dasharo_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long *val)
{
	struct dasharo_data *data = dev_get_drvdata(dev);
	int mode_ch;
	long value;
	int ret;

	switch (type) {
	case hwmon_temp:
		ret = dasharo_read_channel(data, "GTMP", DASHARO_FEATURE_TEMPERATURE, channel, &value);
		if (!ret)
			*val = value * MILLIDEGREE_PER_DEGREE;
		break;
	case hwmon_fan:
		ret = dasharo_read_channel(data, "GFTH", DASHARO_FEATURE_FAN_TACH, channel, &value);
		if (!ret)
			*val = value;
		break;
	case hwmon_pwm:
		if (attr == hwmon_pwm_enable) {
			mode_ch = dasharo_fan_channel(data, DASHARO_FEATURE_FAN_MODE, channel);
			if (mode_ch < 0)
				return mode_ch;
			ret = dasharo_read_channel(data, "GFMD", DASHARO_FEATURE_FAN_MODE,
						   mode_ch, &value);
			if (!ret)
				*val = value ? 1 : 2;
			break;
		}
		ret = dasharo_read_channel(data, "GFDC", DASHARO_FEATURE_FAN_PWM, channel, &value);
		if (!ret)
			*val = value;
		break;
	default:
		return -ENODEV;
		break;
	}

	return ret;
}

static int dasharo_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, long val)
{
	struct dasharo_data *data = dev_get_drvdata(dev);
	int mode_ch;

	if (type != hwmon_pwm)
		return -EINVAL;

	switch (attr) {
	case hwmon_pwm_enable:
		if (val != 1 && val != 2)
			return -EINVAL;
		mode_ch = dasharo_fan_channel(data, DASHARO_FEATURE_FAN_MODE, channel);
		if (mode_ch < 0)
			return mode_ch;
		return dasharo_write_channel(data, "SFMD", DASHARO_FEATURE_FAN_MODE,
					     mode_ch, val == 1);
	case hwmon_pwm_input:
		if (val < 0 || val > 255)
			return -EINVAL;
		/* Refused by the EC unless in manual mode */
		return dasharo_write_channel(data, "SFDC", DASHARO_FEATURE_FAN_PWM,
					     channel, val);
	default:
		return -EOPNOTSUPP;
	}
}

static int dasharo_hwmon_read_string(struct device *dev, enum hwmon_sensor_types type,
				     u32 attr, int channel, const char **str)
{
	struct dasharo_data *data = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_temp:
		if (channel >= data->caps_found[DASHARO_FEATURE_TEMPERATURE])
			return -EINVAL;

		*str = data->capabilities[DASHARO_FEATURE_TEMPERATURE][channel].name;
		break;
	case hwmon_fan:
		if (channel >= data->caps_found[DASHARO_FEATURE_FAN_TACH])
			return -EINVAL;

		*str = data->capabilities[DASHARO_FEATURE_FAN_TACH][channel].name;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static umode_t dasharo_hwmon_is_visible(const void *drvdata, enum hwmon_sensor_types type,
					u32 attr, int channel)
{
	const struct dasharo_data *data = drvdata;
	bool has_mode;

	switch (type) {
	case hwmon_temp:
		if (channel < data->caps_found[DASHARO_FEATURE_TEMPERATURE])
			return 0444;
		break;
	case hwmon_pwm:
		if (channel >= data->caps_found[DASHARO_FEATURE_FAN_PWM])
			break;
		has_mode = dasharo_fan_channel(data, DASHARO_FEATURE_FAN_MODE, channel) >= 0;
		if (attr == hwmon_pwm_enable)
			return has_mode ? 0644 : 0;
		return has_mode ? 0644 : 0444;
	case hwmon_fan:
		if (channel < data->caps_found[DASHARO_FEATURE_FAN_TACH])
			return 0444;
		break;
	default:
		break;
	}

	return 0;
}

static const struct hwmon_ops dasharo_hwmon_ops = {
	.is_visible = dasharo_hwmon_is_visible,
	.read_string = dasharo_hwmon_read_string,
	.read = dasharo_hwmon_read,
	.write = dasharo_hwmon_write,
};

// Max 24 capabilities per feature
static const struct hwmon_channel_info * const dasharo_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL,
		HWMON_F_INPUT | HWMON_F_LABEL),
	HWMON_CHANNEL_INFO(temp,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL,
		HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(pwm,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
		HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL
};

static const struct hwmon_chip_info dasharo_hwmon_chip_info = {
	.ops = &dasharo_hwmon_ops,
	.info = dasharo_hwmon_info,
};

static int dasharo_curve_point_call(struct dasharo_data *data, int pwm_channel, const char *method,
				    const u64 *args, unsigned int n_args, u64 *ret)
{
	int channel;

	channel = dasharo_fan_channel(data, DASHARO_FEATURE_FAN_POINTS, pwm_channel);
	if (channel < 0)
		return channel;

	return dasharo_call(data, method, DASHARO_FEATURE_FAN_POINTS, channel, args, n_args, ret);
}

static int dasharo_curve_point_store(struct dasharo_data *data, int channel, const char *method,
				     unsigned int point, u64 value)
{
	u64 args[2] = { point, value };
	u64 ret;
	int err;

	// set of temp/duty
	err = dasharo_curve_point_call(data, channel, method, args, 2, &ret);
	if (err)
		return err;
	if (ret)
		return -EPERM;

	// commit
	err = dasharo_curve_point_call(data, channel, "CFCV", NULL, 0, &ret);
	if (err)
		return err;

	// The EC rejected the curve
	return ret ? -EINVAL : 0;
}

static ssize_t curve_point_temp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct dasharo_data *data = dev_get_drvdata(dev);
	u64 point = sattr->index;
	u64 val;
	int err;

	guard(hwmon_lock)(dev);

	err = dasharo_curve_point_call(data, sattr->nr, "GFPT", &point, 1, &val);
	if (err)
		return err;

	return sysfs_emit(buf, "%llu\n", val * MILLIDEGREE_PER_DEGREE);
}

static ssize_t curve_point_temp_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct dasharo_data *data = dev_get_drvdata(dev);
	long val;
	int err;

	err = kstrtol(buf, 10, &val);
	if (err)
		return err;

	if (val < 0 || val > U8_MAX * MILLIDEGREE_PER_DEGREE)
		return -EINVAL;

	val = DIV_ROUND_CLOSEST(val, MILLIDEGREE_PER_DEGREE);

	guard(hwmon_lock)(dev);

	err = dasharo_curve_point_store(data, sattr->nr, "SFPT", sattr->index, val);
	return err ?: count;
}

static ssize_t curve_point_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct dasharo_data *data = dev_get_drvdata(dev);
	u64 point = sattr->index;
	u64 val;
	int err;

	guard(hwmon_lock)(dev);

	err = dasharo_curve_point_call(data, sattr->nr, "GFPD", &point, 1, &val);
	if (err)
		return err;

	return sysfs_emit(buf, "%llu\n", DIV_ROUND_CLOSEST_ULL(val * 255, 100));
}

static ssize_t curve_point_pwm_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct dasharo_data *data = dev_get_drvdata(dev);
	long val;
	int err;

	err = kstrtol(buf, 10, &val);
	if (err)
		return err;

	if (val < 0 || val > 255)
		return -EINVAL;

	guard(hwmon_lock)(dev);

	err = dasharo_curve_point_store(data, sattr->nr, "SFPD", sattr->index,
					DIV_ROUND_CLOSEST(val * 100, 255));
	return err ?: count;
}

#define DASHARO_POINT_ATTR(ch, pt) \
	static SENSOR_DEVICE_ATTR_2_RW(pwm##ch##_auto_point##pt##_temp, curve_point_temp, \
				       (ch) - 1, (pt) - 1); \
	static SENSOR_DEVICE_ATTR_2_RW(pwm##ch##_auto_point##pt##_pwm, curve_point_pwm, \
				       (ch) - 1, (pt) - 1)

#define DASHARO_POINT_ATTR_PTRS(ch, pt) \
	&sensor_dev_attr_pwm##ch##_auto_point##pt##_temp.dev_attr.attr, \
	&sensor_dev_attr_pwm##ch##_auto_point##pt##_pwm.dev_attr.attr

#define DASHARO_POINT_ATTRS(ch) \
	DASHARO_POINT_ATTR(ch, 1); \
	DASHARO_POINT_ATTR(ch, 2); \
	DASHARO_POINT_ATTR(ch, 3); \
	DASHARO_POINT_ATTR(ch, 4)

#define DASHARO_CHANNEL_PTRS(ch) \
	DASHARO_POINT_ATTR_PTRS(ch, 1), \
	DASHARO_POINT_ATTR_PTRS(ch, 2), \
	DASHARO_POINT_ATTR_PTRS(ch, 3), \
	DASHARO_POINT_ATTR_PTRS(ch, 4)

DASHARO_POINT_ATTRS(1);
DASHARO_POINT_ATTRS(2);
DASHARO_POINT_ATTRS(3);
DASHARO_POINT_ATTRS(4);
DASHARO_POINT_ATTRS(5);
DASHARO_POINT_ATTRS(6);
DASHARO_POINT_ATTRS(7);
DASHARO_POINT_ATTRS(8);
DASHARO_POINT_ATTRS(9);
DASHARO_POINT_ATTRS(10);
DASHARO_POINT_ATTRS(11);
DASHARO_POINT_ATTRS(12);
DASHARO_POINT_ATTRS(13);
DASHARO_POINT_ATTRS(14);
DASHARO_POINT_ATTRS(15);
DASHARO_POINT_ATTRS(16);
DASHARO_POINT_ATTRS(17);
DASHARO_POINT_ATTRS(18);
DASHARO_POINT_ATTRS(19);
DASHARO_POINT_ATTRS(20);
DASHARO_POINT_ATTRS(21);
DASHARO_POINT_ATTRS(22);
DASHARO_POINT_ATTRS(23);
DASHARO_POINT_ATTRS(24);

static struct attribute *dasharo_point_attrs[] = {
	DASHARO_CHANNEL_PTRS(1),
	DASHARO_CHANNEL_PTRS(2),
	DASHARO_CHANNEL_PTRS(3),
	DASHARO_CHANNEL_PTRS(4),
	DASHARO_CHANNEL_PTRS(5),
	DASHARO_CHANNEL_PTRS(6),
	DASHARO_CHANNEL_PTRS(7),
	DASHARO_CHANNEL_PTRS(8),
	DASHARO_CHANNEL_PTRS(9),
	DASHARO_CHANNEL_PTRS(10),
	DASHARO_CHANNEL_PTRS(11),
	DASHARO_CHANNEL_PTRS(12),
	DASHARO_CHANNEL_PTRS(13),
	DASHARO_CHANNEL_PTRS(14),
	DASHARO_CHANNEL_PTRS(15),
	DASHARO_CHANNEL_PTRS(16),
	DASHARO_CHANNEL_PTRS(17),
	DASHARO_CHANNEL_PTRS(18),
	DASHARO_CHANNEL_PTRS(19),
	DASHARO_CHANNEL_PTRS(20),
	DASHARO_CHANNEL_PTRS(21),
	DASHARO_CHANNEL_PTRS(22),
	DASHARO_CHANNEL_PTRS(23),
	DASHARO_CHANNEL_PTRS(24),
	NULL
};

static umode_t dasharo_curve_point_is_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct dasharo_data *data = dev_get_drvdata(dev);
	struct device_attribute *dattr = container_of(attr, struct device_attribute, attr);
	int channel = to_sensor_dev_attr_2(dattr)->nr;

	if (dasharo_fan_channel(data, DASHARO_FEATURE_FAN_POINTS, channel) < 0)
		return 0;

	return attr->mode;
}

static const struct attribute_group dasharo_point_group = {
	.attrs = dasharo_point_attrs,
	.is_visible = dasharo_curve_point_is_visible,
};

static const struct attribute_group *dasharo_groups[] = {
	&dasharo_point_group,
	NULL
};

static void dasharo_fill_feature_caps(struct dasharo_data *data, enum dasharo_feature feat)
{
	struct dasharo_capability *cap;
	int cap_count = 0;
	int count;

	for (int group = 0; group < MAX_GROUPS_PER_FEAT; ++group) {
		count = dasharo_get_feature_cap_count(data, feat, group);
		if (count <= 0)
			continue;

		for (unsigned int i = 0; i < count; ++i) {
			if (cap_count >= ARRAY_SIZE(data->capabilities[feat]))
				break;

			cap = &data->capabilities[feat][cap_count];
			cap->group = group;
			cap->index = i;
			scnprintf(cap->name, sizeof(cap->name), "%s %d",
				  dasharo_group_names[feat][group], i);
			cap_count++;
		}
	}
	data->caps_found[feat] = cap_count;
}

static int dasharo_probe(struct platform_device *pdev)
{
	struct dasharo_data *data;

	data = devm_kzalloc_obj(&pdev->dev, *data);
	if (!data)
		return -ENOMEM;
	data->pdev = pdev;
	platform_set_drvdata(pdev, data);

	for (unsigned int i = 0; i < DASHARO_FEATURE_MAX; ++i)
		dasharo_fill_feature_caps(data, i);

	data->hwmon = devm_hwmon_device_register_with_info(&pdev->dev, "dasharo_acpi", data,
							   &dasharo_hwmon_chip_info,
							   dasharo_groups);

	return PTR_ERR_OR_ZERO(data->hwmon);
}

static void dasharo_shutdown(struct platform_device *pdev)
{
	struct dasharo_data *data = platform_get_drvdata(pdev);
	u64 ret;

	if (!data->caps_found[DASHARO_FEATURE_FAN_POINTS])
		return;

	guard(hwmon_lock)(data->hwmon);

	/* Let the firmware persist the fan curve the EC runs */
	acpi_evaluate_integer(ACPI_HANDLE(&pdev->dev), "SFCS", NULL, &ret);
}

static const struct acpi_device_id dasharo_device_ids[] = {
	{"DSHR0001", 0},
	{}
};
MODULE_DEVICE_TABLE(acpi, dasharo_device_ids);

static struct platform_driver dasharo_driver = {
	.driver = {
		.name = "dasharo-acpi",
		.acpi_match_table = dasharo_device_ids,
	},
	.probe = dasharo_probe,
	.shutdown = dasharo_shutdown,
};
module_platform_driver(dasharo_driver);

MODULE_DESCRIPTION("Dasharo ACPI Driver");
MODULE_AUTHOR("Michał Kopeć <michal.kopec@3mdeb.com>");
MODULE_LICENSE("GPL");
