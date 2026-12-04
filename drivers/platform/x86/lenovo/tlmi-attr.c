// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Lenovo TLMI attributes WMI interface driver.
 *
 * Read in the WMI configureable BIOS settings and their properties.
 *
 * This driver supports the "Common WMI" approach implemented on
 * Thinkpad, ThinkStation & ThinkCenter from 2027 onwards.
 */

#include <linux/acpi.h>
#include <linux/cleanup.h>
#include <linux/component.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/kdev_t.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/string_helpers.h>
#include <linux/types.h>
#include <linux/wmi.h>
#include "think-lmi.h"

void tlmi_attr_release_setting(struct tlmi_attr_setting *setting)
{
	if (setting) {
		list_del(&setting->node);
		kfree(setting->name);
		kfree(setting->display_name);
		kfree(setting->possible_values);
		kfree(setting->current_value);
		kfree(setting->factory_default);
		kfree(setting);
	}
}
EXPORT_SYMBOL_NS_GPL(tlmi_attr_release_setting, "TLMI-ATTR");

#define ATTRDATA_ENTRIES 8 /*number of entries returned from BIOS */

static int tlmi_attr_sanitize(const union acpi_object *obj, bool *valid)
{
	int i;

	if (obj->type != ACPI_TYPE_PACKAGE)
		return -EINVAL;

	if (obj->package.count < ATTRDATA_ENTRIES)
		return -EIO;

	/* First six entries should all be valid strings */
	for (i = 0; i < 6; i++) {
		if (obj->package.elements[i].type != ACPI_TYPE_STRING)
			return -EIO;
		if (!obj->package.elements[i].string.pointer[0]) {
			/* If first entry empty, this is just an empty slot */
			return i == 0 ? 0 : -EIO;
		}
	}
	/* Remaining two are integers */
	if (obj->package.elements[6].type != ACPI_TYPE_INTEGER)
		return -EIO;
	if (obj->package.elements[7].type != ACPI_TYPE_INTEGER)
		return -EIO;

	*valid = true;
	return 0;
}

static int tlmi_attr_create_setting(int item, struct think_lmi *td, struct wmi_device *wdev)
{
	struct tlmi_attr_setting *setting;
	union acpi_object *obj __free(kfree) = NULL;
	bool valid = false;
	int ret;

	obj = wmidev_block_query(wdev, item);
	if (!obj)
		return 0; /* No valid entry here */

	/* Confirm we have a valid item */
	ret = tlmi_attr_sanitize(obj, &valid);
	if (!valid) {
		if (ret)
			pr_info("tlmi-attr: Incorrectly formatted entry %d\n", item);
		return 0; /* Skip this entry */
	}

	char *name __free(kfree) = kstrdup(obj->package.elements[0].string.pointer, GFP_KERNEL);
	if (!name)
		return -ENOMEM;

	char *current_value __free(kfree) = kstrdup(obj->package.elements[1].string.pointer,
						    GFP_KERNEL);
	if (!current_value)
		return -ENOMEM;

	char *possible_values __free(kfree) = kstrdup(obj->package.elements[2].string.pointer,
						      GFP_KERNEL);
	if (!possible_values)
		return -ENOMEM;

	char *factory_default __free(kfree) = kstrdup(obj->package.elements[3].string.pointer,
						      GFP_KERNEL);
	if (!factory_default)
		return -ENOMEM;

	char *display_name __free(kfree) = kstrdup(obj->package.elements[5].string.pointer,
						   GFP_KERNEL);
	if (!display_name)
		return -ENOMEM;

	setting = kzalloc_obj(*setting);
	if (!setting)
		return -ENOMEM;

	setting->index = item;
	setting->access_level = obj->package.elements[6].integer.value;
	setting->read_only = obj->package.elements[7].integer.value ? true : false;
	setting->name = no_free_ptr(name);
	setting->current_value = no_free_ptr(current_value);
	setting->possible_values = no_free_ptr(possible_values);
	setting->factory_default = no_free_ptr(factory_default);
	setting->display_name = no_free_ptr(display_name);
	setting->wdev = td->config_wdev; /* Used to set attributes */

	list_add(&setting->node, &td->settings);
	return 0;
}

static int tlmi_attr_component_bind(struct device *attr_dev, struct device *config_dev,
				    void *d)
{
	struct wmi_device *wdev = dev_get_drvdata(attr_dev);
	struct tlmi_attr_setting *attr, *na;
	struct think_lmi *td = d;
	int i, ret = 0;

	INIT_LIST_HEAD(&td->settings);
	/*
	 * Try to find the number of valid settings of this machine
	 * and use it to create sysfs attributes.
	 */
	for (i = 0; i < TLMI_SETTINGS_COUNT - 1; ++i) {
		ret = tlmi_attr_create_setting(i, td, wdev);
		if (ret)
			break;
	}
	if (ret) { /* Clean up as unbind will not be called */
		list_for_each_entry_safe(attr, na, &td->settings, node)
			tlmi_attr_release_setting(attr);
	}
	return ret;
}

static void tlmi_attr_component_unbind(struct device *attr_dev, struct device *config_dev,
				       void *d)
{
	struct tlmi_attr_setting *attr, *na;
	struct think_lmi *td = d;

	/* This should not be needed - but make sure settings list is clear */
	list_for_each_entry_safe(attr, na, &td->settings, node)
		tlmi_attr_release_setting(attr);
}

static const struct component_ops tlmi_attr_component_ops = {
	.bind = tlmi_attr_component_bind,
	.unbind = tlmi_attr_component_unbind,
};

static int tlmi_attr_probe(struct wmi_device *wdev, const void *context)
{
	dev_set_drvdata(&wdev->dev, wdev);
	return component_add(&wdev->dev, &tlmi_attr_component_ops);
}

static void tlmi_attr_remove(struct wmi_device *wdev)
{
	component_del(&wdev->dev, &tlmi_attr_component_ops);
}

static const struct wmi_device_id tlmi_attr_id_table[] = {
	{ TLMI_ATTRIBUTE_GUID, NULL },
	{}
};

static struct wmi_driver tlmi_attr_driver = {
	.driver = {
		.name = "tlmi-attr",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tlmi_attr_id_table,
	.probe = tlmi_attr_probe,
	.remove = tlmi_attr_remove,
	.no_singleton = true,
};

static int tlmi_attr_match(struct device *dev, void *type)
{
	return (dev->driver == &tlmi_attr_driver.driver);
}

void tlmi_attr_match_add(struct device *master, struct component_match **matchptr)
{
	component_match_add(master, matchptr, tlmi_attr_match, NULL);
}
EXPORT_SYMBOL_NS_GPL(tlmi_attr_match_add, "TLMI-ATTR");

module_wmi_driver(tlmi_attr_driver);

MODULE_DEVICE_TABLE(wmi, tlmi_attr_id_table);
MODULE_AUTHOR("Mark Pearson <mpearson-lenovo@squebb.ca>");
MODULE_DESCRIPTION("TLMI Attributes WMI Driver");
MODULE_LICENSE("GPL");
