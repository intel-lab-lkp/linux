/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AMD AI Engine driver internal header
 *
 * Copyright(C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AIE_INTERNAL_H
#define AIE_INTERNAL_H

#include <linux/amd-ai-engine.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#define AIE_DEVICE_GEN_AIEMLV2	3U

/*
 * Macros for AI engine tile type
 */
enum aie_tile_type {
	AIE_TILE_TYPE_TILE,
	AIE_TILE_TYPE_SHIMPL,
	AIE_TILE_TYPE_SHIMNOC,
	AIE_TILE_TYPE_MEMORY,
	AIE_TILE_TYPE_MAX
};

struct aie_device;
struct aie_partition;

/**
 * struct aie_tile_operations - AI engine device operations
 * @get_tile_type: get type of tile based on tile operation
 * Different AI engine device version has its own device
 * operation.
 */
struct aie_tile_operations {
	u32 (*get_tile_type)(struct aie_device *adev, struct aie_location *loc);
};

/**
 * struct aie_resource - AI engine resource structure
 * @bitmap: resource bitmap
 * @total: total number of resource
 */
struct aie_resource {
	unsigned long *bitmap;
	u32 total;
};

/**
 * struct aie_range - AIE range information
 * @start: start tile location
 * @size: size of the range, number of columns and rows
 */
struct aie_range {
	struct aie_location start;
	struct aie_location size;
};

/**
 * struct aie_tile_attr - AI engine device tile type attributes
 * @start_row: start row
 * @num_rows: number of rows
 */
struct aie_tile_attr {
	u8 start_row;
	u8 num_rows;
};

/**
 * struct aie_device - AI engine device structure
 * @partitions: list of partitions
 * @dev: device pointer for the AI engine device
 * @mlock: protection for AI engine device operations
 * @clk: AI engine device clock
 * @base: AI engine base virtual address
 * @ops: tile operations
 * @cols_res: AI engine columns resources to indicate
 *	      while columns are occupied by partitions.
 * @ttype_attr: tile type attributes
 * @range: range of whole AI engine
 * @array_shift: array address shift
 * @col_shift: column address shift
 * @row_shift: row address shift
 * @dev_gen: aie hardware device generation
 * @fw_dev_id: AI Engine firmware device ID
 */
struct aie_device {
	struct list_head partitions;
	struct device *dev;
	struct mutex mlock;
	struct clk *clk;
	void __iomem *base;
	const struct aie_tile_operations *ops;
	struct aie_resource cols_res;
	struct aie_tile_attr ttype_attr[AIE_TILE_TYPE_MAX];
	struct aie_range range;
	u32 array_shift;
	u32 col_shift;
	u32 row_shift;
	u32 dev_gen;
	u32 fw_dev_id;
};

/**
 * struct aie_partition - AI engine partition structure
 * @node: list node
 * @dev: AI Engine partition device
 * @adev: pointer to AI device instance
 * @range: range of partition
 * @mlock: protection for AI engine partition operations
 */
struct aie_partition {
	struct list_head node;
	struct device dev;
	struct aie_device *adev;
	struct aie_range range;
	struct mutex mlock;
};

/**
 * struct aie_device_cfg - AI engine device configuration and layout
 * @num_columns: number of columns in the device
 * @mem_start_row: start row index for memory tiles
 * @mem_num_row: number of memory tile rows
 * @core_start_row: start row index for core tiles
 * @core_num_row: number of core tile rows
 * @aie_gen: AI Engine generation
 */
struct aie_device_cfg {
	u8 num_columns;
	u8 mem_start_row;
	u8 mem_num_row;
	u8 core_start_row;
	u8 core_num_row;
	u8 aie_gen;
};

#define dev_to_aiepart(_dev) container_of((_dev), struct aie_partition, dev)

void aiemlv2_device_init(struct aie_device *adev);
struct aie_partition *aie_part_create(struct aie_device *adev,
				      u8 start_col, u8 num_col);
void aie_part_release(struct aie_partition *apart);
int aie_resource_initialize(struct aie_resource *res, int count);
void aie_resource_uninitialize(struct aie_resource *res);
int aie_resource_check_region(struct aie_resource *res, u32 start,
			      u32 count);
int aie_resource_get_region(struct aie_resource *res, u32 start,
			    u32 count);
void aie_resource_put_region(struct aie_resource *res, int start, u32 count);

#endif /* AIE_INTERNAL_H */
