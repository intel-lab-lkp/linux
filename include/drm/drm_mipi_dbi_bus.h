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
 * @dbi: MIPI DBI interface. @dbi->command must be set and @dbi->cmdlock
 *       must be initialized by the host driver before calling
 *       devm_mipi_dbi_device_register().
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
 *			    an endpoint for DCS commands and video data, and must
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

/**
 * struct mipi_dbi_multi_context - Context to call multiple MIPI DBI funcs in a row
 * @dbidev: Pointer to the peripheral MIPI DBI Type A and B device
 * @accum_err: Storage for the accumulated error over the multiple calls
 *	       Init to 0. If a function encounters an error then the error code
 *	       will be stored here. If you call a function and this points to a
 *	       non-zero value then the function will be a noop. This allows calling
 *	       a function many times in a row and just checking the error at the
 *	       end to see if any of them failed.
 */

struct mipi_dbi_multi_context {
	struct mipi_dbi_device *dbidev;
	int accum_err;
};

#define to_mipi_dbi_device(__dev)	container_of_const(__dev, struct mipi_dbi_device, dev)

void mipi_dbi_write_buffer_multi(struct mipi_dbi_multi_context *ctx,
				 u8 cmd, const u8 *data, size_t len);

/**
 * mipi_dbi_write_seq_multi() - transmit a command with payload
 *
 * This macro will print errors for you and error handling is optimized for
 * callers that call this multiple times in a row.
 *
 * @ctx: context for multiple DBI transactions
 * @cmd: command to be sent
 * @seq: buffer containing data to be transmitted
 */
#define mipi_dbi_write_seq_multi(ctx, cmd, seq...)				\
	do {									\
		static const u8 d[] = { seq };					\
		mipi_dbi_write_buffer_multi(ctx, cmd, d, ARRAY_SIZE(d));	\
	} while (0)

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

#endif /* __DRM_MIPI_DBI_BUS_H__ */
