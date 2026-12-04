// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Lenovo TLMI configuration WMI Data Block driver.
 *
 * Main controller for the tlmi-* suite of drivers.
 * Provides ability to set and save BIOS settings.
 *
 * This driver supports the "Common WMI" approach implemented on
 * Thinkpad, ThinkStation & ThinkCenter from 2027 onwards.
 */

#include <linux/component.h>
#include <linux/device.h>
#include <linux/dev_printk.h>
#include <linux/err.h>
#include <linux/firmware_attributes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mutex_types.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/wmi.h>
#include "think-lmi.h"

#define TLMI_CONFIG_GUID "816E5C9E-3E99-4385-AA5A-7353E14B781B"

/* Method IDS for configuration GUID */
#define SET_ID          1
#define SAVE_ID         2

static int tlmi_config_bind(struct device *dev)
{
	struct think_lmi *td = dev_get_drvdata(dev);
	int ret;

	/* Triggers the bind callbacks for registered sub-components */
	ret = component_bind_all(dev, td);
	return ret;
}

static void tlmi_config_unbind(struct device *dev)
{
	struct think_lmi *td = dev_get_drvdata(dev);

	component_unbind_all(dev, td);
}

static const struct component_master_ops aggregate_ops = {
	.bind   = tlmi_config_bind,
	.unbind = tlmi_config_unbind,
};

static int tlmi_config_probe(struct wmi_device *wdev, const void *context)
{
	struct component_match *match = NULL;
	guid_t tlmi_attr_guid;
	struct think_lmi *td;
	int ret;

	guid_parse(TLMI_ATTRIBUTE_GUID, &tlmi_attr_guid);

	/* At minimum need to support BIOS settings */
	if (!wmidev_exists(&tlmi_attr_guid))
		return -EOPNOTSUPP;

	td = devm_kzalloc(&wdev->dev, sizeof(struct think_lmi), GFP_KERNEL);
	if (!td)
		return -ENOMEM;

	td->config_wdev = wdev;
	dev_set_drvdata(&wdev->dev, td);

	td->class_dev = device_create(&firmware_attributes_class, NULL, MKDEV(0, 0),
				      NULL, "%s", "tlmi");
	if (IS_ERR(td->class_dev))
		return PTR_ERR(td->class_dev);
	dev_set_drvdata(td->class_dev, td);

	/* Register the other components */
	tlmi_attr_match_add(&wdev->dev, &match);

	ret = component_master_add_with_match(&wdev->dev, &aggregate_ops, match);
	if (ret)
		device_unregister(td->class_dev);

	return ret;
}

static void tlmi_config_remove(struct wmi_device *wdev)
{
	struct think_lmi *td = dev_get_drvdata(&wdev->dev);

	component_master_del(&wdev->dev, &aggregate_ops);
	device_unregister(td->class_dev);
}

static const struct wmi_device_id tlmi_config_id_table[] = {
	{ TLMI_CONFIG_GUID, NULL },
	{}
};

static struct wmi_driver tlmi_config_driver = {
	.driver = {
		.name = "tlmi-config",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tlmi_config_id_table,
	.probe = tlmi_config_probe,
	.remove = tlmi_config_remove,
	.no_singleton = true,
};

module_wmi_driver(tlmi_config_driver);

MODULE_IMPORT_NS("TLMI-ATTR");
MODULE_DEVICE_TABLE(wmi, tlmi_config_id_table);
MODULE_AUTHOR("Mark Pearson <mpearson-lenovo@squebb.ca>");
MODULE_DESCRIPTION("TLMI Config WMI Driver");
MODULE_LICENSE("GPL");
