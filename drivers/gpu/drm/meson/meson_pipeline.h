/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 * Author: Ao Xu <ao.xu@amlogic.com>
 *
 * Written by:
 *     Ao Xu <ao.xu@amlogic.com>
 */

#ifndef __MESON_PIPELINE_H
#define __MESON_PIPELINE_H

#include <drm/drm_atomic.h>

struct meson_canvas;
struct drm_crtc;
struct meson_vpu_block;
struct meson_vpu_block_state;
struct meson_vpu_data;
struct meson_rdma_channel;

#define MESON_MAX_CRTC  3
#define MESON_MAX_PLANES  4

#define OSD_CANVAS_NUM  2
#define VD_CANVAS_NUM  6

/*
 * One pipeline per CRTC
 */
struct meson_vpu_pipeline {
	u32 pipe_index;
	const struct meson_vpu_pipeline_desc *desc;
	struct drm_crtc *crtc;
	struct meson_vpu_block *blocks;
	u32 num_blocks;
	struct meson_rdma_channel *rdma_handle;

	struct meson_canvas *canvas;
	u8 canvas_osd[OSD_CANVAS_NUM];
	u8 canvas_vd[VD_CANVAS_NUM];
	u8 osd_front_idx;
	u8 front_idx;
};

/*
 * One pipeline_state per atomic commit
 */
/*
 * meson vpu plane info
 */
struct meson_vpu_plane_info {
	struct drm_framebuffer *fb;
	u32 format;
	u64 phy_addr;
	u32 src_x;
	u32 src_y;
	u32 src_w;
	u32 src_h;

	u32 dst_x;
	u32 dst_y;
	u32 dst_w;
	u32 dst_h;

	u32 fb_w;
	u32 fb_h;
	u32 mode_width;
	u32 mode_height;
	u8 global_alpha;
	u8 pixel_blend;

	u8 zorder;

	bool enable;
	bool interlace;
};

struct meson_vpu_pipeline_state {
	struct meson_vpu_plane_info plane_info[MESON_MAX_PLANES];
	u32 plane_mask;
	u64 block_mask;
	u32 updated_planes;
	u32 disabled_planes;
	bool committed;
	struct meson_vpu_pipeline *pipeline;
};

/* lifecycle */
int meson_vpu_pipeline_init(struct device *dev, struct meson_vpu_pipeline *pipeline,
			    const struct meson_vpu_pipeline_desc *desc,
			    const struct meson_vpu_data *data);
void meson_vpu_pipeline_destroy(struct meson_vpu_pipeline *pipe);

/* core ops */
void meson_vpu_pipeline_plane_update(struct meson_vpu_pipeline_state *pipe_state,
				     unsigned int plane_index);
void meson_vpu_pipeline_plane_disable(struct meson_vpu_pipeline_state *pipe_state,
				      unsigned int plane_index);
int meson_vpu_pipeline_init_block(struct meson_vpu_pipeline *pipe);
int meson_vpu_pipeline_atomic_check(struct meson_vpu_pipeline *pipe,
				    struct meson_vpu_pipeline_state *pipe_state,
				    struct drm_atomic_commit *state);
bool meson_vpu_pipeline_format_mod_supported(struct meson_vpu_pipeline *pipe,
					     u32 format, u64 modifier);
void meson_vpu_pipeline_atomic_commit(struct meson_vpu_pipeline *pipe,
				      struct meson_vpu_pipeline_state *old_state,
				      struct meson_vpu_pipeline_state *new_state);

int meson_alloc_canvases(struct meson_canvas *canvas, u8 *ids, int count);
void meson_free_canvases(struct meson_canvas *canvas, u8 *ids, int count);

#endif
