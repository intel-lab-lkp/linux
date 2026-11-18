// SPDX-License-Identifier: GPL-2.0
/*
 * AMD AI Engine partition implementation
 *
 * Copyright(C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/amd-ai-engine.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>

#include "ai-engine-internal.h"

/**
 * aie_part_release() - release an AI engine partition instance
 * @apart: AI engine partition device
 */
void aie_part_release(struct aie_partition *apart)
{
	struct aie_device *adev = apart->adev;

	list_del(&apart->node);
	aie_part_pm_ops_destroy(apart);
	aie_resource_put_region(&adev->cols_res,
				apart->range.start.col -
				adev->range.start.col,
				apart->range.size.col);
	aie_resource_uninitialize(&apart->cores_clk_state);
	aie_resource_uninitialize(&apart->tiles_inuse);
	device_unregister(&apart->dev);
}

static void aie_part_release_device(struct device *dev)
{
	(void)dev;
}

/**
 * aie_part_create() - create AI engine partition instance
 * @adev: AI engine device
 * @start_col: start column of AI engine partition
 * @num_col: number of columns of AI engine partition
 *
 * Return: created AI engine partition pointer for success, and PTR_ERR
 *	   for failure.
 */
struct aie_partition *aie_part_create(struct aie_device *adev,
				      u8 start_col, u8 num_col)
{
	struct aie_partition *apart;
	struct device *dev;
	int ret;

	apart = devm_kzalloc(adev->dev, sizeof(*apart), GFP_KERNEL);
	if (!apart)
		return ERR_PTR(-ENOMEM);

	apart->adev = adev;
	mutex_init(&apart->mlock);
	apart->range.start.col = start_col;
	apart->range.size.col = num_col;
	apart->range.start.row = adev->range.start.row;
	apart->range.size.row = adev->range.size.row;

	/* create partition device */
	dev = &apart->dev;
	dev->parent = apart->adev->dev;
	dev_set_name(dev, "aiepart_%u_%u", apart->range.start.col,
		     apart->range.size.col);
	dev_set_drvdata(dev, apart);
	dev->release = aie_part_release_device;

	ret = device_register(&apart->dev);
	if (ret) {
		dev_err(adev->dev, "failed to register partition device\n");
		put_device(dev);
		return ERR_PTR(ret);
	}

	ret = aie_part_pm_ops_create(apart);
	if (ret) {
		dev_err(&apart->dev, "failed to create pm ops buffer\n");
		goto err;
	}

	ret = aie_part_init_clk_state(apart);
	if (ret) {
		dev_err(&apart->dev, "failed to initialize clock state\n");
		aie_part_pm_ops_destroy(apart);
		goto err;
	}

	ret = aie_part_scan_clk_state(apart);
	if (ret) {
		dev_err(&apart->dev, "failed to scan clock state.");
		aie_part_pm_ops_destroy(apart);
		aie_resource_uninitialize(&apart->cores_clk_state);
		aie_resource_uninitialize(&apart->tiles_inuse);
		goto err;
	}

	return apart;

err:
	device_unregister(&apart->dev);
	return ERR_PTR(ret);
}

/**
 * aie_part_maskpoll_register() - Mask polls an address for a data in a partition.
 * @apart: AI engine partition.
 * @offset: AI engine register offset.
 * @data: data to poll.
 * @mask: if it is non 0, it is mask read.
 * @timeout: Timeout in microseconds.
 *
 * Return: zero for success, or -EBUSY for failure
 */
int aie_part_maskpoll_register(struct aie_partition *apart, u32 offset, u32 data,
			       u32 mask, u32 timeout)
{
	u32 usleep_time = 10;
	u32 value;
	u32 i;

	for (i = 0; i < timeout; i += usleep_time) {
		value = readl(apart->adev->base + offset);
		if ((value & mask) == data)
			return 0;
		usleep_range(usleep_time, usleep_time + 10);
	}

	value = readl(apart->adev->base + offset);
	if ((value & mask) == data)
		return 0;

	return -EBUSY;
}
