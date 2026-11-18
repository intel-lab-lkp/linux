// SPDX-License-Identifier: GPL-2.0
/*
 * AMD AI Engine clock operations
 *
 * Copyright(C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/amd-ai-engine.h>
#include <linux/clk.h>
#include <linux/firmware/xlnx-zynqmp.h>
#include <linux/list.h>
#include <linux/mutex.h>

#include "ai-engine-internal.h"

/**
 * aie_part_init_clk_state() - initialize clock state and tiles in use bitmaps
 * @apart: AI engine partition
 *
 * Return: error code for error 0 for success
 */
int aie_part_init_clk_state(struct aie_partition *apart)
{
	u32 num_tiles;
	int ret;

	/* SHIM row always enabled so it is not needed in the bitmap */
	num_tiles = apart->range.size.col * (apart->range.size.row - 1);
	ret = aie_resource_initialize(&apart->cores_clk_state, num_tiles);
	if (ret) {
		dev_err(&apart->dev, "failed to initialize clock state resource.\n");
		return ret;
	}

	ret = aie_resource_initialize(&apart->tiles_inuse, num_tiles);
	if (ret) {
		dev_err(&apart->dev, "failed to initialize tiles in use resource.\n");
		aie_resource_uninitialize(&apart->cores_clk_state);
		return ret;
	}

	return 0;
}

/**
 * aie_part_get_clk_state_bit() - return bit position of the clock state of a
 *				  tile
 * @apart: AI engine partition
 * @loc: AI engine tile location
 *
 * Return: bit position for success, negative value for failure
 */
static int aie_part_get_clk_state_bit(struct aie_partition *apart,
				      struct aie_location *loc)
{
	u32 ttype = apart->adev->ops->get_tile_type(apart->adev, loc);

	if (ttype != AIE_TILE_TYPE_TILE && ttype != AIE_TILE_TYPE_MEMORY)
		return -EINVAL;

	if (loc->col < apart->range.start.col)
		return -EINVAL;

	return (loc->col - apart->range.start.col) *
	       (apart->range.size.row - 1) + loc->row - 1;
}

/**
 * aie_part_scan_clk_state() - scan the clock states of tiles of the AI engine
 *			       partition
 * @apart: AI engine partition
 *
 * Return: 0 for success, negative value for failure.
 *
 * This function will scan the clock status of both the memory and core
 * modules.
 */
int aie_part_scan_clk_state(struct aie_partition *apart)
{
	return apart->adev->ops->scan_part_clocks(apart);
}

/**
 * aie_part_request_tiles() - request tiles from an AI engine partition.
 * @apart: AI engine partition
 * @num_tiles: number of tiles to request. If it is 0, it means all tiles
 * @locs: the AI engine tiles locations array which will be requested
 *
 * Return: 0 for success, negative value for failure.
 *
 * This function will enable clocks of the specified tiles.
 */
int aie_part_request_tiles(struct aie_partition *apart, u32 num_tiles,
			   struct aie_location *locs)
{
	int ret;

	if (num_tiles == 0) {
		aie_resource_set(&apart->tiles_inuse, 0,
				 apart->tiles_inuse.total);
	} else {
		u32 n;

		if (!locs)
			return -EINVAL;

		for (n = 0; n < num_tiles; n++) {
			int bit = aie_part_get_clk_state_bit(apart, &locs[n]);

			if (bit >= 0)
				aie_resource_set(&apart->tiles_inuse, bit, 1);
		}
	}
	ret = apart->adev->ops->set_part_clocks(apart);

	return ret;
}

/**
 * aie_part_release_tiles() - release tiles from an AI engine partition.
 * @apart: AI engine partition
 * @num_tiles: number of tiles to release. If it is 0, it means all tiles
 * @locs: the AI engine tiles locations array which will be released
 *
 * Return: 0 for success, negative value for failure.
 *
 * This function will disable clocks of the specified tiles.
 */
int aie_part_release_tiles(struct aie_partition *apart, u32 num_tiles,
			   struct aie_location *locs)
{
	int ret;

	if (num_tiles == 0) {
		aie_resource_clear(&apart->tiles_inuse, 0,
				   apart->tiles_inuse.total);
	} else {
		u32 n;

		if (!locs)
			return -EINVAL;

		for (n = 0; n < num_tiles; n++) {
			int bit = aie_part_get_clk_state_bit(apart, &locs[n]);

			if (bit >= 0)
				aie_resource_clear(&apart->tiles_inuse, bit, 1);
		}
	}

	ret = apart->adev->ops->set_part_clocks(apart);

	return ret;
}
