// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Lenovo ThinkLMI authentication data WMI interface driver.
 *
 * Read in the WMI authentication settings and their properties.
 *
 * This driver supports the "Common WMI" approach implemented on
 * Thinkpad, ThinkStation & ThinkCenter from 2027 onwards.
 */

#include <linux/cleanup.h>
#include <linux/component.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/wmi.h>
#include "think-lmi.h"

#define AUTHDATA_ENTRIES 15 /*number of entries returned from BIOS */

static int tlmi_authdata_sanitize(const union acpi_object *obj)
{
	int i;

	/*Scan through query result and check it's sane*/
	if (obj->type != ACPI_TYPE_PACKAGE)
		return -EINVAL;

	if (obj->package.count < AUTHDATA_ENTRIES)
		return -EIO;

	for (i = 0; i < AUTHDATA_ENTRIES; i++) {
		/* Every entry is an integer which makes this easy */
		if (obj->package.elements[i].type != ACPI_TYPE_INTEGER)
			return -EIO;
	}
	return 0;
}

/* Get password settings from BIOS */
static int tlmi_authdata_get(struct wmi_device *wdev, struct think_lmi *td)
{
	const union acpi_object *obj __free(kfree) = NULL;
	int ret;

	obj = wmidev_block_query(wdev, 0);
	if (!obj)
		return -EIO;

	ret = tlmi_authdata_sanitize(obj);
	if (ret)
		return ret;

	td->pwdcfg.core.password_state = obj->package.elements[0].integer.value;
	td->pwdcfg.core.min_length = obj->package.elements[1].integer.value;
	td->pwdcfg.core.max_length = obj->package.elements[2].integer.value;
	td->pwdcfg.authdata.strong_password = obj->package.elements[3].integer.value;
	td->pwdcfg.core.supported_encodings = obj->package.elements[4].integer.value;
	td->pwdcfg.core.supported_keyboard = obj->package.elements[5].integer.value;
	td->pwdcfg.ext.hdd_user_password = obj->package.elements[6].integer.value;
	td->pwdcfg.ext.hdd_master_password = obj->package.elements[7].integer.value;
	td->pwdcfg.ext.nvme_user_password = obj->package.elements[8].integer.value;
	td->pwdcfg.ext.nvme_master_password = obj->package.elements[9].integer.value;
	td->pwdcfg.authdata.deploy_mode = obj->package.elements[10].integer.value;
	td->pwdcfg.authdata.sys_mgr_pwd_ctrl = obj->package.elements[11].integer.value;
	td->pwdcfg.authdata.power_on_pwd_ctrl = obj->package.elements[12].integer.value;
	td->pwdcfg.authdata.storage_pwd_ctrl = obj->package.elements[13].integer.value;
	td->pwdcfg.authdata.sys_mgr_setup_ctrl = obj->package.elements[14].integer.value;

	if (WARN_ON(td->pwdcfg.core.max_length >= TLMI_PWD_BUFSIZE))
		td->pwdcfg.core.max_length = TLMI_PWD_BUFSIZE - 1;
	if (WARN_ON(td->pwdcfg.core.min_length > td->pwdcfg.core.max_length))
		td->pwdcfg.core.min_length = td->pwdcfg.core.max_length;

	return 0;
}

static int tlmi_authdata_component_bind(struct device *authdata_dev, struct device *config_dev,
					void *d)
{
	struct wmi_device *wdev = dev_get_drvdata(authdata_dev);
	struct think_lmi *td = d;

	return tlmi_authdata_get(wdev, td);
}

static const struct component_ops tlmi_authdata_component_ops = {
	.bind = tlmi_authdata_component_bind,
};

static int tlmi_authdata_probe(struct wmi_device *wdev, const void *context)
{
	dev_set_drvdata(&wdev->dev, wdev);

	return component_add(&wdev->dev, &tlmi_authdata_component_ops);
}

static void tlmi_authdata_remove(struct wmi_device *wdev)
{
	component_del(&wdev->dev, &tlmi_authdata_component_ops);
}

static const struct wmi_device_id tlmi_authdata_id_table[] = {
	{ TLMI_AUTHENTICATION_DATA_GUID, NULL },
	{}
};

static struct wmi_driver tlmi_authdata_driver = {
	.driver = {
		.name = "tlmi-authdata",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tlmi_authdata_id_table,
	.probe = tlmi_authdata_probe,
	.remove = tlmi_authdata_remove,
	.no_singleton = true,
};

static int tlmi_authdata_match(struct device *dev, void *type)
{
	return (dev->driver == &tlmi_authdata_driver.driver);
}

void tlmi_authdata_match_add(struct device *master, struct component_match **matchptr)
{
	component_match_add(master, matchptr, tlmi_authdata_match, NULL);
}
EXPORT_SYMBOL_NS_GPL(tlmi_authdata_match_add, "TLMI-AUTHDATA");

module_wmi_driver(tlmi_authdata_driver);

MODULE_DEVICE_TABLE(wmi, tlmi_authdata_id_table);
MODULE_AUTHOR("Mark Pearson <mpearson-lenovo@squebb.ca>");
MODULE_DESCRIPTION("ThinkLMI Authentication Data WMI Driver");
MODULE_LICENSE("GPL");
