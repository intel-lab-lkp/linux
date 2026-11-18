// SPDX-License-Identifier: GPL-2.0
/*
 * AMD AI Engine device driver
 *
 * Copyright(C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/amd-ai-engine.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#include "ai-engine-internal.h"

#define AIE_DMA_BIT_MASK 48

/**
 * aie_partition_request() - Request an AI engine partition
 * @dev: AI engine device pointer
 * @req: AI engine partition request arguments
 *
 * Return: pointer to the AI engine partition device, error pointer value for
 *	   failure.
 */
struct device *aie_partition_request(struct device *dev, struct aie_partition_req *req)
{
	struct aie_device *adev = dev_get_drvdata(dev);
	struct aie_partition *apart = NULL;
	u8 start_col, num_col, end_col;
	int ret;

	if (!req)
		return ERR_PTR(-EINVAL);

	start_col = aie_part_id_get_start_col(req->partition_id);
	num_col = aie_part_id_get_num_cols(req->partition_id);
	if (num_col == 0) {
		start_col = adev->range.start.col;
		num_col = adev->range.size.col;
	}

	end_col = start_col + num_col - 1;
	if (start_col < adev->range.start.col ||
	    end_col >= (adev->range.start.col + adev->range.size.col)) {
		dev_err(adev->dev, "partition is outside of device range\n");
		return ERR_PTR(-ERANGE);
	}

	mutex_lock(&adev->mlock);
	ret = aie_resource_get_region(&adev->cols_res,
				      start_col - adev->range.start.col,
				      num_col);
	if (ret != (u32)start_col - adev->range.start.col) {
		/* column range returned is not what user requested */
		if (ret > 0)
			aie_resource_put_region(&adev->cols_res, ret, num_col);
		mutex_unlock(&adev->mlock);
		dev_err(adev->dev, "partition requested is busy\n");
		return ERR_PTR(-EBUSY);
	}

	apart = aie_part_create(adev, start_col, num_col);
	if (IS_ERR(apart)) {
		aie_resource_put_region(&adev->cols_res, ret, num_col);
		ret = PTR_ERR(apart);
		mutex_unlock(&adev->mlock);
		dev_err(adev->dev, "failed to create partition\n");
		return ERR_PTR(ret);
	}

	list_add_tail(&apart->node, &adev->partitions);
	mutex_unlock(&adev->mlock);
	dev_dbg(adev->dev, "Partition (%u, %u) created successfully.\n",
		apart->range.start.col, apart->range.size.col);

	return &apart->dev;
}
EXPORT_SYMBOL_GPL(aie_partition_request);

/**
 * aie_partition_release() - Release the AI engine partition
 * @dev: AI engine partition device pointer
 */
void aie_partition_release(struct device *dev)
{
	struct aie_partition *apart = dev_to_aiepart(dev);

	mutex_lock(&apart->adev->mlock);
	aie_part_release(apart);
	mutex_unlock(&apart->adev->mlock);
}
EXPORT_SYMBOL_GPL(aie_partition_release);

static int amd_ai_engine_probe(struct platform_device *pdev)
{
	const struct aie_device_cfg *match;
	struct aie_device *adev;
	u32 pm_reg;
	int ret;

	adev = devm_kzalloc(&pdev->dev, sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	platform_set_drvdata(pdev, adev);
	INIT_LIST_HEAD(&adev->partitions);
	mutex_init(&adev->mlock);

	match = of_device_get_match_data(&pdev->dev);
	if (!match) {
		dev_err(&pdev->dev, "Failed to find aie device configuration\n");
		return -ENODEV;
	}

	/* setup dma */
	adev->dev = &pdev->dev;
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(AIE_DMA_BIT_MASK));
	if (ret) {
		dev_err(adev->dev, "Failed to set dma mask\n");
		return ret;
	}

	/* setup device layout configuration */
	adev->range.start.col = 0;
	adev->range.size.col = match->num_columns;
	adev->range.start.row = 0;
	adev->range.size.row = match->mem_num_row + match->core_num_row + 1;
	adev->ttype_attr[AIE_TILE_TYPE_SHIMPL].start_row = 0;
	adev->ttype_attr[AIE_TILE_TYPE_SHIMPL].num_rows = 1;
	adev->ttype_attr[AIE_TILE_TYPE_SHIMNOC].start_row = 0;
	adev->ttype_attr[AIE_TILE_TYPE_SHIMNOC].num_rows = 0;
	adev->ttype_attr[AIE_TILE_TYPE_TILE].start_row = match->core_start_row;
	adev->ttype_attr[AIE_TILE_TYPE_TILE].num_rows = match->core_num_row;
	adev->ttype_attr[AIE_TILE_TYPE_MEMORY].start_row = match->mem_start_row;
	adev->ttype_attr[AIE_TILE_TYPE_MEMORY].num_rows = match->mem_num_row;

	adev->dev_gen = match->aie_gen;
	if (adev->dev_gen == AIE_DEVICE_GEN_AIEMLV2) {
		aiemlv2_device_init(adev);
	} else {
		dev_err(&pdev->dev, "Device generation not supported\n");
		return -EINVAL;
	}

	/*
	 * AI Engine platform management node ID is required for requesting
	 * services from firmware driver.
	 */
	ret = of_property_read_u32(pdev->dev.of_node, "xlnx,firmware-device-id",
				   &pm_reg);
	if (ret < 0) {
		dev_err(&pdev->dev,
			"Failed to read power management information\n");
		return ret;
	}
	adev->fw_dev_id = pm_reg;

	adev->clk = devm_clk_get(&pdev->dev, "aclk0");
	if (IS_ERR(adev->clk)) {
		dev_err(&pdev->dev, "Failed to get device clock.\n");
		return PTR_ERR(adev->clk);
	}

	adev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(adev->base)) {
		dev_err(&pdev->dev, "Failed to map IO resources\n");
		return PTR_ERR(adev->base);
	}

	/*
	 * Initialize columns resource map to remember which columns have been
	 * assigned. Used for partition management.
	 */
	ret = aie_resource_initialize(&adev->cols_res,
				      adev->range.size.col);
	if (ret) {
		dev_err(&pdev->dev, "failed to initialize columns resource.\n");
		return ret;
	}

	dev_dbg(&pdev->dev,
		"AMD AI Engine device probed. Device generation: %u. Clock frequency: %luHz.\n",
		adev->dev_gen, clk_get_rate(adev->clk));
	dev_dbg(&pdev->dev,
		"AI engine cols(%u, %u) aie_tile_rows(%u, %u) memory_tile_rows(%u, %u)\n",
		adev->range.start.col, adev->range.size.col,
		adev->ttype_attr[AIE_TILE_TYPE_TILE].start_row,
		adev->ttype_attr[AIE_TILE_TYPE_TILE].num_rows,
		adev->ttype_attr[AIE_TILE_TYPE_MEMORY].start_row,
		adev->ttype_attr[AIE_TILE_TYPE_MEMORY].num_rows);
	return 0;
}

static void amd_ai_engine_remove(struct platform_device *pdev)
{
	struct aie_device *adev = platform_get_drvdata(pdev);
	struct aie_partition *apart, *lapart;

	mutex_lock(&adev->mlock);
	list_for_each_entry_safe(apart, lapart, &adev->partitions, node)
		aie_part_release(apart);
	mutex_unlock(&adev->mlock);

	aie_resource_uninitialize(&adev->cols_res);
}

static const struct aie_device_cfg versal2_aieml = {
	.num_columns = 32,
	.mem_start_row = 1,
	.mem_num_row = 2,
	.core_start_row = 3,
	.core_num_row = 4,
	.aie_gen = AIE_DEVICE_GEN_AIEMLV2,
};

static const struct of_device_id amd_ai_engine_of_match[] = {
	{
		.compatible = "xlnx,versal2-aieml",
		.data = &versal2_aieml,
	},
	{ /* end of table */ },
};
MODULE_DEVICE_TABLE(of, amd_ai_engine_of_match);

static struct platform_driver amd_ai_engine_driver = {
	.probe			= amd_ai_engine_probe,
	.remove			= amd_ai_engine_remove,
	.driver			= {
		.name		= "amd-ai-engine",
		.of_match_table	= amd_ai_engine_of_match,
	},
};

static int __init amd_ai_engine_init(void)
{
	return platform_driver_register(&amd_ai_engine_driver);
}
module_init(amd_ai_engine_init);

static void __exit amd_ai_engine_exit(void)
{
	platform_driver_unregister(&amd_ai_engine_driver);
}
module_exit(amd_ai_engine_exit);

MODULE_AUTHOR("Advanced Micro Devices, Inc.");
MODULE_DESCRIPTION("AMD Versal AI Engine driver");
MODULE_LICENSE("GPL");
