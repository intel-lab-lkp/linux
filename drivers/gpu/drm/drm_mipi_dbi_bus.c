// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MIPI DBI devices with command transport through parallel interface
 *
 * Copyright 2026 Mikko Perttunen <mperttunen@nvidia.com>
 * Copyright 2026 Svyatoslav Ryhel <clamor95@gmail.com>
 */

#include <linux/err.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>

#include <drm/drm_mipi_dbi.h>
#include <drm/drm_mipi_dbi_bus.h>

/**
 * DOC: overview
 *
 * There are three MIPI DBI implementation types:
 *
 * A. Motorola 6800-type parallel bus
 *
 * B. Intel 8080-type parallel bus
 *
 * C. SPI-type with three options:
 *
 *    1. 9-bit with the Data/Command signal as the ninth bit
 *    2. Same as above, except it is sent as 16 bits
 *    3. 8-bit with the Data/Command signal as a separate D/CX pin
 *
 * This library provides a framework for MIPI Display Bus Interface (DBI)
 * compatible display controllers using Type A and Type B. This
 * implementation closely matches existing DSI framework behavior to
 * allow seamless integration.
 *
 * Type C options 1 and 3 are covered by drm_mipi_dbi.c with
 * mipi_dbi_spi_init().
 */

static int mipi_dbi_match(struct device *dev, const struct device_driver *driver)
{
	return of_driver_match_device(dev, driver);
}

static int mipi_dbi_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
	return of_device_uevent_modalias(dev, env);
}

static const struct dev_pm_ops mipi_dbi_device_pm_ops = {
	.runtime_suspend = pm_generic_runtime_suspend,
	.runtime_resume = pm_generic_runtime_resume,
	.suspend = pm_generic_suspend,
	.resume = pm_generic_resume,
	.freeze = pm_generic_freeze,
	.thaw = pm_generic_thaw,
	.poweroff = pm_generic_poweroff,
	.restore = pm_generic_restore,
};

static const struct bus_type mipi_dbi_bus_type = {
	.name = "mipi-dbi",
	.match = mipi_dbi_match,
	.uevent = mipi_dbi_uevent,
	.pm = &mipi_dbi_device_pm_ops,
};

static void mipi_dbi_device_release(struct device *dev)
{
	of_node_put(dev->of_node);
	kfree(to_mipi_dbi_device(dev));
}

static void mipi_dbi_device_unregister(void *data)
{
	struct device *dev = data;

	of_node_clear_flag(dev->of_node, OF_POPULATED);
	device_unregister(dev);
}

/**
 * devm_mipi_dbi_device_register() - create a managed peripheral MIPI DBI
 *				     Type A or B device.
 * @dev: device to tie the MIPI-DBI device lifetime to
 * @host: DBI host to which this device is connected
 * @np: device tree node associated with the panel MIPI DBI device
 *
 * This function is called by DBI host driver to create panel device.
 * It automatically calls mipi_dbi_device_unregister() when @dev is
 * unbound. It does not automatically free passed device node pointer,
 * it must be put manually.
 *
 * Returns:
 * A pointer to the newly created MIPI DBI device, or, a pointer encoded
 * with an error.
 */
struct mipi_dbi_device *
devm_mipi_dbi_device_register(struct device *dev, struct mipi_dbi_host *host,
			      struct device_node *np)
{
	struct mipi_dbi_device *dbidev;
	int ret;

	if (!host || !host->dev || !host->dbi || !host->dbi->command ||
	    !host->ops || !host->ops->attach || !host->ops->detach || !np)
		return ERR_PTR(-EINVAL);

	if (!of_device_is_available(np))
		return ERR_PTR(-ENODEV);

	dbidev = kzalloc_obj(*dbidev);
	if (!dbidev)
		return ERR_PTR(-ENOMEM);

	if (of_node_test_and_set_flag(np, OF_POPULATED)) {
		kfree(dbidev);
		return ERR_PTR(-EBUSY);
	}

	dbidev->host = host;
	dbidev->dbi = host->dbi;
	device_initialize(&dbidev->dev);
	dbidev->dev.parent = host->dev;
	dbidev->dev.bus = &mipi_dbi_bus_type;
	dbidev->dev.release = mipi_dbi_device_release;
	device_set_node(&dbidev->dev, of_fwnode_handle(of_node_get(np)));

	ret = dev_set_name(&dbidev->dev, "%s:%s", dev_name(host->dev), np->full_name);
	if (ret)
		goto put_device;

	ret = device_add(&dbidev->dev);
	if (ret)
		goto put_device;

	ret = devm_add_action_or_reset(dev, mipi_dbi_device_unregister,
				       &dbidev->dev);
	if (ret)
		return ERR_PTR(ret);

	return dbidev;

put_device:
	of_node_clear_flag(np, OF_POPULATED);
	put_device(&dbidev->dev);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(devm_mipi_dbi_device_register);

static void mipi_dbi_detach(void *data)
{
	struct mipi_dbi_device *dbidev = data;

	dbidev->host->ops->detach(dbidev->host, dbidev);
	dbidev->attached = false;
}

/**
 * devm_mipi_dbi_attach() - managed attach of peripheral DBI device to its MIPI
 *			    DBI Type A or B devices.
 * @dev: device to tie the MIPI-DBI device lifetime to
 * @dbidev: DBI peripheral
 */
int devm_mipi_dbi_attach(struct device *dev, struct mipi_dbi_device *dbidev)
{
	int ret;

	if (dbidev->attached)
		return -EBUSY;

	ret = dbidev->host->ops->attach(dbidev->host, dbidev);
	if (ret)
		return ret;

	dbidev->attached = true;
	return devm_add_action_or_reset(dev, mipi_dbi_detach, dbidev);
}
EXPORT_SYMBOL_GPL(devm_mipi_dbi_attach);

/**
 * mipi_dbi_write_buffer_multi() - mipi_dbi_command() w/ accum_err but for
 *				   MIPI DBI Type A and B
 * @ctx: context for multiple DBI transactions
 * @cmd: command to be sent
 * @data: buffer containing data to be transmitted
 * @len: size of transmission buffer
 *
 * Acts like mipi_dbi_command() for MIPI DBI Type C but for Types A and B
 * and deals with errors in a way that makes it convenient to make several
 * calls in a row.
 */
void mipi_dbi_write_buffer_multi(struct mipi_dbi_multi_context *ctx,
				 u8 cmd, const u8 *data, size_t len)
{
	struct mipi_dbi_device *dbidev = ctx->dbidev;
	struct device *dev = &dbidev->dev;
	ssize_t ret;

	if (ctx->accum_err)
		return;

	ret = mipi_dbi_command_stackbuf(dbidev->dbi, cmd, data, len);
	if (ret < 0) {
		ctx->accum_err = ret;
		dev_err(dev, "sending dcs data %*ph failed: %d\n",
			(int)len, data, ctx->accum_err);
	}
}
EXPORT_SYMBOL(mipi_dbi_write_buffer_multi);

static int mipi_dbi_drv_probe(struct device *dev)
{
	struct mipi_dbi_driver *drv = to_mipi_dbi_driver(dev->driver);
	struct mipi_dbi_device *dbidev = to_mipi_dbi_device(dev);

	return drv->probe(dbidev);
}

static int mipi_dbi_drv_remove(struct device *dev)
{
	struct mipi_dbi_driver *drv = to_mipi_dbi_driver(dev->driver);
	struct mipi_dbi_device *dbidev = to_mipi_dbi_device(dev);

	drv->remove(dbidev);

	return 0;
}

static void mipi_dbi_drv_shutdown(struct device *dev)
{
	struct mipi_dbi_driver *drv = to_mipi_dbi_driver(dev->driver);
	struct mipi_dbi_device *dbidev = to_mipi_dbi_device(dev);

	drv->shutdown(dbidev);
}

/**
 * __mipi_dbi_driver_register() - register a driver for MIPI DBI Type A or B devices.
 * @drv: DBI driver structure
 * @owner: owner module
 *
 * Return: 0 on success or a negative error code on failure.
 */
int __mipi_dbi_driver_register(struct mipi_dbi_driver *drv, struct module *owner)
{
	drv->driver.bus = &mipi_dbi_bus_type;
	drv->driver.owner = owner;

	if (drv->probe)
		drv->driver.probe = mipi_dbi_drv_probe;
	if (drv->remove)
		drv->driver.remove = mipi_dbi_drv_remove;
	if (drv->shutdown)
		drv->driver.shutdown = mipi_dbi_drv_shutdown;

	return driver_register(&drv->driver);
}
EXPORT_SYMBOL_GPL(__mipi_dbi_driver_register);

/**
 * mipi_dbi_driver_unregister() - unregister a driver for MIPI DBI Type A or B devices.
 * @drv: DBI driver structure
 */
void mipi_dbi_driver_unregister(struct mipi_dbi_driver *drv)
{
	driver_unregister(&drv->driver);
}
EXPORT_SYMBOL_GPL(mipi_dbi_driver_unregister);

static int __init mipi_dbi_bus_init(void)
{
	return bus_register(&mipi_dbi_bus_type);
}
subsys_initcall(mipi_dbi_bus_init);

static void __exit mipi_dbi_bus_exit(void)
{
	bus_unregister(&mipi_dbi_bus_type);
}
module_exit(mipi_dbi_bus_exit);

MODULE_DESCRIPTION("MIPI DBI devices with command transport through parallel interface");
MODULE_LICENSE("GPL");
