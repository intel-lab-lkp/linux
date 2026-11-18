// SPDX-License-Identifier: GPL-2.0
/*
 * AMD AI Engine driver AIEMLv2 device specific implementation
 *
 * Copyright(C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/amd-ai-engine.h>

#include "ai-engine-internal.h"

#define AIEMLV2_ARRAY_SHIFT		32U
#define AIEMLV2_COL_SHIFT		25U
#define AIEMLV2_ROW_SHIFT		20U

static u32 aiemlv2_get_tile_type(struct aie_device *adev, struct aie_location *loc)
{
	u8 num_mem_rows = adev->ttype_attr[AIE_TILE_TYPE_MEMORY].num_rows;

	if (loc->row > num_mem_rows)
		return AIE_TILE_TYPE_TILE;
	if (loc->row)
		return AIE_TILE_TYPE_MEMORY;

	return AIE_TILE_TYPE_SHIMNOC;
}

static const struct aie_tile_operations aiemlv2_ops = {
	.get_tile_type = aiemlv2_get_tile_type,
};

/**
 * aiemlv2_device_init() - Initialize AI engine device struct AIEMLV2 specific
 * @adev: AI engine device
 *
 * This function initialize the AI engine device structure device version
 * specific elements such as register addressing related array shift,
 * column shift, and row shift; AIEMLV2 device specific device operations, device
 * columns resource.
 */
void aiemlv2_device_init(struct aie_device *adev)
{
	adev->array_shift = AIEMLV2_ARRAY_SHIFT;
	adev->col_shift = AIEMLV2_COL_SHIFT;
	adev->row_shift = AIEMLV2_ROW_SHIFT;
	adev->ops = &aiemlv2_ops;
}
