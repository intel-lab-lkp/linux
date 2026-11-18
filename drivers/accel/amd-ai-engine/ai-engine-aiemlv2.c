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

/*
 * Register offsets
 */
#define AIEMLV2_SHIMPL_COLCLOCK_CTRL_REGOFF		0x0007FF20U

/*
 * Register masks
 */
#define AIEMLV2_SHIMPL_COLCLOCK_CTRL_MASK		GENMASK(1, 0)

static u32 aiemlv2_get_tile_type(struct aie_device *adev, struct aie_location *loc)
{
	u8 num_mem_rows = adev->ttype_attr[AIE_TILE_TYPE_MEMORY].num_rows;

	if (loc->row > num_mem_rows)
		return AIE_TILE_TYPE_TILE;
	if (loc->row)
		return AIE_TILE_TYPE_MEMORY;

	return AIE_TILE_TYPE_SHIMNOC;
}

static int aiemlv2_scan_part_clocks(struct aie_partition *apart)
{
	struct aie_range *range = &apart->range;
	struct aie_device *adev = apart->adev;
	struct aie_location loc;

	/* Clear the bitmap of cores and memories clock state */
	aie_resource_put_region(&apart->cores_clk_state, 0,
				apart->cores_clk_state.total);

	/*
	 * If the clock buffer on shim tile is enabled, then all tiles above in
	 * the same column are also enabled.
	 */

	loc.row = 0;
	for (loc.col = range->start.col;
	     loc.col < range->start.col + range->size.col;
	     loc.col++) {
		void __iomem *va;
		u32 val, nbitpos;

		nbitpos = (loc.col - range->start.col) * (range->size.row - 1) + loc.row;

		va = adev->base +
		     aie_cal_regoff(adev, loc,
				    AIEMLV2_SHIMPL_COLCLOCK_CTRL_REGOFF);
		val = readl(va);

		if (!((val & AIEMLV2_SHIMPL_COLCLOCK_CTRL_MASK) % 2))
			continue;

		aie_resource_set(&apart->cores_clk_state, nbitpos,
				 range->size.row - 1);
	}
	/*
	 * Set the tiles in use bitmap.
	 * In case of scanning, tiles which are powered on are considered as
	 * tiles in use.
	 */
	bitmap_copy(apart->tiles_inuse.bitmap, apart->cores_clk_state.bitmap,
		    apart->tiles_inuse.total);

	return 0;
}

static int aiemlv2_set_part_clocks(struct aie_partition *apart)
{
	struct aie_range *range = &apart->range;
	struct aie_range prev_range = {};
	struct aie_location loc;
	int ret = -EINVAL;
	u32 prev_ops = 0;

	for (loc.col = 0; loc.col < range->size.col; loc.col++) {
		u32 startbit, col_inuse = 0;

		startbit = loc.col * (range->size.row - 1);

		for (loc.row = range->start.row + 1;
		     loc.row < range->start.row + range->size.row;
		     loc.row++) {
			u32 nbitpos = startbit + loc.row - 1;

			if (aie_resource_testbit(&apart->tiles_inuse, nbitpos)) {
				col_inuse = 1;
				break;
			}
		}

		if (col_inuse) {
			struct aie_range op_range = {
				.start.col = loc.col + range->start.col,
				.size.col = 1,
			};

			ret = aie_resource_set(&apart->tiles_inuse, startbit,
					       apart->range.size.row - 1);
			if (ret)
				return ret;
			ret = aie_resource_set(&apart->cores_clk_state, startbit,
					       apart->range.size.row - 1);
			if (ret)
				return ret;

			if (!prev_ops) {
				prev_range = op_range;
				prev_ops = AIE_PART_INIT_OPT_ENB_COLCLK_BUFF;
				continue;
			}
			if (prev_ops == AIE_PART_INIT_OPT_ENB_COLCLK_BUFF &&
			    ((prev_range.start.col + prev_range.size.col) == op_range.start.col)) {
				prev_range.size.col += op_range.size.col;
				continue;
			}
			ret = aie_part_pm_ops(apart, NULL, prev_ops, prev_range, 0);
			if (ret)
				return ret;
			prev_ops = AIE_PART_INIT_OPT_ENB_COLCLK_BUFF;
			prev_range = op_range;
		} else {
			struct aie_range op_range = {
				.start.col = loc.col + range->start.col,
				.size.col = 1,
			};

			ret = aie_resource_clear(&apart->tiles_inuse, startbit,
						 apart->range.size.row - 1);
			if (ret)
				return ret;
			ret = aie_resource_clear(&apart->cores_clk_state, startbit,
						 apart->range.size.row - 1);
			if (ret)
				return ret;
			if (!prev_ops) {
				prev_range = op_range;
				prev_ops = AIE_PART_INIT_OPT_DIS_COLCLK_BUFF;
				continue;
			}
			if (prev_ops == AIE_PART_INIT_OPT_DIS_COLCLK_BUFF &&
			    ((prev_range.start.col + prev_range.size.col) == op_range.start.col)) {
				prev_range.size.col += op_range.size.col;
				continue;
			}
			ret = aie_part_pm_ops(apart, NULL, prev_ops, prev_range, 0);
			if (ret)
				return ret;
			prev_ops = AIE_PART_INIT_OPT_DIS_COLCLK_BUFF;
			prev_range = op_range;
		}
	}
	if (prev_ops)
		ret = aie_part_pm_ops(apart, NULL, prev_ops, prev_range, 0);
	if (ret)
		return ret;
	return aie_part_pm_ops_flush(apart);
}

static const struct aie_tile_operations aiemlv2_ops = {
	.get_tile_type = aiemlv2_get_tile_type,
	.scan_part_clocks = aiemlv2_scan_part_clocks,
	.set_part_clocks = aiemlv2_set_part_clocks,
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
