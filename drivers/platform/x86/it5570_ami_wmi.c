// SPDX-License-Identifier: GPL-2.0
/*
 * ITE IT5570 AMI WMI driver
 *
 * Currently supports power profile switching.
 *
 * Supported boards:
 * - Bosgame BeyondMax Series
 * - CORSAIR AI WORKSTATION 300
 * - FEVM FAEX9
 * - GMKTec EVO-X2S
 * - GMKTec M6 Ultra
 * - GMKTec NucBox EVO-T1
 * - GMKTec NucBox EVO-X2
 * - GMKTec NucBox K12
 * - GMKTec NucBox K15
 * - GMKTec NucBox K8
 * - GMKTec NucBox K9
 * - Six United AXB35-02
 *
 * Copyright (C) 2026 Stefan Kerkmann <s.kerkmann@pengutronix.de>.
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_profile.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/wmi.h>

#define IT5570_AMI_WMI_GUID "99D89064-8D50-42BB-BEA9-155B2E5D0FCD"
#define DRV_NAME "it5570_ami_wmi"

/*
 * WmiMethodId values derived from the DSDT ACPI table
 */
enum it5570_ami_wmi_method {
	IT5570_AMI_CMD_SET_POWER_MODE = 0x01,
	IT5570_AMI_CMD_GET_POWER_MODE = 0x02,
};

/* SetPowerMode / GetPowerMode values (WMAA Arg2) */
enum it5570_ami_power_mode {
	IT5570_AMI_POWER_MODE_BALANCED = 0,
	IT5570_AMI_POWER_MODE_PERFORMANCE = 1,
	IT5570_AMI_POWER_MODE_SILENT = 2,
};

struct it5570_ami_data {
	struct wmi_device *wdev;
};

struct it5570_ami_wmi_request {
	u8 command;
	u8 payload[2];
} __packed;

struct it5570_ami_wmi_response {
	u8 payload;
};

static bool it5570_ami_cmd_return_is_error(enum it5570_ami_wmi_method method,
					   u32 return_code)
{
	switch (method) {
	case IT5570_AMI_CMD_SET_POWER_MODE:
	case IT5570_AMI_CMD_GET_POWER_MODE:
		return return_code == 0xff;
	}

	return true;
}

static int it5570_ami_call(struct it5570_ami_data *data,
			   const struct it5570_ami_wmi_request *request,
			   struct it5570_ami_wmi_response *response)
{
	struct wmi_buffer in = { .length = sizeof(request->payload),
				 .data = (void *)&request->payload };
	struct wmi_buffer out_buf = {};
	int ret;

	ret = wmidev_invoke_method(data->wdev, 0, request->command, &in,
				   &out_buf, sizeof(u8));
	if (ret)
		return ret;

	u8 *result __free(kfree) = out_buf.data;

	if (it5570_ami_cmd_return_is_error(request->command, result[0]))
		return -EIO;

	if (response)
		response->payload = result[0];

	return 0;
}

static int it5570_ami_profile_get(struct device *dev,
				  enum platform_profile_option *profile)
{
	struct it5570_ami_data *data = dev_get_drvdata(dev);
	struct it5570_ami_wmi_request request = {
		.command = IT5570_AMI_CMD_GET_POWER_MODE,
	};
	struct it5570_ami_wmi_response response;
	int ret;

	ret = it5570_ami_call(data, &request, &response);
	if (ret)
		return ret;

	switch (response.payload) {
	case IT5570_AMI_POWER_MODE_SILENT:
		*profile = PLATFORM_PROFILE_QUIET;
		break;
	case IT5570_AMI_POWER_MODE_BALANCED:
		*profile = PLATFORM_PROFILE_BALANCED;
		break;
	case IT5570_AMI_POWER_MODE_PERFORMANCE:
		*profile = PLATFORM_PROFILE_PERFORMANCE;
		break;
	default:
		return -EIO;
	}

	return 0;
}

static int it5570_ami_profile_set(struct device *dev,
				  enum platform_profile_option profile)
{
	struct it5570_ami_data *data = dev_get_drvdata(dev);
	struct it5570_ami_wmi_request request = {
		.command = IT5570_AMI_CMD_SET_POWER_MODE,
	};
	int ret;

	switch (profile) {
	case PLATFORM_PROFILE_QUIET:
		request.payload[0] = IT5570_AMI_POWER_MODE_SILENT;
		break;
	case PLATFORM_PROFILE_BALANCED:
		request.payload[0] = IT5570_AMI_POWER_MODE_BALANCED;
		break;
	case PLATFORM_PROFILE_PERFORMANCE:
		request.payload[0] = IT5570_AMI_POWER_MODE_PERFORMANCE;
		break;
	default:
		return -EOPNOTSUPP;
	}

	ret = it5570_ami_call(data, &request, NULL);
	if (ret)
		return ret;

	return 0;
}

static int it5570_ami_profile_probe(void *drvdata, unsigned long *choices)
{
	set_bit(PLATFORM_PROFILE_QUIET, choices);
	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);

	return 0;
}

static const struct platform_profile_ops it5570_ami_profile_ops = {
	.probe = it5570_ami_profile_probe,
	.profile_get = it5570_ami_profile_get,
	.profile_set = it5570_ami_profile_set,
};

static const struct dmi_system_id it5570_ami_ids[] = {
	{
		/* GMKTec NucBox EVO-T1 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-T1"),
		},
	},
	{
		/* GMKTec NucBox EVO-X2 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_EVO-X2"),
		},
	},
	{
		/* GMKTec EVO-X2S */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "EVO-X2"),
		},
	},
	{
		/* GMKTec NucBox K8 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K8"),
		},
	},
	{
		/* GMKTec NucBox K9 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox K9"),
		},
	},
	{
		/* GMKTec NucBox K12 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "K12"),
		},
	},
	{
		/* GMKTec NucBox K15 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "NucBox_K15"),
		},
	},
	{
		/* GMKTec M6 Ultra */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "GMKtec"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "M6 Ultra"),
		},
	},
	{
		/* Bosgame BeyondMax Series */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "Bosgame"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "BeyondMax Series"),
		},
	},
	{
		/* Bosgame BeyondMax Series (alternate vendor string) */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "BOSGAME LIMITED"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "BeyondMax Series"),
		},
	},
	{
		/* FEVM FAEX9 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "FEVM"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "FAEX9"),
		},
	},
	{
		/* Six United AXB35-02 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "Six United Intelligent Tech. CO.,Ltd."),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "AXB35-02"),
		},
	},
	{
		/* CORSAIR AI WORKSTATION 300 */
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "CORSAIR"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "CORSAIR AI WORKSTATION 300"),
		},
	},
	{ }
};

static int it5570_ami_wmi_probe(struct wmi_device *wdev, const void *context)
{
	struct it5570_ami_data *drv_data;
	struct device *pp_dev;

	if (!dmi_check_system(it5570_ami_ids)) {
		dev_warn(&wdev->dev, "unknown board");
		return -ENODEV;
	}

	drv_data = devm_kzalloc_obj(&wdev->dev, *drv_data);
	if (!drv_data)
		return -ENOMEM;

	drv_data->wdev = wdev;

	pp_dev = devm_platform_profile_register(&wdev->dev, DRV_NAME, drv_data,
						&it5570_ami_profile_ops);
	return PTR_ERR_OR_ZERO(pp_dev);
}

static const struct wmi_device_id it5570_ami_wmi_ids[] = {
	{ .guid_string = IT5570_AMI_WMI_GUID, NULL },
	{}
};
MODULE_DEVICE_TABLE(wmi, it5570_ami_wmi_ids);

static struct wmi_driver it5570_ami_wmi_driver = {
	.driver = {
		.name = DRV_NAME,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = it5570_ami_wmi_ids,
	.no_singleton = true,
	.probe = it5570_ami_wmi_probe,
};
module_wmi_driver(it5570_ami_wmi_driver);

MODULE_AUTHOR("Stefan Kerkmann");
MODULE_DESCRIPTION("ITE IT5570 AMI WMI power mode interface");
MODULE_LICENSE("GPL");
