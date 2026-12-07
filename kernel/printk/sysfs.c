// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/console.h>
#include <linux/device.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include "internal.h"

static const struct class console_class = {
	.name = "console",
};

static bool console_class_registered;

/**
 * console_classdev_release - Release callback for console class devices
 *
 * @dev:	The device being released
 *
 * Called when the last reference to a console class device is dropped.
 * Frees the memory allocated for the device structure.
 */
static void console_classdev_release(struct device *dev)
{
	kfree(dev);
}

/**
 * console_register_device - Register a console's sysfs class device
 *
 * @con:	The console to register
 *
 * Creates a sysfs class device for the given console under /sys/class/console/.
 * This enables userspace access to per-console attributes.
 *
 * If called before the console class is registered (during early boot),
 * this function returns early and the device will be registered later
 * by console_setup_class().
 */
void console_register_device(struct console *con)
{
	/*
	 * We might be called from register_console() before the class is
	 * registered. If that happens, we'll take care of it in
	 * printk_late_init.
	 */
	if (!console_class_registered)
		return;

	if (WARN_ON(con->classdev))
		return;

	con->classdev = kzalloc_obj(*con->classdev);
	if (!con->classdev)
		return;

	device_initialize(con->classdev);
	con->classdev->release = console_classdev_release;
	con->classdev->class = &console_class;
	dev_set_drvdata(con->classdev, con);
	if (dev_set_name(con->classdev, "%s%d", con->name, con->index)) {
		put_device(con->classdev);
		con->classdev = NULL;
		return;
	}

	/*
	 * This class device exists solely to expose attributes and does not
	 * control physical power states. Power is managed by the
	 * underlying hardware device. Disable PM entirely to prevent the
	 * creation of confusing and unused power sysfs attributes.
	 */
	device_set_pm_not_required(con->classdev);

	if (device_add(con->classdev)) {
		put_device(con->classdev);
		con->classdev = NULL;
	}
}

/**
 * console_setup_class - Initialize the console sysfs class
 *
 * Registers the console class with sysfs and creates class devices for all
 * currently registered consoles. Called during late init after sysfs is
 * available.
 *
 * Consoles registered before this function is called will have their class
 * devices created here. Consoles registered afterwards will have their
 * devices created by console_register_device() during register_console().
 */
void console_setup_class(void)
{
	struct console *con;
	int cookie;
	int err;

	/*
	 * printk exists for the lifetime of the kernel, it cannot be unloaded,
	 * so we should never end up back in here.
	 */
	if (WARN_ON(console_class_registered))
		return;

	err = class_register(&console_class);
	if (err) {
		pr_err("console: failed to register class: %pe\n", ERR_PTR(err));
		return;
	}

	/*
	 * Set the flag and walk the list under console_list_lock().
	 * register_console() adds a console to the list and tests the flag
	 * under the same lock, so each console gets its device either from the
	 * walk below or from register_console().
	 */
	console_list_lock();
	console_class_registered = true;
	cookie = console_srcu_read_lock();
	for_each_console_srcu(con)
		console_register_device(con);
	console_srcu_read_unlock(cookie);
	console_list_unlock();
}
