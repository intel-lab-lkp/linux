// SPDX-License-Identifier: GPL-2.0+
/*
 * Software Node helpers for the GPIO API
 *
 * Copyright 2022 Google LLC
 */

#define pr_fmt(fmt) "gpiolib: swnode: " fmt

#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/fwnode.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/printk.h>
#include <linux/property.h>
#include <linux/string.h>

#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/property.h>

#include "gpiolib.h"
#include "gpiolib-swnode.h"

static struct gpio_device *
swnode_get_gpio_device(const struct fwnode_reference_args *args,
		       u64 *offset, u64 *flags)
{
	const struct software_node *gdev_node;
	struct gpio_device *gdev;

	gdev_node = to_software_node(args->fwnode);
	/*
	 * Check for a special node that identifies undefined GPIOs, this is
	 * primarily used as a key for internal chip selects in SPI bindings.
	 */
	if (IS_ENABLED(CONFIG_GPIO_SWNODE_UNDEFINED) &&
	    gdev_node == &swnode_gpio_undefined)
		return ERR_PTR(-ENOENT);

	switch (args->nargs) {
	case 2:
		gdev = gpio_device_find_by_fwnode(args->fwnode);
		*offset = args->args[0];
		*flags = args->args[1];
		break;
	case 3:
		if (args->args[0] > U16_MAX)
			return ERR_PTR(-EINVAL);
		gdev = gpio_device_find_by_fwnode_and_bank(args->fwnode,
							   args->args[0]);
		*offset = args->args[1];
		*flags = args->args[2];
		break;
	default:
		return ERR_PTR(-EINVAL);
	}

	return gdev ?: ERR_PTR(-EPROBE_DEFER);
}

static int swnode_gpio_get_reference(const struct fwnode_handle *fwnode,
				     const char *propname, unsigned int idx,
				     struct fwnode_reference_args *args)
{
	/*
	 * Pass 0 so software_node_get_reference_args() returns the stored
	 * argument count (2 cells for offset/flags or 3 cells for
	 * bank/offset/flags) without falling back to fwnode->secondary.
	 */
	return fwnode_call_int_op(fwnode, get_reference_args, propname,
				  NULL, 0, idx, args);
}

struct gpio_desc *swnode_find_gpio(struct fwnode_handle *fwnode,
				   const char *con_id, unsigned int idx,
				   unsigned long *flags)
{
	struct fwnode_reference_args args = { };
	const struct software_node *swnode;
	struct gpio_desc *desc;
	u64 offset, lflags;
	char propname[32]; /* 32 is max size of property name */
	int ret = 0;

	swnode = to_software_node(fwnode);
	if (!swnode)
		return ERR_PTR(-EINVAL);

	for_each_gpio_property_name(propname, con_id) {
		ret = swnode_gpio_get_reference(fwnode, propname, idx, &args);
		if (ret == 0)
			break;
		if (ret == -ENOTCONN)
			/*
			 * -ENOTCONN for a software node reference lookup means
			 *  that a remote struct software_node exists but has
			 *  not yet been registered as a firmware node. Defer
			 *  until this happens.
			 */
			return ERR_PTR(-EPROBE_DEFER);
	}
	if (ret) {
		pr_debug("%s: can't parse '%s' property of node '%pfwP[%d]'\n",
			__func__, propname, fwnode, idx);
		return ERR_PTR(ret);
	}

	struct gpio_device *gdev __free(gpio_device_put) =
				swnode_get_gpio_device(&args, &offset, &lflags);
	fwnode_handle_put(args.fwnode);
	if (IS_ERR(gdev))
		return ERR_CAST(gdev);

	if (offset >= gdev->ngpio)
		return ERR_PTR(-EINVAL);

	desc = gpio_device_get_desc(gdev, offset);
	*flags = lflags; /* We expect native GPIO flags */

	pr_debug("%s: parsed '%s' property of node '%pfwP[%d]' - status (%d)\n",
		 __func__, propname, fwnode, idx, PTR_ERR_OR_ZERO(desc));

	return desc;
}

/**
 * swnode_gpio_count - count the GPIOs associated with a device / function
 * @fwnode:	firmware node of the GPIO consumer, can be %NULL for
 *		system-global GPIOs
 * @con_id:	function within the GPIO consumer
 *
 * Returns:
 * The number of GPIOs associated with a device / function or %-ENOENT,
 * if no GPIO has been assigned to the requested function.
 */
int swnode_gpio_count(const struct fwnode_handle *fwnode, const char *con_id)
{
	struct fwnode_reference_args args;
	char propname[32];
	int count;

	/*
	 * This is not very efficient, but GPIO lists usually have only
	 * 1 or 2 entries.
	 */
	for_each_gpio_property_name(propname, con_id) {
		count = 0;
		while (swnode_gpio_get_reference(fwnode, propname, count, &args) == 0) {
			fwnode_handle_put(args.fwnode);
			count++;
		}
		if (count)
			return count;
	}

	return -ENOENT;
}

struct gpio_device *
swnode_gpio_device_find_by_reference(const struct fwnode_handle *fwnode,
				     const char *propname,
				     struct fwnode_reference_args *args,
				     unsigned int *offset,
				     unsigned long *lflags)
{
	struct fwnode_reference_args ref_args = { };
	u64 hwnum, flags;
	int ret;

	if (!is_software_node(fwnode))
		return ERR_PTR(-EINVAL);

	ret = swnode_gpio_get_reference(fwnode, propname, 0, &ref_args);
	if (ret == -ENOTCONN)
		return ERR_PTR(-EPROBE_DEFER);
	if (ret)
		return ERR_PTR(ret);

	struct fwnode_handle *provider __free(fwnode_handle) = ref_args.fwnode;

	struct gpio_device *gdev __free(gpio_device_put) =
		swnode_get_gpio_device(&ref_args, &hwnum, &flags);
	if (IS_ERR(gdev))
		return ERR_CAST(gdev);

	if (hwnum >= gdev->ngpio)
		return ERR_PTR(-EINVAL);

	if (offset)
		*offset = hwnum;
	if (lflags)
		*lflags = flags;
	if (args) {
		*args = ref_args;
		args->fwnode = no_free_ptr(provider);
	}

	return no_free_ptr(gdev);
}

#if IS_ENABLED(CONFIG_GPIO_SWNODE_UNDEFINED)
/*
 * A special node that identifies undefined GPIOs, this is primarily used as
 * a key for internal chip selects in SPI bindings.
 */
const struct software_node swnode_gpio_undefined = {
	.name = "swnode-gpio-undefined",
};
EXPORT_SYMBOL_NS_GPL(swnode_gpio_undefined, "GPIO_SWNODE");

static int __init swnode_gpio_init(void)
{
	int ret;

	ret = software_node_register(&swnode_gpio_undefined);
	if (ret < 0)
		pr_err("failed to register swnode: %d\n", ret);

	return ret;
}
subsys_initcall(swnode_gpio_init);

static void __exit swnode_gpio_cleanup(void)
{
	software_node_unregister(&swnode_gpio_undefined);
}
__exitcall(swnode_gpio_cleanup);
#endif
