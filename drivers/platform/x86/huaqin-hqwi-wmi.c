// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Huaqin HQWI platform profile driver
 *
 * Copyright (C) 2026 Miqi Zhang <tsubakui39@gmail.com>
 */

#include <linux/acpi.h>
#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/overflow.h>
#include <linux/platform_profile.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/wmi.h>

#include "bitland-mifs-wmi.h"

#define DRV_NAME			"huaqin-hqwi-wmi"
#define HQWI_GUID			"657B6048-310C-4A90-A211-10A17922A0AF"
#define HQWI_SET_PERFORMANCE_MODE	0x09
#define EC_FUNR_PERFORMANCE_MODE	0x16

struct hqwi_data {
	struct wmi_device *wdev;
	acpi_handle ec;
	struct device *pp_dev;
	struct notifier_block notifier;
};

/* The HQWI GUID alone does not identify the supported methods or mode values. */
static const struct dmi_system_id hqwi_dmi_table[] = {
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "TIMI"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "A29R"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "TM2127"),
		},
	},
	{}
};

static const enum platform_profile_option hqwi_profiles[] = {
	PLATFORM_PROFILE_PERFORMANCE,
	PLATFORM_PROFILE_BALANCED,
	PLATFORM_PROFILE_LOW_POWER,
};

/*
 * HQWI has no getter. Read the mode from the EC as the Fn+K handler does.
 * The event reports performance as 3, but the EC stores it as 0.
 */
static int hqwi_get_mode(struct hqwi_data *data)
{
	union acpi_object arg = {
		.integer.type = ACPI_TYPE_INTEGER,
		.integer.value = EC_FUNR_PERFORMANCE_MODE,
	};
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	unsigned long long mode;
	acpi_status status;

	status = acpi_evaluate_integer(data->ec, "FUNR", &args, &mode);
	if (ACPI_FAILURE(status))
		return -EIO;
	if (mode >= ARRAY_SIZE(hqwi_profiles))
		return -EPROTO;

	return mode;
}

static int hqwi_set_mode(struct hqwi_data *data, int mode)
{
	DEFINE_RAW_FLEX(struct wmi_string, str, chars, 2);
	struct wmi_buffer in = { .data = str, .length = __struct_size(str) };
	struct wmi_buffer out;
	u8 digit = '0' + mode;
	int ret;

	ret = wmi_string_from_utf8s(str, 2, &digit, 1);
	if (ret < 0)
		return ret;

	ret = wmidev_invoke_method(data->wdev, 0, HQWI_SET_PERFORMANCE_MODE,
				   &in, &out, sizeof(struct wmi_string));
	if (ret)
		return ret;
	kfree(out.data);

	/* WM01 returns the same success string even if it skips the EC write. */
	ret = hqwi_get_mode(data);
	if (ret < 0)
		return ret;

	return ret == mode ? 0 : -EIO;
}

static int hqwi_profile_get(struct device *dev, enum platform_profile_option *profile)
{
	struct hqwi_data *data = dev_get_drvdata(dev);
	int mode;

	mode = hqwi_get_mode(data);
	if (mode < 0)
		return mode;

	*profile = hqwi_profiles[mode];
	return 0;
}

static int hqwi_profile_set(struct device *dev, enum platform_profile_option profile)
{
	struct hqwi_data *data = dev_get_drvdata(dev);
	int mode;

	for (mode = 0; mode < ARRAY_SIZE(hqwi_profiles); mode++) {
		if (hqwi_profiles[mode] == profile)
			return hqwi_set_mode(data, mode);
	}

	return -EOPNOTSUPP;
}

static int hqwi_profile_probe(void *drvdata, unsigned long *choices)
{
	int i, ret;

	ret = hqwi_get_mode(drvdata);
	if (ret < 0)
		return ret;

	for (i = 0; i < ARRAY_SIZE(hqwi_profiles); i++)
		set_bit(hqwi_profiles[i], choices);

	return 0;
}

static const struct platform_profile_ops hqwi_profile_ops = {
	.probe = hqwi_profile_probe,
	.profile_get = hqwi_profile_get,
	.profile_set = hqwi_profile_set,
};

static int hqwi_profile_notify(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct hqwi_data *data = container_of(nb, struct hqwi_data, notifier);

	if (action != BITLAND_NOTIFY_PLATFORM_PROFILE)
		return NOTIFY_DONE;

	platform_profile_notify(data->pp_dev);
	return NOTIFY_OK;
}

static int hqwi_probe(struct wmi_device *wdev, const void *context)
{
	struct device *dev = &wdev->dev;
	struct hqwi_data *data;
	acpi_handle ec;

	if (!dmi_first_match(hqwi_dmi_table))
		return -ENODEV;

	ec = ec_get_handle();
	if (!ec || !acpi_has_method(ec, "ECRD") || !acpi_has_method(ec, "ECWT") ||
	    !acpi_has_method(ec, "FUNR") || !acpi_has_method(ec, "NTDP"))
		return -ENODEV;

	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	data->wdev = wdev;
	data->ec = ec;
	data->pp_dev = devm_platform_profile_register(dev, DRV_NAME, data, &hqwi_profile_ops);
	if (IS_ERR(data->pp_dev))
		return PTR_ERR(data->pp_dev);

	data->notifier.notifier_call = hqwi_profile_notify;
	return devm_bitland_mifs_register_notifier(dev, &data->notifier);
}

static const struct wmi_device_id hqwi_id_table[] = {
	{ HQWI_GUID },
	{}
};
MODULE_DEVICE_TABLE(wmi, hqwi_id_table);

static struct wmi_driver hqwi_driver = {
	.no_singleton = true,
	.driver = {
		.name = DRV_NAME,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = hqwi_id_table,
	.probe = hqwi_probe,
};
module_wmi_driver(hqwi_driver);

MODULE_AUTHOR("Miqi Zhang <tsubakui39@gmail.com>");
MODULE_DESCRIPTION("Huaqin HQWI platform profile driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("BITLAND_MIFS_WMI");
