// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Lenovo TLMI platform settings WMI interface driver.
 *
 * Read in the WMI platform settings and their properties.
 * Platform settings behave identically to regular BIOS settings
 * but are less commonly used and may not have a matching entry
 * in the BIOS menu.
 *
 * This driver supports the "Common WMI" approach implemented on
 * Thinkpad, ThinkStation & ThinkCenter from 2027 onwards.
 *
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

#define TLMI_PLATFORM_SETTINGS_COUNT 32
#define PLATFORM_ENTRIES 5

void tlmi_platform_release_setting(struct tlmi_platform_setting *setting)
{
	if (setting) {
		list_del(&setting->node);
		kfree(setting->name);
		kfree(setting->display_name);
		kfree(setting->possible_values);
		kfree(setting->current_value);
		kfree(setting);
	}
}
EXPORT_SYMBOL_NS_GPL(tlmi_platform_release_setting, "TLMI-PLATFORM");

static int tlmi_platform_sanitize(const union acpi_object *obj, bool *valid)
{
	int i;

	if (obj->type != ACPI_TYPE_PACKAGE)
		return -EINVAL;

	if (obj->package.count < PLATFORM_ENTRIES)
		return -EIO;

	/* First four entries should all be strings */
	for (i = 0; i < 4; i++) {
		if (obj->package.elements[i].type != ACPI_TYPE_STRING)
			return -EIO;
		/* Check for empty string */
		if (!obj->package.elements[i].string.pointer[0]) {
			/* first entry means empty slot. Later is invalid data */
			return i == 0 ? 0 : -EIO;
		}
	}
	/* Remaining entry is an integer */
	if (obj->package.elements[4].type != ACPI_TYPE_INTEGER)
		return -EIO;

	*valid = true;
	return 0;
}

static int tlmi_platform_create_setting(int item, struct think_lmi *td,
					struct wmi_device *wdev)
{
	struct tlmi_platform_setting *setting;
	union acpi_object *obj __free(kfree) = NULL;
	bool valid = false;
	int ret;

	obj = wmidev_block_query(wdev, item);
	if (!obj)
		return 0; /* ignore invalid entries */

	/* Confirm we have a valid item */
	ret = tlmi_platform_sanitize(obj, &valid);
	if (!valid) {
		if (ret)
			pr_info("tlmi_platform: Incorrectly formatted platform entry %d\n", item);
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

	char *display_name __free(kfree) = kstrdup(obj->package.elements[3].string.pointer,
						   GFP_KERNEL);
	if (!display_name)
		return -ENOMEM;

	setting = kzalloc_obj(*setting);
	if (!setting)
		return -ENOMEM;

	setting->index = item;
	setting->name = no_free_ptr(name);
	setting->current_value = no_free_ptr(current_value);
	setting->possible_values = no_free_ptr(possible_values);
	setting->display_name = no_free_ptr(display_name);
	setting->on_reboot = obj->package.elements[4].integer.value ? true : false;
	setting->wdev = td->config_wdev;

	list_add(&setting->node, &td->platform_settings);

	return 0;
}

static int tlmi_platform_component_bind(struct device *platform_dev, struct device *config_dev,
					void *d)
{
	struct wmi_device *wdev = to_wmi_device(platform_dev);
	struct tlmi_platform_setting *p, *np;
	struct think_lmi *td = d;
	int i, ret = 0;

	td->platform_settings_support = true;
	INIT_LIST_HEAD(&td->platform_settings);

	/* Probe for platform settings */
	for (i = 0; i < TLMI_PLATFORM_SETTINGS_COUNT; ++i) {
		ret = tlmi_platform_create_setting(i, td, wdev);
		if (ret)
			break;
	}
	if (ret) { /* Clean up after any failures */
		list_for_each_entry_safe(p, np, &td->platform_settings, node)
			tlmi_platform_release_setting(p);
	}
	return ret;
}

static void tlmi_platform_component_unbind(struct device *platform_dev, struct device *config_dev,
					   void *d)
{
	struct tlmi_platform_setting *p, *np;
	struct think_lmi *td = d;

	/* This should not be needed - but make sure settings list is clear */
	list_for_each_entry_safe(p, np, &td->platform_settings, node)
		tlmi_platform_release_setting(p);
}

static const struct component_ops tlmi_platform_component_ops = {
	.bind = tlmi_platform_component_bind,
	.unbind = tlmi_platform_component_unbind,
};

static int tlmi_platform_probe(struct wmi_device *wdev, const void *context)
{
	return component_add(&wdev->dev, &tlmi_platform_component_ops);
}

static void tlmi_platform_remove(struct wmi_device *wdev)
{
	component_del(&wdev->dev, &tlmi_platform_component_ops);
}

static const struct wmi_device_id tlmi_platform_id_table[] = {
	{ TLMI_PLATFORM_GUID, NULL },
	{}
};

static struct wmi_driver tlmi_platform_driver = {
	.driver = {
		.name = "tlmi-platform",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tlmi_platform_id_table,
	.probe = tlmi_platform_probe,
	.remove = tlmi_platform_remove,
	.no_singleton = true,
};

static int tlmi_platform_match(struct device *dev, void *type)
{
	return (dev->driver == &tlmi_platform_driver.driver);
}

void tlmi_platform_match_add(struct device *master, struct component_match **matchptr)
{
	component_match_add(master, matchptr, tlmi_platform_match, NULL);
}
EXPORT_SYMBOL_NS_GPL(tlmi_platform_match_add, "TLMI-PLATFORM");

module_wmi_driver(tlmi_platform_driver);

MODULE_DEVICE_TABLE(wmi, tlmi_platform_id_table);
MODULE_AUTHOR("Mark Pearson <mpearson-lenovo@squebb.ca>");
MODULE_DESCRIPTION("ThinkLMI Platform settings WMI Driver");
MODULE_LICENSE("GPL");

