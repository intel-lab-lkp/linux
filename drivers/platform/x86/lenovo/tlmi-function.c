// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Lenovo TLMI function settings WMI interface driver.
 *
 * Read in the WMI function settings and their properties.
 * Function settings are attributes that take effect immediately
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
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/string_helpers.h>
#include <linux/types.h>
#include <linux/wmi.h>
#include "think-lmi.h"

#define TLMI_FUNCTION_SETTINGS_COUNT 32
#define FUNCTION_ENTRIES 3

void tlmi_function_release_setting(struct tlmi_function_setting *setting)
{
	if (setting) {
		list_del(&setting->node);
		kfree(setting->name);
		kfree(setting->possible_values);
		kfree(setting->current_value);
		kfree(setting);
	}
}
EXPORT_SYMBOL_NS_GPL(tlmi_function_release_setting, "TLMI-FUNCTION");

static int tlmi_function_sanitize(const union acpi_object *obj, bool *valid)
{
	int i;

	if (obj->type != ACPI_TYPE_PACKAGE)
		return -EINVAL;

	if (obj->package.count < FUNCTION_ENTRIES)
		return -EIO;

	/* All entries are strings */
	for (i = 0; i < FUNCTION_ENTRIES; i++) {
		if (obj->package.elements[i].type != ACPI_TYPE_STRING)
			return -EIO;
		if (!obj->package.elements[i].string.pointer[0]) {
			/* first entry means empty slot. Later is invalid data */
			return i == 0 ? 0 : -EIO;
		}
	}

	*valid = true;
	return 0;
}

static int tlmi_function_create_setting(int item, struct think_lmi *td,
					struct wmi_device *wdev)
{
	struct tlmi_function_setting *setting;
	union acpi_object *obj __free(kfree) = NULL;
	bool valid = false;
	int ret;

	obj = wmidev_block_query(wdev, item);
	if (!obj)
		return 0; /* ignore invalid entries */

	/* Confirm we have a valid item */
	ret = tlmi_function_sanitize(obj, &valid);
	if (!valid) {
		if (ret)
			pr_info("tlmi-function: Incorrectly formatted function entry %d\n", item);
		return 0; /* ignore malformed entries */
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

	setting = kzalloc_obj(*setting);
	if (!setting)
		return -ENOMEM;

	setting->index = item;
	setting->name = no_free_ptr(name);
	setting->current_value = no_free_ptr(current_value);
	setting->possible_values = no_free_ptr(possible_values);
	setting->wdev = td->config_wdev;

	list_add(&setting->node, &td->function_settings);
	return 0;
}

static int tlmi_function_component_bind(struct device *function_dev, struct device *config_dev,
					void *d)
{
	struct wmi_device *wdev = to_wmi_device(function_dev);
	struct tlmi_function_setting *f, *nf;
	struct think_lmi *td = d;
	int i, ret = 0;

	td->function_settings_support = true;
	INIT_LIST_HEAD(&td->function_settings);

	/* Probe for function settings */
	for (i = 0; i < TLMI_FUNCTION_SETTINGS_COUNT; ++i) {
		ret = tlmi_function_create_setting(i, td, wdev);
		if (ret)
			break;
	}
	if (ret) { /* Clean up after any failures */
		list_for_each_entry_safe(f, nf, &td->function_settings, node)
			tlmi_function_release_setting(f);
	}
	return ret;
}

static void tlmi_function_component_unbind(struct device *function_dev, struct device *config_dev,
					   void *d)
{
	struct tlmi_function_setting *f, *nf;
	struct think_lmi *td = d;

	/* This should not be needed - but make sure settings list is clear */
	list_for_each_entry_safe(f, nf, &td->function_settings, node)
		tlmi_function_release_setting(f);
}

static const struct component_ops tlmi_function_component_ops = {
	.bind = tlmi_function_component_bind,
	.unbind = tlmi_function_component_unbind,
};

static int tlmi_function_probe(struct wmi_device *wdev, const void *context)
{
	return component_add(&wdev->dev, &tlmi_function_component_ops);
}

static void tlmi_function_remove(struct wmi_device *wdev)
{
	component_del(&wdev->dev, &tlmi_function_component_ops);
}

static const struct wmi_device_id tlmi_function_id_table[] = {
	{ TLMI_FUNCTION_GUID, NULL },
	{}
};

static struct wmi_driver tlmi_function_driver = {
	.driver = {
		.name = "tlmi-function",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tlmi_function_id_table,
	.probe = tlmi_function_probe,
	.remove = tlmi_function_remove,
	.no_singleton = true,
};

static int tlmi_function_match(struct device *dev, void *type)
{
	return (dev->driver == &tlmi_function_driver.driver);
}

void tlmi_function_match_add(struct device *master, struct component_match **matchptr)
{
	component_match_add(master, matchptr, tlmi_function_match, NULL);
}
EXPORT_SYMBOL_NS_GPL(tlmi_function_match_add, "TLMI-FUNCTION");

module_wmi_driver(tlmi_function_driver);

MODULE_DEVICE_TABLE(wmi, tlmi_function_id_table);
MODULE_AUTHOR("Mark Pearson <mpearson-lenovo@squebb.ca>");
MODULE_DESCRIPTION("ThinkLMI Function settings WMI Driver");
MODULE_LICENSE("GPL");

