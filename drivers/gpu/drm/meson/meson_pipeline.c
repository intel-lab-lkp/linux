// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 * Author: Ao Xu <ao.xu@amlogic.com>
 */

#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_atomic.h>
#include <drm/drm_crtc.h>
#include <drm/drm_plane.h>

#include "meson_pipeline.h"
#include "meson_block.h"
#include "meson_rdma.h"

int meson_alloc_canvases(struct meson_canvas *canvas, u8 *ids, int count)
{
	int ret, i;

	for (i = 0; i < count; i++) {
		ret = meson_canvas_alloc(canvas, &ids[i]);
		if (ret) {
		/* rollback */
			while (--i >= 0)
				meson_canvas_free(canvas, ids[i]);
			return ret;
		}
	}

	return 0;
}

void meson_free_canvases(struct meson_canvas *canvas, u8 *ids, int count)
{
	int i;

	for (i = 0; i < count; i++)
		meson_canvas_free(canvas, ids[i]);
}

static struct meson_vpu_block *
meson_vpu_pipeline_get_block(struct meson_vpu_pipeline *pipe,
			     enum meson_vpu_block_id id)
{
	int i;

	for (i = 0; i < pipe->num_blocks; i++)
		if (pipe->blocks[i].desc->id == id)
			return &pipe->blocks[i];

	return NULL;
}

static void
meson_vpu_pipeline_add_block(struct meson_vpu_pipeline *pipe,
			     struct meson_vpu_pipeline_state *pipe_state,
			     enum meson_vpu_block_id id)
{
	if (meson_vpu_pipeline_get_block(pipe, id))
		pipe_state->block_mask |= BIT_ULL(id);
}

static void
meson_vpu_pipeline_build_block_mask(struct meson_vpu_pipeline *pipe,
				    struct meson_vpu_pipeline_state *pipe_state)
{
	const struct meson_vpu_pipeline_desc *desc = pipe->desc;
	int i, j;

	pipe_state->block_mask = 0;

	for (i = 0; i < desc->num_planes; i++) {
		const struct meson_vpu_plane_desc *plane = &desc->planes[i];

		if (!(pipe_state->plane_mask & BIT(plane->plane_index)))
			continue;

		for (j = 0; j < plane->num_blocks; j++)
			meson_vpu_pipeline_add_block(pipe, pipe_state,
						     plane->blocks[j]);
	}

	if (pipe_state->plane_mask)
		for (j = 0; j < desc->num_common_blocks; j++)
			meson_vpu_pipeline_add_block(pipe, pipe_state,
						     desc->common_blocks[j]);
}

static void
meson_vpu_pipeline_rebuild_plane_mask(struct meson_vpu_pipeline_state *pipe_state,
				      struct drm_atomic_commit *state,
				      struct drm_crtc *crtc)
{
	struct drm_plane *plane;

	pipe_state->plane_mask = 0;
	list_for_each_entry(plane, &crtc->dev->mode_config.plane_list, head) {
		struct drm_plane_state *plane_state;
		unsigned int index = drm_plane_index(plane);

		if (index >= MESON_MAX_PLANES)
			continue;

		plane_state = drm_atomic_get_new_plane_state(state, plane);
		if (!plane_state)
			plane_state = plane->state;

		if (plane_state && plane_state->crtc == crtc && plane_state->fb) {
			pipe_state->plane_mask |= BIT(index);
			pipe_state->plane_info[index].enable = true;
			pipe_state->plane_info[index].fb = plane_state->fb;
		} else {
			pipe_state->plane_info[index].enable = false;
			pipe_state->plane_info[index].fb = NULL;
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Pipeline lifecycle                                                        */
/* ------------------------------------------------------------------------- */
int meson_vpu_pipeline_init(struct device *dev, struct meson_vpu_pipeline *pipeline,
			    const struct meson_vpu_pipeline_desc *desc,
			    const struct meson_vpu_data *data)
{
	int i;
	struct meson_vpu_block *block;
	enum meson_vpu_block_id id;

	pipeline->desc = desc;
	pipeline->num_blocks = desc->num_blocks;

	pipeline->blocks = devm_kcalloc(dev, desc->num_blocks,
					sizeof(*pipeline->blocks), GFP_KERNEL);
	if (!pipeline->blocks)
		return -ENOMEM;

	for (i = 0; i < pipeline->num_blocks; i++) {
		id = desc->blocks[i];
		block = &pipeline->blocks[i];

		if (id >= MESON_MAX_BLOCK || !data->variants)
			return -EINVAL;

		block->pipeline = pipeline;
		block->desc = &meson_blocks[id];
		block->ops = block->desc->ops;
		block->variant = &data->variants[id];
	}

	return 0;
}

void meson_vpu_pipeline_destroy(struct meson_vpu_pipeline *pipe)
{
	int i;

	if (!pipe->blocks)
		return;

	for (i = pipe->num_blocks - 1; i >= 0; i--) {
		struct meson_vpu_block *block = &pipe->blocks[i];

		if (block->initialized && block->ops && block->ops->fini_block)
			block->ops->fini_block(block);
		block->initialized = false;
	}

	if (!IS_ERR_OR_NULL(pipe->rdma_handle)) {
		meson_rdma_channel_unregister(pipe->rdma_handle);
		pipe->rdma_handle = NULL;
	}
}

int meson_vpu_pipeline_atomic_check(struct meson_vpu_pipeline *pipe,
				    struct meson_vpu_pipeline_state *pipe_state,
				    struct drm_atomic_commit *state)
{
	int i;

	meson_vpu_pipeline_rebuild_plane_mask(pipe_state, state, pipe->crtc);
	meson_vpu_pipeline_build_block_mask(pipe, pipe_state);

	for (i = 0; i < pipe->num_blocks; i++) {
		struct meson_vpu_block *block = &pipe->blocks[i];
		int ret;

		if (!(pipe_state->block_mask & BIT_ULL(block->desc->id)))
			continue;

		if (block->ops && block->ops->atomic_check) {
			ret = block->ops->atomic_check(block, pipe_state);
			if (ret)
				return ret;
		}
	}

	return 0;
}

int meson_vpu_pipeline_init_block(struct meson_vpu_pipeline *pipe)
{
	int i, ret;
	struct meson_vpu_block *block;

	for (i = 0; i < pipe->num_blocks; i++) {
		block = &pipe->blocks[i];

		if (block->ops && block->ops->init_block) {
			ret = block->ops->init_block(block, pipe);
			if (ret)
				goto err_fini;
		}
		block->initialized = true;
	}

	return 0;

err_fini:
	while (i--) {
		block = &pipe->blocks[i];
		if (block->initialized && block->ops && block->ops->fini_block)
			block->ops->fini_block(block);
		block->initialized = false;
	}

	return ret;
}

void meson_vpu_pipeline_plane_update(struct meson_vpu_pipeline_state *pipe_state,
				     unsigned int plane_index)
{
	if (plane_index < MESON_MAX_PLANES)
		pipe_state->updated_planes |= BIT(plane_index);
}

void meson_vpu_pipeline_plane_disable(struct meson_vpu_pipeline_state *pipe_state,
				      unsigned int plane_index)
{
	if (plane_index < MESON_MAX_PLANES)
		pipe_state->disabled_planes |= BIT(plane_index);
}

bool meson_vpu_pipeline_format_mod_supported(struct meson_vpu_pipeline *pipe,
					     u32 format, u64 modifier)
{
	int i;
	struct meson_vpu_block *block;

	for (i = 0; i < pipe->num_blocks; i++) {
		block = &pipe->blocks[i];

		if (block->desc->type != MESON_BLOCK_OSD_AFBC)
			continue;

		if (block->ops && block->ops->format_mod_supported)
			return block->ops->format_mod_supported(block, format,
							modifier);
	}

	return false;
}

void meson_vpu_pipeline_atomic_commit(struct meson_vpu_pipeline *pipe,
				      struct meson_vpu_pipeline_state *old_st,
				      struct meson_vpu_pipeline_state *new_st)
{
	u64 disable_mask, enable_mask;
	int i;
	struct meson_vpu_block *block;

	disable_mask = old_st->block_mask & ~new_st->block_mask;
	enable_mask = new_st->block_mask & ~old_st->block_mask;

	meson_rdma_start(pipe->rdma_handle);

	/* Disable consumers before their upstream producers. */
	for (i = pipe->num_blocks - 1; i >= 0; i--) {
		block = &pipe->blocks[i];

		if (!(disable_mask & BIT_ULL(block->desc->id)))
			continue;

		if (block->ops && block->ops->disable_block)
			block->ops->disable_block(block, new_st);
	}

	/* Configure all active blocks in pipeline topology order. */
	for (i = 0; i < pipe->num_blocks; i++) {
		block = &pipe->blocks[i];

		if (!(new_st->block_mask & BIT_ULL(block->desc->id)))
			continue;

		if (block->ops && block->ops->setup_block)
			block->ops->setup_block(block, new_st);
	}

	/* Enable producers before consumers. */
	for (i = 0; i < pipe->num_blocks; i++) {
		block = &pipe->blocks[i];

		if (!(enable_mask & BIT_ULL(block->desc->id)))
			continue;

		if (block->ops && block->ops->enable_block)
			block->ops->enable_block(block, new_st);
	}

	meson_rdma_channel_config(pipe->rdma_handle, MESON_RDMA_TRIGGER_VIU1_VSYNC,
				  true, false);
}
