/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * MIPI DBI devices with command transport through parallel interface
 *
 * Copyright 2026 Mikko Perttunen <mperttunen@nvidia.com>
 * Copyright 2026 Svyatoslav Ryhel <clamor95@gmail.com>
 */

#ifndef __DRM_MIPI_DBI_BUS_H__
#define __DRM_MIPI_DBI_BUS_H__

#include <linux/device.h>
#include <linux/module.h>

struct device_node;
struct mipi_dbi;
struct mipi_dbi_device;
struct mipi_dbi_host;

/**
 * struct mipi_dbi_host_ops - DBI bus operations for MIPI DBI Type A and B.
 * @attach: attach DBI device to DBI host
 * @detach: detach DBI device from DBI host
 */
struct mipi_dbi_host_ops {
	int (*attach)(struct mipi_dbi_host *host, struct mipi_dbi_device *dev);
	void (*detach)(struct mipi_dbi_host *host, struct mipi_dbi_device *dev);
};

/**
 * struct mipi_dbi_host - DBI host device for MIPI DBI Type A and B.
 * @dev: driver model device node for this DBI host
 * @dbi: MIPI DBI interface
 * @ops: DBI host operations
 */
struct mipi_dbi_host {
	struct device *dev;
	struct mipi_dbi *dbi;
	const struct mipi_dbi_host_ops *ops;
};

/**
 * struct mipi_dbi_device - DBI peripheral device for MIPI DBI Type A and B.
 *			    This structure describes a peripheral DBI device,
 *			    an endpoint for DSC commands and video data, and must
 *			    be paired with a DBI host device for MIPI DBI Type A
 *			    and B. This layout is built to closely resemble
 *			    the DSI framework.
 *
 *			    If your device is MIPI DBI Type C (with an SPI
 *			    control bus) and incorporates DBI within, you
 *			    should use the mipi_dbi_dev structure and Type C
 *			    framework from drm_mipi_dbi.c.
 * @dev: driver model device node for this peripheral
 * @dbi: MIPI DBI interface
 * @host: DBI host for this peripheral
 * @attached: the DBI device has been successfully attached
 */
struct mipi_dbi_device {
	struct device dev;
	struct mipi_dbi *dbi;
	struct mipi_dbi_host *host;
	bool attached;
};

#define to_mipi_dbi_device(__dev)	container_of_const(__dev, struct mipi_dbi_device, dev)

struct mipi_dbi_device *
devm_mipi_dbi_device_register(struct device *dev, struct mipi_dbi_host *host,
			      struct device_node *np);
int devm_mipi_dbi_attach(struct device *dev, struct mipi_dbi_device *dbidev);

/**
 * struct mipi_dbi_driver - DBI driver for MIPI DBI Type A and B.
 * @driver: device driver model driver
 * @probe: callback for device binding
 * @remove: callback for device unbinding
 * @shutdown: called at shutdown time to quiesce the device
 */
struct mipi_dbi_driver {
	struct device_driver driver;
	int (*probe)(struct mipi_dbi_device *dbi);
	void (*remove)(struct mipi_dbi_device *dbi);
	void (*shutdown)(struct mipi_dbi_device *dbi);
};

static inline struct mipi_dbi_driver *
to_mipi_dbi_driver(struct device_driver *driver)
{
	return container_of(driver, struct mipi_dbi_driver, driver);
}

static inline void *mipi_dbi_get_drvdata(const struct mipi_dbi_device *dbi)
{
	return dev_get_drvdata(&dbi->dev);
}

static inline void mipi_dbi_set_drvdata(struct mipi_dbi_device *dbi, void *data)
{
	dev_set_drvdata(&dbi->dev, data);
}

int __mipi_dbi_driver_register(struct mipi_dbi_driver *drv, struct module *owner);
void mipi_dbi_driver_unregister(struct mipi_dbi_driver *drv);

#define mipi_dbi_driver_register(driver) \
	__mipi_dbi_driver_register(driver, THIS_MODULE)

#define module_mipi_dbi_driver(__mipi_dbi_driver) \
	module_driver(__mipi_dbi_driver, mipi_dbi_driver_register, \
			mipi_dbi_driver_unregister)

#endif /* __DRM_MIPI_DBI_BUS__ */
