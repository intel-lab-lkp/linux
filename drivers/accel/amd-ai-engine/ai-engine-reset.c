// SPDX-License-Identifier: GPL-2.0
/*
 * AMD AI Engine device driver reset implementation
 *
 * Copyright (C) 2025 Advanced Micro Devices, Inc.
 */

#include <linux/amd-ai-engine.h>
#include <linux/firmware/xlnx-zynqmp.h>
#include <linux/io.h>
#include <linux/mutex.h>

#include "ai-engine-internal.h"

/**
 * aie_partition_initialize() - AI engine partition initialization
 * @dev: AI engine partition device
 * @args: User initialization options
 *
 * Return: 0 for success and negative value for failure
 *
 * Based on user passed options this function will:
 * - enable column and shim reset
 * - ungate all columns
 * - disable column reset
 * - zeroize memories
 * - setup NMU traffic and hardware error reporting
 */
int aie_partition_initialize(struct device *dev,
			     struct aie_partition_init_args *args)
{
	struct aie_partition *apart;

	if (!dev || !args)
		return -EINVAL;

	apart = dev_to_aiepart(dev);
	if (apart->adev->ops->part_init)
		return apart->adev->ops->part_init(apart, args);

	return -EINVAL;
}
EXPORT_SYMBOL_GPL(aie_partition_initialize);

/**
 * aie_partition_teardown() - AI engine partition teardown
 * @dev: AI engine partition device
 *
 * Return: 0 for success and negative value for failure
 *
 * This function will:
 * - reset columns and shim
 * - zeroize memories
 * - gate all columns
 */
int aie_partition_teardown(struct device *dev)
{
	struct aie_partition *apart;

	if (!dev)
		return -EINVAL;

	apart = dev_to_aiepart(dev);
	if (apart->adev->ops->part_teardown)
		return apart->adev->ops->part_teardown(apart);

	return -EINVAL;
}
EXPORT_SYMBOL_GPL(aie_partition_teardown);
