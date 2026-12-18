/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 * Author: Ao Xu <ao.xu@amlogic.com>
 *
 * Written by:
 *     Ao Xu <ao.xu@amlogic.com>
 */

#ifndef __MESON_BLOCK_H
#define __MESON_BLOCK_H

#include <linux/types.h>

enum meson_vpu_block_id {
	MESON_OSD1_MIF,
	MESON_OSD_AFBC,
	MESON_OSD1_SCALER,
	MESON_OSDBLEND,
	MESON_VD1_MIF,
	MESON_VD_AFBC,
	MESON_VD1_SCALER,
	MESON_POSTBLEND,
	MESON_MAX_BLOCK,
};

enum meson_vpu_block_type {
	MESON_BLOCK_OSD_MIF,
	MESON_BLOCK_OSD_AFBC,
	MESON_BLOCK_OSD_SCALER,
	MESON_BLOCK_OSDBLEND,
	MESON_BLOCK_VIDEO_MIF,
	MESON_BLOCK_VIDEO_AFBC,
	MESON_BLOCK_VIDEO_SCALER,
	MESON_BLOCK_POSTBLEND,
};

enum meson_vpu_block_cap {
	CAP_OSD_AFBCD,
	CAP_OSD_AFBCD_GXM,
	CAP_OSD_AFBCD_G12A,
	CAP_VPP_BLEND,
	CAP_VPP_BLEND_GXBB,
	CAP_VPP_BLEND_G12A,
	CAP_MAX = 64,
};

struct meson_vpu_block;
struct meson_vpu_block_ops;
struct meson_vpu_pipeline_state;
struct meson_vpu_pipeline;

/*
 * Per-block operations (SoC-specific)
 */
struct meson_vpu_block_ops {
	int (*atomic_check)(struct meson_vpu_block *block,
			    struct meson_vpu_pipeline_state *pipe_st);
	int (*init_block)(struct meson_vpu_block *block,
			   struct meson_vpu_pipeline *pipe);
	void (*enable_block)(struct meson_vpu_block *block,
			     struct meson_vpu_pipeline_state *pipe_st);
	void (*disable_block)(struct meson_vpu_block *block,
			      struct meson_vpu_pipeline_state *pipe_st);
	void (*setup_block)(struct meson_vpu_block *block,
			    struct meson_vpu_pipeline_state *pipe_st);
	void (*fini_block)(struct meson_vpu_block *block);
	bool (*format_mod_supported)(struct meson_vpu_block *block,
				     u32 format, u64 modifier);
};

struct meson_vpu_block_variant {
	u32 reg_offset;
	u64 caps;
	u64 quirks;
};

struct meson_vpu_block_desc {
	enum meson_vpu_block_id id;
	enum meson_vpu_block_type type;
	u8 index;
	const char *name;
	const struct meson_vpu_block_ops *ops;
};

struct meson_vpu_plane_desc {
	u8 plane_index;
	const enum meson_vpu_block_id *blocks;
	u32 num_blocks;
};

struct meson_vpu_pipeline_desc {
	const char *name;

	const enum meson_vpu_block_id *blocks;
	u32 num_blocks;
	const struct meson_vpu_plane_desc *planes;
	u32 num_planes;
	const enum meson_vpu_block_id *common_blocks;
	u32 num_common_blocks;
};

/*
 * Hardware block description (static, SoC-specific)
 */
struct meson_vpu_block {
	const struct meson_vpu_block_desc *desc;
	const struct meson_vpu_block_variant *variant;
	const struct meson_vpu_block_ops *ops;
	struct meson_vpu_pipeline *pipeline;
	bool initialized;
};

struct meson_vpu_data {
	const struct meson_vpu_pipeline_desc *pipelines;
	u32 num_pipelines;

	const struct meson_vpu_block_variant *variants;
};

extern const struct meson_vpu_data gxbb_vpu_data;
extern const struct meson_vpu_data gxm_vpu_data;
extern const struct meson_vpu_data g12_vpu_data;
extern const struct meson_vpu_block_desc meson_blocks[MESON_MAX_BLOCK];

extern const struct meson_vpu_block_ops meson_osd_mif_ops;
extern const struct meson_vpu_block_ops meson_osd_afbc_ops;
extern const struct meson_vpu_block_ops meson_osd_scaler_ops;
extern const struct meson_vpu_block_ops meson_osd_blend_ops;
extern const struct meson_vpu_block_ops meson_vpp_blend_ops;
extern const struct meson_vpu_block_ops meson_vd_mif_ops;
extern const struct meson_vpu_block_ops meson_vd_afbc_ops;
extern const struct meson_vpu_block_ops meson_vd_scaler_ops;

#endif
