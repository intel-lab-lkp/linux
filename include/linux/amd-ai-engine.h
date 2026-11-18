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

/**
 * struct aie_location - AIE location information
 * @col: column id
 * @row: row id
 */
struct aie_location {
	u32 col;
	u32 row;
};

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

/*
 * AI engine partition initialize options
 */
#define AIE_PART_INIT_OPT_START_NUM_COL		0U
#define AIE_PART_INIT_OPT_COLUMN_RST		BIT(0)
#define AIE_PART_INIT_OPT_SHIM_RST		BIT(1)
#define AIE_PART_INIT_OPT_BLOCK_NOCAXIMMERR	BIT(2)
#define AIE_PART_INIT_OPT_ISOLATE		BIT(3)
#define AIE_PART_INIT_OPT_ZEROIZEMEM		BIT(4)
#define AIE_PART_INIT_OPT_UC_ENB_MEM_PRIV	BIT(5)
#define AIE_PART_INIT_ERROR_HANDLING		BIT(6)
#define AIE_PART_INIT_OPT_DIS_COLCLK_BUFF	BIT(7)
#define AIE_PART_INIT_OPT_SET_L2_IRQ		BIT(8)
#define AIE_PART_INIT_OPT_HW_ERR_INT		BIT(9)
#define AIE_PART_INIT_OPT_HW_ERR_MASK		BIT(10)
#define AIE_PART_INIT_OPT_SET_ECC_SCRUB_PERIOD	BIT(11)
#define AIE_PART_INIT_OPT_NMU_CONFIG		BIT(12)
#define AIE_PART_INIT_OPT_ENB_COLCLK_BUFF	BIT(13)
#define AIE_PART_INIT_OPT_UC_ZEROIZATION	BIT(14)
#define AIE_PART_INIT_OPT_UC_DIS_MEM_PRIV	BIT(15)
#define AIE_PART_INIT_OPT_ENB_NOC_DMA_PAUSE	BIT(16)
#define AIE_PART_INIT_OPT_ENB_UC_DMA_PAUSE	BIT(17)
#define AIE_PART_INIT_OPT_HW_ERR_STS		BIT(18)
#define AIE_PART_INIT_OPT_DIS_MEM_INTERLEAVE	BIT(19)
#define AIE_PART_INIT_OPT_HANDSHAKE		BIT(20)
#define AIE_PART_INIT_OPT_DIS_TLAST_ERROR	BIT(21)
#define AIE_PART_INIT_OPT_EN_TLAST_ERROR	BIT(22)

/**
 * struct aie_op_handshake_data - AI engine uc handshake region information
 * @addr: handshake data address from where the data needs to be copied.
 * @size: handshake data size.
 * @offset: offset for handshake region update.
 */
struct aie_op_handshake_data {
	void *addr;
	size_t size;
	size_t offset;
	struct aie_location loc;
};

/*
 * struct aie_partition_init_args - AIE partition initialization arguments
 * @locs: Allocated array of tile locations that will be used
 * @num_tiles: Number of tiles to use
 * @init_opts: Partition initialization options
 * @ecc_scrub: ecc_scrub period.
 */
struct aie_partition_init_args {
	struct aie_location *locs;
	u32 num_tiles;
	u32 init_opts;
	u32 ecc_scrub;
};

struct device *aie_partition_request(struct device *dev, struct aie_partition_req *req);
void aie_partition_release(struct device *dev);
int aie_partition_initialize(struct device *dev, struct aie_partition_init_args *args);
int aie_partition_teardown(struct device *dev);
#endif
