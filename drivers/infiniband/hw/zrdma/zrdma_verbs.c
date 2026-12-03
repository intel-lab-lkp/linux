// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * ZTE DingHai Rdma driver
 * Copyright (c) 2022-2026, ZTE Corporation
 */

#include "zrdma_main.h"
#include "zrdma_verbs.h"
#include "zrdma_ctrl.h"

static int zxdh_init_rdma_device(struct zxdh_device *zdev)
{
	struct pci_dev *pcidev = zdev->rf->pcidev;

	zdev->ibdev.phys_port_cnt = 1;
	/* The core divides by num_comp_vectors in ib_cq_pool_get() and
	 * rejects every uverbs CQ creation when it is zero, so the count
	 * is never allowed to drop below one.
	 */
	zdev->ibdev.num_comp_vectors = max_t(u32, zdev->rf->ceqs_count, 1);
	zdev->ibdev.dev.parent = &pcidev->dev;

	return 0;
}

int zxdh_ib_register_device(struct zxdh_device *zdev)
{
	int ret;

	ret = zxdh_init_rdma_device(zdev);
	if (ret)
		return ret;

	ret = ib_register_device(&zdev->ibdev, "zrdma%d", zdev->rf->hw.device);
	if (ret)
		goto error;

	return 0;

error:
	pr_err("zrdma: Register RDMA device fail, ret=%d\n", ret);

	return ret;
}

const struct ib_device_ops zxdh_dev_ops = {
	.owner = THIS_MODULE,
	.driver_id = RDMA_DRIVER_ZRDMA,
	.uverbs_abi_ver = ZXDH_ABI_VER,
};
