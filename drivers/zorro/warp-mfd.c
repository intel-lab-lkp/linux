// SPDX-License-Identifier: GPL-2.0
/*
 * CS-Lab Warp multifunction driver
 *
 * Copyright 2026 Paolo Pisati <p.pisati@gmail.com>
 *
 * The Warp 1260 is an A1200 trapdoor accelerator made by CS-Lab. Besides the
 * 68060 it carries an ARM co-processor which owns most of the peripherals,
 * and the IDE interface and RTG display controller, which the 68k drives
 * directly.
 *
 * This driver claims the Zorro device and hands the IDE window to pata_cswarp
 * as an mfd cell.
 */

#include <linux/array_size.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/module.h>

#include <linux/zorro.h>

#include <linux/mfd/core.h>

#include "warp-mfd.h"

static const struct mfd_cell warp_mfd_cells[] = {
	{
		.name		= "warp-pata",
		.num_resources  = 1,
		.resources	= (const struct resource []) {
			DEFINE_RES_MEM_NAMED(WARP_OFFSET_ATA, WARP_ATA_SIZE,
					     "pata"),
		}
	}
};

static int warp_mfd_probe(struct zorro_dev *z,
			  const struct zorro_device_id *ent)
{
	int error;

	dev_info(&z->dev, "Warp at %pR\n", &z->resource);

	error = mfd_add_devices(&z->dev, z->dev.id, warp_mfd_cells,
				ARRAY_SIZE(warp_mfd_cells), &z->resource,
				0, NULL);
	if (error) {
		dev_err(&z->dev, "mfd_add_devices() failed %d\n", error);
		return error;
	}
	return 0;
}

static void warp_mfd_remove(struct zorro_dev *z)
{
	mfd_remove_devices(&z->dev);
}

static const struct zorro_device_id warp_mfd_ids[] = {
	{ .id = ZORRO_PROD_CSLAB_WARP_1260 },
	{ }
};
MODULE_DEVICE_TABLE(zorro, warp_mfd_ids);

static struct zorro_driver warp_mfd_driver = {
	.name		= "warp-mfd",
	.id_table	= warp_mfd_ids,
	.probe		= warp_mfd_probe,
	.remove		= warp_mfd_remove
};

static int __init warp_mfd_init(void)
{
	return zorro_register_driver(&warp_mfd_driver);
}

static void __exit warp_mfd_exit(void)
{
	zorro_unregister_driver(&warp_mfd_driver);
}

module_init(warp_mfd_init);
module_exit(warp_mfd_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Paolo Pisati <p.pisati@gmail.com>");
MODULE_DESCRIPTION("CS-Lab Warp multifunction driver");
