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
#define AIEMLV2_SHIMNOC_AXI_OUTSTANDING_TX_REGOFF	0x00002120U
#define AIEMLV2_SHIMPL_COLCLOCK_CTRL_REGOFF		0x0007FF20U
#define AIEMLV2_SHIMUC_AXI_OUTSTANDING_TX_REGOFF	0x000C0024U

/*
 * Register masks
 */
#define AIEMLV2_SHIMNOC_AXI_OUTSTANDING_TX_MASK		BIT(0)
#define AIEMLV2_SHIMPL_COLCLOCK_CTRL_MASK		GENMASK(1, 0)
#define AIEMLV2_SHIMUC_AXI_OUTSTANDING_TX_MASK		GENMASK(1, 0)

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

static int aiemlv2_maskpoll_uc_outstanding_aximm_txn(struct aie_partition *apart)
{
	u32 end_col = apart->range.start.col + apart->range.size.col;
	struct aie_location loc = {.row = 0};
	int ret = 0;
	u32 regoff;

	for (loc.col = apart->range.start.col; loc.col < end_col; loc.col++) {
		regoff = aie_cal_regoff(apart->adev, loc,
					AIEMLV2_SHIMUC_AXI_OUTSTANDING_TX_REGOFF);
		ret = aie_part_maskpoll_register(apart, regoff, 0x0,
						 AIEMLV2_SHIMUC_AXI_OUTSTANDING_TX_MASK,
						 2000000);
		if (ret < 0) {
			dev_err(&apart->dev,
				"failed due to outstanding UC AXIMM transactions!\n");
			return ret;
		}
	}

	return 0;
}

static int aiemlv2_maskpoll_noc_outstanding_aximm_txn(struct aie_partition *apart)
{
	u32 end_col = apart->range.start.col + apart->range.size.col;
	struct aie_location loc = {.row = 0};
	int ret = 0;
	u32 regoff;

	for (loc.col = apart->range.start.col; loc.col < end_col; loc.col++) {
		regoff = aie_cal_regoff(apart->adev, loc,
					AIEMLV2_SHIMNOC_AXI_OUTSTANDING_TX_REGOFF);
		ret = aie_part_maskpoll_register(apart, regoff, 0x0,
						 AIEMLV2_SHIMNOC_AXI_OUTSTANDING_TX_MASK,
						 2000000);
		if (ret < 0) {
			dev_err(&apart->dev,
				"failed due to outstanding NoC AXIMM transactions!\n");
			return ret;
		}
	}

	return 0;
}

static int aiemlv2_part_init(struct aie_partition *apart,
			     struct aie_partition_init_args *args)
{
	u32 opts;
	int ret;

	mutex_lock(&apart->mlock);
	opts = AIE_PART_INIT_OPT_ENB_UC_DMA_PAUSE | AIE_PART_INIT_OPT_ENB_NOC_DMA_PAUSE;
	ret = aie_part_pm_ops(apart, NULL, opts, apart->range, 1);
	if (ret)
		goto out;

	ret = aiemlv2_maskpoll_noc_outstanding_aximm_txn(apart);
	if (ret)
		goto out;

	ret = aiemlv2_maskpoll_uc_outstanding_aximm_txn(apart);
	if (ret)
		goto out;

	aie_resource_clear_all(&apart->tiles_inuse);
	aie_resource_clear_all(&apart->cores_clk_state);

	/* First lets send non-data aie_op_type_len ops */
	opts = 0;
	/* This operation will do first 4 steps of sequence */
	opts |= (args->init_opts & AIE_PART_INIT_OPT_COLUMN_RST);
	opts |= (args->init_opts & AIE_PART_INIT_OPT_SHIM_RST);
	opts |= (args->init_opts & AIE_PART_INIT_OPT_BLOCK_NOCAXIMMERR);
	opts |= (args->init_opts & AIE_PART_INIT_OPT_ENB_COLCLK_BUFF);

	/*
	 * push opts to pm and flush, these ops need to be completed before we
	 * call the next ones
	 */
	ret = aie_part_pm_ops(apart, NULL, opts, apart->range, 1);
	if (ret) {
		dev_err(&apart->dev, "pm ops: 0x%x failed: %d\n", opts, ret);
		goto out;
	}

	if (args->init_opts & AIE_PART_INIT_OPT_ZEROIZEMEM) {
		opts |= AIE_PART_INIT_OPT_ZEROIZEMEM;
		ret = aie_part_pm_ops(apart, NULL, AIE_PART_INIT_OPT_ZEROIZEMEM,
				      apart->range, 1);
		if (ret)
			goto out;
	}

	if (args->init_opts & AIE_PART_INIT_OPT_UC_ZEROIZATION) {
		u16 data = 0x6;

		opts |= AIE_PART_INIT_OPT_UC_ZEROIZATION;
		ret = aie_part_pm_ops(apart, &data, AIE_PART_INIT_OPT_UC_ZEROIZATION,
				      apart->range, 1);
		if (ret)
			goto out;
	}

	if (args->init_opts & AIE_PART_INIT_OPT_NMU_CONFIG) {
		struct aie_range range = {0};

		opts |= AIE_PART_INIT_OPT_NMU_CONFIG;
		if (apart->range.start.col == 0) {
			range.size.col = 2;
			ret = aie_part_pm_ops(apart, NULL, AIE_PART_INIT_OPT_NMU_CONFIG,
					      range, 0);
			if (ret)
				goto out;
		}
	}

	if (args->init_opts & AIE_PART_INIT_OPT_HW_ERR_INT) {
		u16 data = 0;

		opts |= AIE_PART_INIT_OPT_HW_ERR_INT;
		ret = aie_part_pm_ops(apart, &data, AIE_PART_INIT_OPT_HW_ERR_INT,
				      apart->range, 0);
		if (ret)
			goto out;
	}

	if (args->init_opts & AIE_PART_INIT_OPT_HW_ERR_MASK) {
		u16 data = 0x2;

		opts |= AIE_PART_INIT_OPT_HW_ERR_MASK;
		ret = aie_part_pm_ops(apart, &data, AIE_PART_INIT_OPT_HW_ERR_MASK,
				      apart->range, 0);
		if (ret)
			goto out;
	}

	if (args->init_opts & AIE_PART_INIT_OPT_SET_ECC_SCRUB_PERIOD) {
		u16 data;

		if (args->ecc_scrub > U16_MAX) {
			ret = -EINVAL;
			goto out;
		}

		data = args->ecc_scrub;
		opts |= AIE_PART_INIT_OPT_SET_ECC_SCRUB_PERIOD;
		ret = aie_part_pm_ops(apart, &data,
				      AIE_PART_INIT_OPT_SET_ECC_SCRUB_PERIOD,
				      apart->range, 0);
		if (ret)
			goto out;
	}

	if (args->init_opts & AIE_PART_INIT_OPT_UC_ENB_MEM_PRIV) {
		opts |= AIE_PART_INIT_OPT_UC_ENB_MEM_PRIV;

		ret = aie_part_pm_ops(apart, NULL, AIE_PART_INIT_OPT_UC_ENB_MEM_PRIV,
				      apart->range, 0);
		if (ret)
			goto out;
	}

	/* Request tile locations */
	ret = aie_part_request_tiles(apart, args->num_tiles, args->locs);
	if (ret)
		goto out;

	if (args->init_opts & AIE_PART_INIT_OPT_DIS_TLAST_ERROR) {
		u16 data = 0;

		opts |= AIE_PART_INIT_OPT_DIS_TLAST_ERROR;
		ret = aie_part_pm_ops(apart, &data,
				      AIE_PART_INIT_OPT_DIS_TLAST_ERROR,
				      apart->range, 1);
		if (ret)
			goto out;
	}

	if (opts != args->init_opts)
		dev_warn(&apart->dev, "Invalid init_opts: 0x%x\n", opts ^ args->init_opts);

out:
	mutex_unlock(&apart->mlock);
	return ret;
}

static int aiemlv2_part_teardown(struct aie_partition *apart)
{
	u32 opts;
	u16 data;
	int ret;

	mutex_lock(&apart->mlock);

	opts = AIE_PART_INIT_OPT_ENB_UC_DMA_PAUSE | AIE_PART_INIT_OPT_ENB_NOC_DMA_PAUSE;
	ret = aie_part_pm_ops(apart, NULL, opts, apart->range, 1);
	if (ret)
		goto out;

	ret = aiemlv2_maskpoll_noc_outstanding_aximm_txn(apart);
	if (ret)
		goto out;

	ret = aiemlv2_maskpoll_uc_outstanding_aximm_txn(apart);
	if (ret)
		goto out;

	opts = AIE_PART_INIT_OPT_COLUMN_RST |
	       AIE_PART_INIT_OPT_SHIM_RST |
	       AIE_PART_INIT_OPT_ZEROIZEMEM;
	ret = aie_part_pm_ops(apart, NULL, opts, apart->range, 0);
	if (ret)
		goto out;

	/* Zeroizes the uc-DM and uc shared DM */
	data = 0x6;
	ret = aie_part_pm_ops(apart, &data, AIE_PART_INIT_OPT_UC_ZEROIZATION, apart->range, 1);
	if (ret)
		goto out;
	ret = aie_part_pm_ops(apart, NULL, AIE_PART_INIT_OPT_DIS_COLCLK_BUFF, apart->range, 0);
	if (ret)
		goto out;
	ret = aie_part_pm_ops_flush(apart);
	if (ret)
		goto out;

	/* Clear resources */
	aie_resource_clear_all(&apart->tiles_inuse);
	aie_resource_clear_all(&apart->cores_clk_state);

out:
	mutex_unlock(&apart->mlock);

	return ret;
}

static const struct aie_tile_operations aiemlv2_ops = {
	.get_tile_type = aiemlv2_get_tile_type,
	.scan_part_clocks = aiemlv2_scan_part_clocks,
	.set_part_clocks = aiemlv2_set_part_clocks,
	.part_init = aiemlv2_part_init,
	.part_teardown = aiemlv2_part_teardown,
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
