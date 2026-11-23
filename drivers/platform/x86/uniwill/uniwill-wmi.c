// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Linux hotkey driver for Uniwill notebooks.
 *
 * Special thanks go to Pőcze Barnabás, Christoffer Sandberg and Werner Sembach
 * for supporting the development of this driver either through prior work or
 * by answering questions regarding the underlying WMI interface.
 *
 * Copyright (C) 2025 Armin Wolf <W_Armin@gmx.de>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/notifier.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/wmi.h>

#include "uniwill-wmi.h"

#define DRIVER_NAME		"uniwill-wmi"
#define UNIWILL_EVENT_GUID	"ABBC0F72-8EA1-11D1-00A0-C90629100000"

static BLOCKING_NOTIFIER_HEAD(uniwill_wmi_chain_head);

int devm_uniwill_wmi_register_notifier(struct device *dev, struct notifier_block *nb)
{
	return devm_blocking_notifier_chain_register(dev,
						     &uniwill_wmi_chain_head,
						     nb);
}

static void uniwill_wmi_notify(struct wmi_device *wdev, union acpi_object *obj)
{
	u32 value;
	int ret;

	if (obj->type != ACPI_TYPE_INTEGER)
		return;

	value = obj->integer.value;

	dev_dbg(&wdev->dev, "Received WMI event %u\n", value);

	ret = blocking_notifier_call_chain(&uniwill_wmi_chain_head, value, NULL);
	if (notifier_to_errno(ret) < 0)
		dev_err(&wdev->dev, "Failed to handle event %u\n", value);
}

#define UNIWILL_WMI_EC_METHOD		4
#define UNIWILL_WMI_EC_READ_OP		0x01
#define UNIWILL_WMI_EC_TEST_ADDR	0x043e
#define UNIWILL_WMI_EC_FAIL_MARKER	0xfe

/*
 * The EC WMI GUID is not unique either, so make sure that the EC actually
 * answers a read request before exposing it to the platform driver.
 */
static int uniwill_wmi_ec_read_test(void)
{
	u32 args[10] = { };
	u8 *bytes = (u8 *)args;
	struct acpi_buffer in = { .length = sizeof(args), .pointer = args };
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *obj;
	acpi_status status;
	int ret = 0;

	bytes[0] = UNIWILL_WMI_EC_TEST_ADDR & 0xff;
	bytes[1] = UNIWILL_WMI_EC_TEST_ADDR >> 8;
	bytes[5] = UNIWILL_WMI_EC_READ_OP;

	status = wmi_evaluate_method(UNIWILL_WMI_EC_GUID, 0, UNIWILL_WMI_EC_METHOD,
				     &in, &out);
	obj = out.pointer;
	if (ACPI_FAILURE(status) || !obj || obj->type != ACPI_TYPE_BUFFER ||
	    obj->buffer.length < 1)
		ret = -EIO;
	else if (obj->buffer.length >= 4 &&
		 obj->buffer.pointer[0] == UNIWILL_WMI_EC_FAIL_MARKER &&
		 obj->buffer.pointer[1] == UNIWILL_WMI_EC_FAIL_MARKER &&
		 obj->buffer.pointer[2] == UNIWILL_WMI_EC_FAIL_MARKER &&
		 obj->buffer.pointer[3] == UNIWILL_WMI_EC_FAIL_MARKER)
		ret = -EIO;

	kfree(obj);

	return ret;
}

static void uniwill_wmi_unregister_platform_device(void *data)
{
	platform_device_unregister(data);
}

static int uniwill_wmi_probe(struct wmi_device *wdev, const void *context)
{
	struct uniwill_wmi_platform_data pdata = { .read_only = true };
	struct platform_device *pdev;

	if (!wmi_has_guid(UNIWILL_WMI_EC_GUID))
		return 0;

	/* Prefer the ACPI EC interface whenever the BIOS provides it. */
	if (acpi_dev_present("INOU0000", NULL, -1))
		return 0;

	if (uniwill_wmi_ec_read_test() < 0)
		return 0;

	pdev = platform_device_register_data(&wdev->dev, UNIWILL_PLATFORM_NAME,
					     PLATFORM_DEVID_AUTO, &pdata,
					     sizeof(pdata));
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	return devm_add_action_or_reset(&wdev->dev,
					uniwill_wmi_unregister_platform_device,
					pdev);
}

/*
 * We cannot fully trust this GUID since Uniwill just copied the WMI GUID
 * from the Windows driver example, and others probably did the same.
 *
 * Because of this we cannot use this WMI GUID for autoloading. Instead the
 * associated driver will be registered manually after matching a DMI table.
 */
static const struct wmi_device_id uniwill_wmi_id_table[] = {
	{ UNIWILL_EVENT_GUID, NULL },
	{ }
};

static struct wmi_driver uniwill_wmi_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = uniwill_wmi_id_table,
	.min_event_size = sizeof(u32),
	.probe = uniwill_wmi_probe,
	.notify = uniwill_wmi_notify,
	.no_singleton = true,
};

int __init uniwill_wmi_register_driver(void)
{
	return wmi_driver_register(&uniwill_wmi_driver);
}

void __exit uniwill_wmi_unregister_driver(void)
{
	wmi_driver_unregister(&uniwill_wmi_driver);
}
