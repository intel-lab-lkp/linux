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
 * @scan_part_clocks: scan partition modules to check whether the modules are
 *		      clock gated or not, and update the soft clock states
 *		      structure. It is required to be called when the partition
 *		      is requested so that the driver knows which modules are
 *		      clock gated when the partition is requested. This function
 *		      expects the caller to apply partition lock before calling
 *		      this function.
 * @set_part_clocks: set partition modules clocks gate registers based on the
 *		     partition clock states bitmap. This function expects the
 *		     caller to apply partition lock before calling this
 *		     function. The caller function will need to set the bitmap
 *		     on which tiles are required to be clocked on.
 * @part_init: initialize partition with user options.
 * @part_teardown: teardown partition
 * Different AI engine device version has its own device
 * operation.
 */
struct aie_tile_operations {
	u32 (*get_tile_type)(struct aie_device *adev, struct aie_location *loc);
	int (*scan_part_clocks)(struct aie_partition *apart);
	int (*set_part_clocks)(struct aie_partition *apart);
	int (*part_init)(struct aie_partition *apart,
			 struct aie_partition_init_args *args);
	int (*part_teardown)(struct aie_partition *apart);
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
 * struct aie_op_start_num_col - start/number of columns op
 * @type: operation type
 * @len: operation struct length
 * @start_col: start column
 * @num_col: number of columns
 */
struct aie_op_start_num_col {
	u16 type;
	u16 len;
	u16 start_col;
	u16 num_col;
} __aligned(4);

/**
 * struct aie_op_l2_ctrl_irq - l2 control irq ops
 * @type: operation type.
 * @len: length of the op
 * @irq: irq value to be written to l2
 */
struct  aie_op_l2_ctrl_irq {
	u16 type;
	u16 len;
	u16 irq;
} __aligned(4);

/**
 * struct aie_op_type_len - op that just needs type
 * @type: operation type
 * @len: length of the op
 */
struct aie_op_type_len {
	u16 type;
	u16 len;
} __aligned(4);

/**
 * struct aie_op_hw_err - hardware error op
 * @type: operation type
 * @len: length of the op
 * @val: value of hardware interrupt mask or irq number
 */
struct aie_op_hw_err {
	u16 type;
	u16 len;
	u16 val;
} __aligned(4);

/**
 * struct aie_op_uc_zeroisation - zeroize uc memory op
 * @type: operation type
 * @len: length of the op
 * @flag: flag contains the following data:
 *	  bit(2) - zeroize uc data memory
 *	  bit(1) - zeroize uc private data memory
 *	  bit(0) - zeroize uc program memory
 */
struct aie_op_uc_zeroisation {
	u16 type;
	u16 len;
	u16 flag;
} __aligned(4);

/**
 * struct aie_op_handshake - set handshake region op
 * @type: operation type
 * @len: length of the op
 * @offset: handshake region offset
 * @high_addr: high part of physical address of buffer with handshake data
 * @low_addr: low part of physical address of buffer with handshake data
 */
struct aie_op_handshake {
	u16 type;
	u16 len;
	u32 offset;
	u32 high_addr;
	u32 low_addr;
} __aligned(4);

/**
 * struct aie_op_nmu_switch - nmu switch ops
 * @type: operation type
 * @len: length of the op
 * @c0_route: where to route nmu data in col 0
 * @c1_route: where to route nmu data in col 1
 */
struct aie_op_nmu_switch {
	u16 type;
	u16 len;
	u16 c0_route;
	u16 c1_route;
} __aligned(4);

/**
 * struct aie_op_aximm_isolation - set axi isolation ops
 * @type: operation type
 * @len: length of the op
 * @traffic: value to write to axi isolation register
 */
struct aie_op_aximm_isolation {
	u16 type;
	u16 len;
	u16 traffic;
} __aligned(4);

/**
 * struct aie_op_ecc_scrub_period - set ecc scrub period op
 * @type: operation type
 * @len: length of the op
 * @scrub_period: ECC scrub period
 */
struct aie_op_ecc_scrub_period {
	u16 type;
	u16 len;
	u16 scrub_period;
} __aligned(4);

/**
 * struct aie_op_tlast - tlast errors op
 * @type: operation type
 * @len: length of the op
 * @state: state of the op
 */
struct aie_op_tlast {
	u16 type;
	u16 len;
	u16 state;
} __aligned(4);

/**
 * struct aie_pm_ops - AI engine pm calls struct.
 * @pkt_va: pm ops data virtual address.
 * @pkt_dma: pm ops data dma address.
 * @size: size of pkt_va.
 * @offset: offset within pkt_va;
 * @op_range: pointer to pkt_va for latest range. All op headers added at offset
 *	      will be for this range.
 */
struct aie_pm_ops {
	void *pkt_va;
	dma_addr_t pkt_dma;
	size_t size;
	size_t offset;
	struct aie_op_start_num_col *op_range;
};

/**
 * struct aie_op_handshake_addr - AI engine handshake region
 * @hs_va: virtual address of handshake buffer
 * @size: size of buffer.
 * @offset: offset into buffer;
 * @hs_dma: dma address of handshake buffer
 */
struct aie_op_handshake_addr {
	void *hs_va;
	size_t size;
	size_t offset;
	dma_addr_t hs_dma;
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
 * @cores_clk_state: bitmap to indicate the power state of core and mem tiles
 * @tiles_inuse: bitmap to indicate if a tile is in use
 * @mlock: protection for AI engine partition operations
 * @pm_ops: pm ops pkt and metadata for pm firmware calls
 */
struct aie_partition {
	struct list_head node;
	struct device dev;
	struct aie_device *adev;
	struct aie_range range;
	struct aie_resource cores_clk_state;
	struct aie_resource tiles_inuse;
	struct mutex mlock;
	struct aie_pm_ops pm_ops;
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

/**
 * aie_cal_regoff() - calculate register offset to the whole AI engine
 *		      device start address
 * @adev: AI engine device
 * @loc: AI engine tile location
 * @regoff_intile: register offset within a tile
 *
 * Return: register offset to the whole AI engine device start address
 */
static inline u32 aie_cal_regoff(struct aie_device *adev,
				 struct aie_location loc, u32 regoff_intile)
{
	return regoff_intile + (loc.col << adev->col_shift) +
	       (loc.row << adev->row_shift);
}

void aiemlv2_device_init(struct aie_device *adev);
struct aie_partition *aie_part_create(struct aie_device *adev,
				      u8 start_col, u8 num_col);
void aie_part_release(struct aie_partition *apart);
int aie_part_init_clk_state(struct aie_partition *apart);
int aie_part_scan_clk_state(struct aie_partition *apart);
int aie_part_request_tiles(struct aie_partition *apart, u32 num_tiles,
			   struct aie_location *locs);
int aie_part_release_tiles(struct aie_partition *apart, u32 num_tiles,
			   struct aie_location *locs);
int aie_resource_initialize(struct aie_resource *res, int count);
void aie_resource_uninitialize(struct aie_resource *res);
int aie_resource_check_region(struct aie_resource *res, u32 start,
			      u32 count);
int aie_resource_get_region(struct aie_resource *res, u32 start,
			    u32 count);
void aie_resource_put_region(struct aie_resource *res, int start, u32 count);
int aie_resource_set(struct aie_resource *res, u32 start, u32 count);
int aie_resource_clear(struct aie_resource *res, u32 start, u32 count);
int aie_resource_clear_all(struct aie_resource *res);
bool aie_resource_testbit(struct aie_resource *res, u32 bit);
int aie_part_pm_ops_create(struct aie_partition *apart);
void aie_part_pm_ops_destroy(struct aie_partition *apart);
int aie_part_pm_ops_flush(struct aie_partition *apart);
int aie_part_pm_ops(struct aie_partition *apart, void *data, u32 type,
		    struct aie_range range, bool flush);
int aie_part_maskpoll_register(struct aie_partition *apart, u32 offset, u32 data,
			       u32 mask, u32 timeout);
#endif /* AIE_INTERNAL_H */
