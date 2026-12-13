/* SPDX-License-Identifier: GPL-2.0 */

#ifndef GPIOLIB_SWNODE_H
#define GPIOLIB_SWNODE_H

struct device;
struct fwnode_handle;
struct fwnode_reference_args;
struct gpio_desc;
struct gpio_device;

struct gpio_desc *swnode_find_gpio(struct device *consumer,
				   struct fwnode_handle *fwnode,
				   const char *con_id, unsigned int idx,
				   unsigned long *flags);
int swnode_gpio_count(const struct fwnode_handle *fwnode, const char *con_id);
struct gpio_device *
swnode_gpio_device_find_by_reference(const struct fwnode_handle *fwnode,
				     const char *propname,
				     struct fwnode_reference_args *args,
				     unsigned int *offset,
				     unsigned long *lflags);

#endif /* GPIOLIB_SWNODE_H */
