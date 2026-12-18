// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2016 BayLibre, SAS
 * Author: Neil Armstrong <narmstrong@baylibre.com>
 * Copyright (C) 2015 Amlogic, Inc. All rights reserved.
 * Copyright (C) 2014 Endless Mobile
 *
 * Written by:
 *     Jasper St. Pierre <jstpierre@mecheye.net>
 */

#include <linux/bitfield.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "meson_crtc.h"
#include "meson_plane.h"
#include "meson_registers.h"
#include "meson_venc.h"
#include "meson_viu.h"
#include "meson_rdma.h"
#include "meson_vpp.h"
#include "meson_block.h"

/* CRTC definition */

struct meson_crtc {
	struct drm_crtc base;
	struct drm_pending_vblank_event *event;
	struct meson_drm *priv;
	void (*enable_osd1)(struct meson_drm *priv);
	void (*enable_vd1)(struct meson_drm *priv);
	void (*enable_osd1_afbc)(struct meson_drm *priv);
	void (*disable_osd1_afbc)(struct meson_drm *priv);
	unsigned int viu_offset;
	bool vsync_forced;
	bool vsync_disabled;
};
#define to_meson_crtc(x) container_of(x, struct meson_crtc, base)

/* CRTC */

static int meson_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	WRITE_ONCE(meson_crtc->vsync_disabled, false);
	meson_venc_enable_vsync(priv);

	return 0;
}

static void meson_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	if (!meson_crtc->vsync_forced) {
		WRITE_ONCE(meson_crtc->vsync_disabled, true);
		meson_venc_disable_vsync(priv);
	}
}

static struct drm_crtc_state *
meson_crtc_atomic_duplicate_state(struct drm_crtc *crtc)
{
	int crtc_index;
	struct meson_crtc_state *old_state;
	struct meson_crtc_state *new_state;
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	old_state = to_meson_crtc_state(crtc->state);

	new_state = kzalloc_obj(*new_state);
	if (!new_state)
		return NULL;

	/* duplicate drm core state */
	__drm_atomic_helper_crtc_duplicate_state(crtc, &new_state->base);

	/* copy pipeline state */
	memcpy(&new_state->pipe_st,
	       &old_state->pipe_st,
	       sizeof(struct meson_vpu_pipeline_state));
	new_state->pipe_st.plane_mask = 0;
	new_state->pipe_st.block_mask = 0;
	new_state->pipe_st.updated_planes = 0;
	new_state->pipe_st.disabled_planes = 0;
	new_state->pipe_st.committed = false;
	crtc_index = drm_crtc_index(crtc);
	new_state->pipe_st.pipeline = &priv->pipelines[crtc_index];

	return &new_state->base;
}

static void meson_crtc_atomic_destroy_state(struct drm_crtc *crtc,
					    struct drm_crtc_state *state)
{
	struct meson_crtc_state *mstate =
		to_meson_crtc_state(state);

	__drm_atomic_helper_crtc_destroy_state(state);

	kfree(mstate);
}

static struct drm_crtc_state *
meson_crtc_atomic_create_state(struct drm_crtc *crtc)
{
	struct meson_crtc_state *state;
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	state = kzalloc_obj(*state);
	if (!state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_crtc_state_init(&state->base, crtc);
	state->pipe_st.pipeline = &priv->pipelines[drm_crtc_index(crtc)];

	return &state->base;
}

static void meson_crtc_destroy(struct drm_crtc *crtc)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	meson_vpu_pipeline_destroy(&priv->pipelines[drm_crtc_index(crtc)]);
	drm_crtc_cleanup(crtc);
}

static const struct drm_crtc_funcs meson_crtc_funcs = {
	.atomic_destroy_state	= meson_crtc_atomic_destroy_state,
	.atomic_duplicate_state = meson_crtc_atomic_duplicate_state,
	.destroy		= meson_crtc_destroy,
	.page_flip		= drm_atomic_helper_page_flip,
	.atomic_create_state = meson_crtc_atomic_create_state,
	.set_config             = drm_atomic_helper_set_config,
	.enable_vblank		= meson_crtc_enable_vblank,
	.disable_vblank		= meson_crtc_disable_vblank,

};

static void meson_crtc_atomic_enable(struct drm_crtc *crtc,
					  struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state = crtc->state;

	DRM_DEBUG_DRIVER("\n");

	if (!crtc_state) {
		DRM_ERROR("Invalid crtc_state\n");
		return;
	}

	drm_crtc_vblank_on(crtc);
}

static void meson_crtc_pipeline_commit(struct drm_crtc *crtc,
				       struct drm_atomic_commit *state)
{
	struct drm_crtc_state *new_crtc_state;
	struct drm_crtc_state *old_crtc_state;
	struct meson_crtc_state *new_state;
	struct meson_crtc_state *old_state;
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	new_crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	old_crtc_state = drm_atomic_get_old_crtc_state(state, crtc);
	if (!new_crtc_state || !old_crtc_state)
		return;

	new_state = to_meson_crtc_state(new_crtc_state);
	if (new_state->pipe_st.committed)
		return;

	old_state = to_meson_crtc_state(old_crtc_state);
	meson_vpu_pipeline_atomic_commit(
		&priv->pipelines[drm_crtc_index(crtc)],
		&old_state->pipe_st, &new_state->pipe_st);
	new_state->pipe_st.committed = true;
}

static void meson_crtc_send_pending_event(struct drm_crtc *crtc)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);

	if (!meson_crtc->event)
		return;

	drm_crtc_send_vblank_event(crtc, meson_crtc->event);
	drm_crtc_vblank_put(crtc);
	meson_crtc->event = NULL;
}

static void meson_crtc_atomic_disable(struct drm_crtc *crtc,
				      struct drm_atomic_commit *state)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;
	unsigned long flags;

	DRM_DEBUG_DRIVER("\n");

	meson_crtc_pipeline_commit(crtc, state);
	drm_crtc_vblank_off(crtc);

	spin_lock_irqsave(&priv->drm->event_lock, flags);
	meson_crtc_send_pending_event(crtc);
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);

	if (crtc->state->event && !crtc->state->active) {
		spin_lock_irq(&crtc->dev->event_lock);
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		spin_unlock_irq(&crtc->dev->event_lock);

		crtc->state->event = NULL;
	}
}

static int meson_crtc_atomic_check(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state;
	struct meson_crtc_state *meson_crtc_state;
	struct meson_vpu_pipeline_state *pipe_st;

	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	if (!crtc_state)
		return -EINVAL;

	meson_crtc_state = to_meson_crtc_state(crtc_state);
	pipe_st = &meson_crtc_state->pipe_st;

	if (!crtc_state->enable) {
		pipe_st->block_mask = 0;
		return 0;
	}

	return meson_vpu_pipeline_atomic_check(pipe_st->pipeline, pipe_st, state);
}

static void meson_crtc_atomic_flush(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;
	unsigned long flags;

	if (crtc->state->event)
		WARN_ON(drm_crtc_vblank_get(crtc) != 0);

	spin_lock_irqsave(&priv->drm->event_lock, flags);
	if (crtc->state->event) {
		meson_crtc->event = crtc->state->event;
		crtc->state->event = NULL;
	}
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);

	meson_crtc_pipeline_commit(crtc, state);
}

static const struct drm_crtc_helper_funcs meson_crtc_helper_funcs = {
	.atomic_check   = meson_crtc_atomic_check,
	.atomic_flush	= meson_crtc_atomic_flush,
	.atomic_enable	= meson_crtc_atomic_enable,
	.atomic_disable	= meson_crtc_atomic_disable,
};

void meson_crtc_irq(struct meson_drm *priv)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(priv->crtc);
	struct drm_pending_vblank_event *event = NULL;
	unsigned long flags;
	bool vsync_disabled;

	spin_lock_irqsave(&priv->drm->event_lock, flags);

	vsync_disabled = READ_ONCE(meson_crtc->vsync_disabled);
	/* Complete only the event associated with the updates just applied. */
	if (!vsync_disabled) {
		event = meson_crtc->event;
		meson_crtc->event = NULL;
	}

	spin_unlock_irqrestore(&priv->drm->event_lock, flags);

	if (vsync_disabled)
		return;

	drm_crtc_handle_vblank(priv->crtc);

	spin_lock_irqsave(&priv->drm->event_lock, flags);
	if (event) {
		drm_crtc_send_vblank_event(priv->crtc, event);
		drm_crtc_vblank_put(priv->crtc);
	}
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);
}

int meson_crtc_create(struct meson_drm *priv)
{
	struct meson_crtc *meson_crtc;
	struct drm_crtc *crtc;
	struct meson_vpu_pipeline *pipe;
	const struct meson_vpu_data *vpu_data;
	int crtc_index;
	int ret;

	meson_crtc = devm_kzalloc_obj(priv->drm->dev, *meson_crtc);
	if (!meson_crtc)
		return -ENOMEM;

	meson_crtc->priv = priv;
	crtc = &meson_crtc->base;
	ret = drm_crtc_init_with_planes(priv->drm, crtc,
					priv->primary_plane, NULL,
					&meson_crtc_funcs, "meson_crtc");
	if (ret) {
		dev_err(priv->drm->dev, "Failed to init CRTC\n");
		return ret;
	}

	drm_crtc_helper_add(crtc, &meson_crtc_helper_funcs);

	priv->crtc = crtc;
	crtc_index = drm_crtc_index(crtc);
	pipe = &priv->pipelines[crtc_index];
	vpu_data = priv->match_data->vpu_data;
	ret = meson_vpu_pipeline_init(priv->drm->dev, pipe,
			     &vpu_data->pipelines[crtc_index], vpu_data);
	if (ret)
		return ret;

	pipe->crtc = crtc;
	pipe->canvas = priv->canvas;

	pipe->rdma_handle = meson_rdma_channel_register(priv);
	if (IS_ERR(pipe->rdma_handle)) {
		ret = PTR_ERR(pipe->rdma_handle);
		pipe->rdma_handle = NULL;
		goto err_pipeline;
	}

	ret = meson_vpu_pipeline_init_block(pipe);
	if (ret)
		goto err_pipeline;

	return 0;

err_pipeline:
	meson_vpu_pipeline_destroy(pipe);
	drm_crtc_cleanup(crtc);

	return ret;
}
