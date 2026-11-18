/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * amd-ai-engine.h - AMD AI engine external interface
 *
 * Copyright(C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef _AMD_AI_ENGINE_H_
#define _AMD_AI_ENGINE_H_

#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>

#define AIE_PART_ID_START_COL_SHIFT	0U
#define AIE_PART_ID_NUM_COLS_SHIFT	8U
#define AIE_PART_ID_START_COL_MASK	(0xFFU << AIE_PART_ID_START_COL_SHIFT)
#define AIE_PART_ID_NUM_COLS_MASK	(0xFFU << AIE_PART_ID_NUM_COLS_SHIFT)

#define aie_part_id_get_val(part_id, F) \
	(((part_id) & AIE_PART_ID_##F ##_MASK) >> AIE_PART_ID_##F ##_SHIFT)
#define aie_part_id_get_start_col(part_id) \
	aie_part_id_get_val((part_id), START_COL)
#define aie_part_id_get_num_cols(part_id) \
	aie_part_id_get_val((part_id), NUM_COLS)
#define aie_calc_part_id(start_col, num_col) \
	(((start_col) << AIE_PART_ID_START_COL_SHIFT) + \
	 ((num_col) << AIE_PART_ID_NUM_COLS_SHIFT))

/**
 * struct aie_partition_req - AIE request partition arguments
 * @partition_id: partition node id. It is used to identify the AI engine
 *		  partition. Its format is:
 *		  Reserved_16bits | start_col_8bits | num_cols_8bits
 * @meta_data: meta data to indicate which resources used by application.
 * @flag: used for application to indicate particular driver requirements
 *	  application wants to have for the partition. e.g. do not clean
 *	  resource when closing the partition.
 */
struct aie_partition_req {
	u32 partition_id;
	u64 meta_data;
	u32 flag;
};

/**
 * struct aie_location - AIE location information
 * @col: column id
 * @row: row id
 */
struct aie_location {
	u32 col;
	u32 row;
};

struct device *aie_partition_request(struct device *dev, struct aie_partition_req *req);
void aie_partition_release(struct device *dev);

#endif
