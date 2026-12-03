// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * ZTE DingHai Rdma driver
 * Copyright (c) 2022-2026, ZTE Corporation
 */

#include <linux/module.h>
#include <linux/auxiliary_bus.h>

MODULE_LICENSE("Dual BSD/GPL");
MODULE_AUTHOR("Yanze Zhang <zhang.yanze@zte.com.cn>");
MODULE_DESCRIPTION("ZTE Ethernet Protocol Driver for RDMA");

/* The name has to match the auxiliary device that the DingHai PF
 * driver creates.
 */
static const struct auxiliary_device_id zxdh_auxiliary_id_table[] = {
	{
		.name = "dinghai10e.rdma_aux",
	},
	{},
};

MODULE_DEVICE_TABLE(auxiliary, zxdh_auxiliary_id_table);

static int zxdh_probe(struct auxiliary_device *aux_dev,
		      const struct auxiliary_device_id *id)
{
	/* Placeholder: Real probe logic will be added in subsequent patches */
	dev_info(&aux_dev->dev, "ZTE DingHai RDMA device detected (stub)\n");
	return 0;
}

static void zxdh_remove(struct auxiliary_device *aux_dev)
{
	dev_info(&aux_dev->dev, "ZTE DingHai RDMA device removed (stub)\n");
}

static struct auxiliary_driver zxdh_auxiliary_drv = {
	.name = "rdma_aux",
	.id_table = zxdh_auxiliary_id_table,
	.probe = zxdh_probe,
	.remove = zxdh_remove,
};

module_auxiliary_driver(zxdh_auxiliary_drv);
