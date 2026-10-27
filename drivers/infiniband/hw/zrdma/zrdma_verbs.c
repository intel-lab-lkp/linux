// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * ZTE DingHai Rdma driver
 * Copyright (c) 2022-2026, ZTE Corporation
 */

#include "zrdma_main.h"
#include "zrdma_verbs.h"
#include "zrdma_ctrl.h"

const struct ib_device_ops zxdh_dev_ops = {
	.owner = THIS_MODULE,
	.driver_id = RDMA_DRIVER_ZRDMA,
	.uverbs_abi_ver = ZXDH_ABI_VER,
	.dealloc_driver = zxdh_ib_dealloc_device,
};

/* Release everything the probe path may have allocated. The hook is
 * called from ib_dealloc_device(), so it must tolerate a partially
 * initialised device.
 */
void zxdh_ib_dealloc_device(struct ib_device *ibdev)
{
	struct zxdh_device *zdev = to_zdev(ibdev);

	if (!zdev)
		return;

	if (zdev->rf) {
		kvfree(zdev->rf->qp_cnt_8k_idxs);
		kvfree(zdev->rf->mem_rsrc);
		kfree(zdev->rf);
		zdev->rf = NULL;
	}

	/* ah_list_lock is only initialised by zxdh_fill_device_info(),
	 * which is skipped when the probe fails earlier.
	 */
	if (zdev->init_state != INVALID_STATE)
		mutex_destroy(&zdev->ah_list_lock);

	kfree(zdev->hdl);
	zdev->hdl = NULL;
}

static int zxdh_init_rdma_device(struct zxdh_device *zdev)
{
	zdev->ibdev.phys_port_cnt = 1;
	zdev->ibdev.num_comp_vectors = zdev->rf->ceqs_count;
	zdev->ibdev.dev.parent = &zdev->rf->pcidev->dev;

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
		pr_err("zrdma: Register RDMA device fail\n");

	return ret;
}
