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
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_device.h>
#include <drm/drm_managed.h>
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
#include "meson_osd_afbcd.h"

#define MESON_G12A_VIU_OFFSET	0x5ec0

/* CRTC definition */

struct meson_crtc {
	struct drm_crtc base;
	struct drm_pending_vblank_event *event;
	struct drm_atomic_commit *stalled;
	struct work_struct release_work;
	/* Serialize commit programming and timeout recovery with IRQ removal. */
	struct mutex hw_lock;
	struct meson_drm *priv;
	void (*enable_osd1)(struct meson_drm *priv);
	void (*enable_vd1)(struct meson_drm *priv);
	void (*enable_osd1_afbc)(struct meson_drm *priv);
	void (*disable_osd1_afbc)(struct meson_drm *priv);
	unsigned int viu_offset;
	bool hw_active;
	bool irq_removed;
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

	if (!READ_ONCE(meson_crtc->vsync_forced)) {
		WRITE_ONCE(meson_crtc->vsync_disabled, true);
		meson_venc_disable_vsync(priv);
	}
}

static const struct drm_crtc_funcs meson_crtc_funcs = {
	.atomic_destroy_state	= drm_atomic_helper_crtc_destroy_state,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.destroy		= drm_crtc_cleanup,
	.page_flip		= drm_atomic_helper_page_flip,
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.set_config             = drm_atomic_helper_set_config,
	.enable_vblank		= meson_crtc_enable_vblank,
	.disable_vblank		= meson_crtc_disable_vblank,

};

static void meson_g12a_crtc_atomic_enable(struct drm_crtc *crtc,
					  struct drm_atomic_commit *state)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct drm_crtc_state *crtc_state = crtc->state;
	struct meson_drm *priv = meson_crtc->priv;

	DRM_DEBUG_DRIVER("\n");

	if (!crtc_state) {
		DRM_ERROR("Invalid crtc_state\n");
		return;
	}

	/* VD1 Preblend vertical start/end */
	writel(FIELD_PREP(GENMASK(11, 0), 2303),
	       priv->io_base + _REG(VPP_PREBLEND_VD1_V_START_END));

	/* Setup Blender */
	writel(crtc_state->mode.hdisplay |
	       crtc_state->mode.vdisplay << 16,
	       priv->io_base + _REG(VPP_POSTBLEND_H_SIZE));

	writel_relaxed(0 << 16 |
			(crtc_state->mode.hdisplay - 1),
			priv->io_base + _REG(VPP_OSD1_BLD_H_SCOPE));
	writel_relaxed(0 << 16 |
			(crtc_state->mode.vdisplay - 1),
			priv->io_base + _REG(VPP_OSD1_BLD_V_SCOPE));
	writel_relaxed(crtc_state->mode.hdisplay << 16 |
			crtc_state->mode.vdisplay,
			priv->io_base + _REG(VPP_OUT_H_V_SIZE));

	drm_crtc_vblank_on(crtc);
}

static void meson_crtc_atomic_enable(struct drm_crtc *crtc,
				     struct drm_atomic_commit *state)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct drm_crtc_state *crtc_state = crtc->state;
	struct meson_drm *priv = meson_crtc->priv;

	DRM_DEBUG_DRIVER("\n");

	if (!crtc_state) {
		DRM_ERROR("Invalid crtc_state\n");
		return;
	}

	/* Enable VPP Postblend */
	writel(crtc_state->mode.hdisplay,
	       priv->io_base + _REG(VPP_POSTBLEND_H_SIZE));

	/* VD1 Preblend vertical start/end */
	writel(FIELD_PREP(GENMASK(11, 0), 2303),
			priv->io_base + _REG(VPP_PREBLEND_VD1_V_START_END));

	writel_bits_relaxed(VPP_POSTBLEND_ENABLE, VPP_POSTBLEND_ENABLE,
			    priv->io_base + _REG(VPP_MISC));

	drm_crtc_vblank_on(crtc);
}

static void meson_crtc_disable_osd(struct meson_drm *priv, unsigned int index)
{
	u32 ctrl_stat = index ? VIU_OSD2_CTRL_STAT : VIU_OSD1_CTRL_STAT;

	writel_bits_relaxed(OSD_ENABLE | OSD_BLK0_ENABLE, 0,
			    priv->io_base + _REG(ctrl_stat));
	if (index) {
		writel_bits_relaxed(OSD_BLEND_POSTBLD_SRC_MASK, 0,
				    priv->io_base + _REG(OSD2_BLEND_SRC_CTRL));
		writel_bits_relaxed(VIU_OSD_BLEND_DIN_EN(8), 0,
				    priv->io_base + _REG(VIU_OSD_BLEND_CTRL));
	}
}

static void meson_crtc_flush_osd(struct meson_drm *priv, unsigned int index)
{
	struct meson_osd_state *osd = &priv->viu.osd[index];
	u32 ctrl_stat = index ? VIU_OSD2_CTRL_STAT : VIU_OSD1_CTRL_STAT;
	u32 ctrl_stat2 = index ? VIU_OSD2_CTRL_STAT2 : VIU_OSD1_CTRL_STAT2;
	u32 blk0_cfg = index ? VIU_OSD2_BLK0_CFG_W0 : VIU_OSD1_BLK0_CFG_W0;
	u32 blk0_cfg4 = index ? VIU_OSD2_BLK0_CFG_W4 : VIU_OSD1_BLK0_CFG_W4;
	unsigned int i;

	if (!osd->enabled) {
		meson_crtc_disable_osd(priv, index);
		return;
	}

	if (!index)
		writel_relaxed(osd->ctrl_stat, priv->io_base + _REG(ctrl_stat));
	writel_relaxed(osd->ctrl_stat2, priv->io_base + _REG(ctrl_stat2));
	for (i = 0; i < 4; i++)
		writel_relaxed(osd->blk0_cfg[i],
			       priv->io_base + _REG(blk0_cfg + i));

	writel_relaxed(osd->blk0_cfg[4], priv->io_base + _REG(blk0_cfg4));

	if (!index)
		return;

	meson_canvas_config(priv->canvas, priv->canvas_id_osd[index],
			    osd->addr, osd->stride, osd->height,
			    MESON_CANVAS_WRAP_NONE,
			    MESON_CANVAS_BLKMODE_LINEAR, 0);

	writel_bits_relaxed(OSD_MALI_ALPHA_DIV_EN,
			    osd->alpha_div ? OSD_MALI_ALPHA_DIV_EN : 0,
			    priv->io_base + _REG(VIU_OSD2_MALI_UNPACK_CTRL));
	writel_relaxed(osd->blk0_cfg[3],
		       priv->io_base + _REG(VIU_OSD_BLEND_DIN3_SCOPE_H));
	writel_relaxed(osd->blk0_cfg[4],
		       priv->io_base + _REG(VIU_OSD_BLEND_DIN3_SCOPE_V));
	/*
	 * DIN0 and DIN3 feed DOUT0 and DOUT1 directly. The BLEND1-to-BLEND2
	 * route stays configured but is outside both bypass paths. DIN3 and
	 * VPP scopes stay in CRTC coordinates; BLEND1_SIZE is the clipped
	 * OSD2 raster size without the CRTC offset.
	 */
	writel_relaxed(osd->blend_size,
		       priv->io_base + _REG(VIU_OSD_BLEND_BLEND1_SIZE));
	writel_relaxed((osd->blk0_cfg[3] << 16) | (osd->blk0_cfg[3] >> 16),
		       priv->io_base + _REG(VPP_OSD2_BLD_H_SCOPE));
	writel_relaxed((osd->blk0_cfg[4] << 16) | (osd->blk0_cfg[4] >> 16),
		       priv->io_base + _REG(VPP_OSD2_BLD_V_SCOPE));
	writel_bits_relaxed(VIU_OSD_BLEND_REORDER(3, 0xf) |
			    VIU_OSD_BLEND_DIN_EN(8),
			    VIU_OSD_BLEND_REORDER(3, 2) |
			    VIU_OSD_BLEND_DIN_EN(8),
			    priv->io_base + _REG(VIU_OSD_BLEND_CTRL));
	writel_relaxed(osd->ctrl_stat, priv->io_base + _REG(ctrl_stat));
	/* DIN3 bypasses the OSD blender, so VPP receives straight alpha. */
	writel_bits_relaxed(OSD_BLEND_POSTBLD_SRC_MASK |
			    OSD_BLEND_POSTBLD_PREMULT_EN,
			    OSD_BLEND_POSTBLD_SRC_OSD2,
			    priv->io_base + _REG(OSD2_BLEND_SRC_CTRL));
}

static void meson_crtc_release_work(struct work_struct *work)
{
	struct meson_crtc *meson_crtc = container_of(work, struct meson_crtc, release_work);
	struct drm_crtc *crtc = &meson_crtc->base;
	struct drm_atomic_commit *state;

	spin_lock_irq(&crtc->dev->event_lock);
	state = meson_crtc->stalled;
	if (state && completion_done(&state->crtcs[drm_crtc_index(crtc)].commit->flip_done))
		meson_crtc->stalled = NULL;
	else
		state = NULL;
	spin_unlock_irq(&crtc->dev->event_lock);

	if (state)
		drm_atomic_commit_put(state);
}

static void meson_crtc_wait_for_flip(struct drm_crtc *crtc, struct drm_atomic_commit *state,
				     struct drm_crtc_commit *commit)
{
	struct drm_device *dev = state->dev;
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct drm_atomic_commit *prev = NULL;

	if (!commit || wait_for_completion_timeout(&commit->flip_done, 10 * HZ))
		return;

	drm_err(dev, "[CRTC:%d:%s] flip_done timed out\n", crtc->base.id, crtc->name);

	mutex_lock(&meson_crtc->hw_lock);
	spin_lock_irq(&dev->event_lock);
	if (!meson_crtc->irq_removed && meson_crtc->event &&
	    meson_crtc->event->base.completion == &commit->flip_done) {
		/* The previous release work may not have run yet. */
		prev = meson_crtc->stalled;
		meson_crtc->stalled = drm_atomic_commit_get(state);
		if (!READ_ONCE(meson_crtc->vsync_disabled))
			meson_venc_enable_vsync(meson_crtc->priv);
	}
	spin_unlock_irq(&dev->event_lock);
	mutex_unlock(&meson_crtc->hw_lock);

	if (prev)
		drm_atomic_commit_put(prev);
}

static void meson_crtc_send_state_event(struct drm_crtc_state *state)
{
	struct drm_crtc *crtc = state->crtc;

	spin_lock_irq(&crtc->dev->event_lock);
	if (state->event) {
		drm_crtc_send_vblank_event(crtc, state->event);
		state->event = NULL;
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

void meson_crtc_commit_tail(struct drm_atomic_commit *state)
{
	struct drm_device *dev = state->dev;
	struct drm_crtc_state *old, *new;
	struct drm_crtc *crtc;
	int i;

	/* Meson has one CRTC. A fence can delay this commit past removal. */
	for_each_new_crtc_in_state(state, crtc, new, i) {
		struct meson_crtc *meson_crtc = to_meson_crtc(crtc);

		mutex_lock(&meson_crtc->hw_lock);
		if (meson_crtc->irq_removed) {
			meson_crtc_send_state_event(new);
		} else {
			drm_atomic_helper_commit_modeset_disables(dev, state);
			drm_atomic_helper_commit_modeset_enables(dev, state);
			drm_atomic_helper_commit_planes(dev, state,
							DRM_PLANE_COMMIT_ACTIVE_ONLY |
							DRM_PLANE_COMMIT_NO_DISABLE_AFTER_MODESET);
			meson_crtc->hw_active = new->active;
		}
		mutex_unlock(&meson_crtc->hw_lock);
	}

	drm_atomic_helper_fake_vblank(state);
	drm_atomic_helper_commit_hw_done(state);
	for_each_old_crtc_in_state(state, crtc, old, i)
		meson_crtc_wait_for_flip(crtc, state, old->commit);
	drm_atomic_helper_cleanup_planes(dev, state);
}

bool meson_crtc_is_removed(struct drm_crtc *crtc)
{
	return READ_ONCE(to_meson_crtc(crtc)->irq_removed);
}

static void meson_crtc_send_pending_event(struct drm_crtc *crtc)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);

	if (!meson_crtc->event)
		return;

	if (meson_crtc->stalled)
		schedule_work(&meson_crtc->release_work);
	drm_crtc_send_vblank_event(crtc, meson_crtc->event);
	drm_crtc_vblank_put(crtc);
	meson_crtc->event = NULL;
}

static void meson_crtc_reset_planes(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct meson_drm *priv = to_meson_crtc(crtc)->priv;
	bool active = crtc->state->active;
	bool osd1, osd2, vd1;

	/*
	 * The HDMI bridge can request a modeset for HDR metadata alone.
	 * Planes outside this commit won't get an atomic_update().
	 */
	osd1 = active && priv->viu.osd[0].enabled &&
		!drm_atomic_get_new_plane_state(state, priv->primary_plane);
	osd2 = active && priv->osd2_plane && priv->viu.osd[1].enabled &&
		!drm_atomic_get_new_plane_state(state, priv->osd2_plane);
	vd1 = active && priv->viu.vd1_enabled &&
	       !drm_atomic_get_new_plane_state(state, priv->overlay_plane);

	drm_atomic_helper_disable_planes_on_crtc(drm_atomic_get_old_crtc_state(state, crtc),
						 false);

	meson_crtc_disable_osd(priv, 0);
	priv->viu.osd[0].enabled = osd1;
	priv->viu.osd[0].commit = false;
	if (priv->osd2_plane) {
		meson_crtc_disable_osd(priv, 1);
		priv->viu.osd[1].enabled = osd2;
		priv->viu.osd[1].commit = false;
	}
	priv->viu.vd1_enabled = vd1;
	priv->viu.vd1_commit = false;
}

static void meson_crtc_stop_vsync(struct drm_crtc *crtc)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;

	drm_crtc_vblank_off(crtc);

	/* AFBC can keep the VENC interrupt running with vblank off. */
	spin_lock_irq(&crtc->dev->event_lock);
	WRITE_ONCE(meson_crtc->vsync_forced, false);
	if (!READ_ONCE(meson_crtc->vsync_disabled)) {
		WRITE_ONCE(meson_crtc->vsync_disabled, true);
		meson_venc_disable_vsync(priv);
	}
	readl(priv->io_base + _REG(VENC_INTFLAG));
	spin_unlock_irq(&crtc->dev->event_lock);

	/* The IRQ may have taken a flip event but not sent it yet. */
	synchronize_irq(priv->vsync_irq);

	/* Reset any replay already triggered before reusing the AFBC table. */
	if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A)) {
		meson_rdma_stop(priv);
		meson_rdma_setup(priv);
	}
}

static void meson_crtc_disable_postblend(struct meson_drm *priv)
{
	if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A))
		return;

	writel_bits_relaxed(VPP_OSD1_POSTBLEND | VPP_VD1_POSTBLEND |
			    VPP_VD1_PREBLEND | VPP_POSTBLEND_ENABLE, 0,
			    priv->io_base + _REG(VPP_MISC));
}

void meson_crtc_free_irq(void *data)
{
	struct meson_drm *priv = data;
	struct meson_crtc *meson_crtc = to_meson_crtc(priv->crtc);
	void __iomem *vd = priv->io_base + meson_crtc->viu_offset;

	mutex_lock(&meson_crtc->hw_lock);
	WRITE_ONCE(meson_crtc->irq_removed, true);
	if (meson_crtc->hw_active)
		meson_crtc_stop_vsync(priv->crtc);
	free_irq(priv->vsync_irq, priv->drm);

	/* Atomic shutdown may have failed before disabling the planes. */
	if (meson_crtc->hw_active) {
		meson_venc_init(priv);
		if (priv->afbcd.ops) {
			priv->afbcd.ops->reset(priv);
			priv->afbcd.ops->disable(priv);
		}
		priv->viu.osd[0].enabled = false;
		meson_crtc_flush_osd(priv, 0);
		if (priv->osd2_plane) {
			priv->viu.osd[1].enabled = false;
			meson_crtc_flush_osd(priv, 1);
		}
		writel_relaxed(0, priv->io_base + _REG(AFBC_ENABLE));
		writel_relaxed(0, vd + _REG(VD1_IF0_GEN_REG));
		writel_relaxed(0, vd + _REG(VD2_IF0_GEN_REG));
		meson_crtc_disable_postblend(priv);
		readl(vd + _REG(VD2_IF0_GEN_REG));
	}

	spin_lock_irq(&priv->drm->event_lock);
	meson_crtc_send_pending_event(priv->crtc);
	spin_unlock_irq(&priv->drm->event_lock);
	mutex_unlock(&meson_crtc->hw_lock);
	flush_work(&meson_crtc->release_work);
}

static void meson_crtc_atomic_disable(struct drm_crtc *crtc,
				      struct drm_atomic_commit *state)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;
	unsigned long flags;

	DRM_DEBUG_DRIVER("\n");

	meson_crtc_stop_vsync(crtc);
	meson_crtc_reset_planes(crtc, state);

	spin_lock_irqsave(&priv->drm->event_lock, flags);

	meson_crtc_disable_postblend(priv);
	meson_crtc_send_pending_event(crtc);
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);

	if (!crtc->state->active)
		meson_crtc_send_state_event(crtc->state);
}

static void meson_crtc_atomic_flush(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	struct meson_drm *priv = meson_crtc->priv;
	struct drm_crtc_state *old = drm_atomic_get_old_crtc_state(state, crtc);
	unsigned long flags;

	if (crtc->state->event)
		WARN_ON(drm_crtc_vblank_get(crtc) != 0);

	spin_lock_irqsave(&priv->drm->event_lock, flags);

	/* A modeset may restore OSD1 without a plane update. */
	if (priv->viu.osd[0].enabled &&
	    (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_GXM) ||
	     meson_vpu_is_compatible(priv, VPU_COMPATIBLE_GXL)) &&
	    (drm_atomic_crtc_needs_modeset(crtc->state) ||
	     !(old->plane_mask & drm_plane_mask(priv->primary_plane))))
		meson_viu_osd1_reset(priv);

	priv->viu.osd[0].commit = priv->viu.osd[0].enabled;
	if (priv->osd2_plane &&
	    (drm_atomic_get_new_plane_state(state, priv->osd2_plane) ||
	     (crtc->state->mode_changed && priv->viu.osd[1].enabled)))
		priv->viu.osd[1].commit = true;
	priv->viu.vd1_commit = priv->viu.vd1_enabled;
	if (crtc->state->event) {
		meson_crtc->event = crtc->state->event;
		crtc->state->event = NULL;
	}
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);
}

static const struct drm_crtc_helper_funcs meson_crtc_helper_funcs = {
	.atomic_flush	= meson_crtc_atomic_flush,
	.atomic_enable	= meson_crtc_atomic_enable,
	.atomic_disable	= meson_crtc_atomic_disable,
};

static const struct drm_crtc_helper_funcs meson_g12a_crtc_helper_funcs = {
	.atomic_flush	= meson_crtc_atomic_flush,
	.atomic_enable	= meson_g12a_crtc_atomic_enable,
	.atomic_disable	= meson_crtc_atomic_disable,
};

static void meson_crtc_enable_osd1(struct meson_drm *priv)
{
	writel_bits_relaxed(VPP_OSD1_POSTBLEND, VPP_OSD1_POSTBLEND,
			    priv->io_base + _REG(VPP_MISC));
}

static void meson_crtc_g12a_enable_osd1_afbc(struct meson_drm *priv)
{
	writel_relaxed(priv->viu.osd1_blk2_cfg4,
		       priv->io_base + _REG(VIU_OSD1_BLK2_CFG_W4));

	writel_bits_relaxed(OSD_MEM_LINEAR_ADDR, OSD_MEM_LINEAR_ADDR,
			    priv->io_base + _REG(VIU_OSD1_CTRL_STAT));

	writel_relaxed(priv->viu.osd1_blk1_cfg4,
		       priv->io_base + _REG(VIU_OSD1_BLK1_CFG_W4));

	meson_viu_g12a_enable_osd1_afbc(priv);

	writel_bits_relaxed(OSD_MEM_LINEAR_ADDR, OSD_MEM_LINEAR_ADDR,
			    priv->io_base + _REG(VIU_OSD1_CTRL_STAT));

	writel_bits_relaxed(OSD_MALI_SRC_EN, OSD_MALI_SRC_EN,
			    priv->io_base + _REG(VIU_OSD1_BLK0_CFG_W0));
}

static void meson_g12a_crtc_enable_osd1(struct meson_drm *priv)
{
	writel_relaxed(priv->viu.osd[0].blk0_cfg[3],
		       priv->io_base +
		       _REG(VIU_OSD_BLEND_DIN0_SCOPE_H));
	writel_relaxed(priv->viu.osd[0].blk0_cfg[4],
		       priv->io_base +
		       _REG(VIU_OSD_BLEND_DIN0_SCOPE_V));
	writel_relaxed(priv->viu.osd[0].blend_size,
		       priv->io_base +
		       _REG(VIU_OSD_BLEND_BLEND0_SIZE));
	writel_relaxed(priv->viu.osd[1].enabled ? priv->viu.osd[1].blend_size :
		       priv->viu.osd[0].blend_size,
		       priv->io_base +
		       _REG(VIU_OSD_BLEND_BLEND1_SIZE));
	writel_bits_relaxed(3 << 8, 3 << 8,
			    priv->io_base + _REG(OSD1_BLEND_SRC_CTRL));
}

static void meson_crtc_enable_vd1(struct meson_drm *priv)
{
	writel_bits_relaxed(VPP_VD1_PREBLEND | VPP_VD1_POSTBLEND |
			    VPP_COLOR_MNG_ENABLE,
			    VPP_VD1_PREBLEND | VPP_VD1_POSTBLEND |
			    VPP_COLOR_MNG_ENABLE,
			    priv->io_base + _REG(VPP_MISC));

	writel_bits_relaxed(VIU_CTRL0_AFBC_TO_VD1,
			    priv->viu.vd1_afbc ? VIU_CTRL0_AFBC_TO_VD1 : 0,
			    priv->io_base + _REG(VIU_MISC_CTRL0));
}

static void meson_g12a_crtc_enable_vd1(struct meson_drm *priv)
{
	writel_relaxed(VD_BLEND_PREBLD_SRC_VD1 |
		       VD_BLEND_PREBLD_PREMULT_EN |
		       VD_BLEND_POSTBLD_SRC_VD1 |
		       VD_BLEND_POSTBLD_PREMULT_EN,
		       priv->io_base + _REG(VD1_BLEND_SRC_CTRL));

	writel_relaxed(priv->viu.vd1_afbc ?
		       (VD1_AXI_SEL_AFBC | AFBC_VD1_SEL) : 0,
		       priv->io_base + _REG(VD1_AFBCD0_MISC_CTRL));
}

void meson_crtc_irq(struct meson_drm *priv)
{
	struct meson_crtc *meson_crtc = to_meson_crtc(priv->crtc);
	struct drm_pending_vblank_event *event;
	unsigned long flags;

	spin_lock_irqsave(&priv->drm->event_lock, flags);
	if (READ_ONCE(meson_crtc->vsync_disabled)) {
		spin_unlock_irqrestore(&priv->drm->event_lock, flags);
		return;
	}

	if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A) &&
	    priv->viu.osd[1].commit) {
		meson_crtc_flush_osd(priv, 1);
		priv->viu.osd[1].commit = false;
	}

	/* Update the OSD registers */
	if (priv->viu.osd[0].enabled && priv->viu.osd[0].commit) {
		meson_crtc_flush_osd(priv, 0);

		if (priv->viu.osd1_afbcd) {
			if (meson_crtc->enable_osd1_afbc)
				meson_crtc->enable_osd1_afbc(priv);
		} else {
			if (meson_crtc->disable_osd1_afbc)
				meson_crtc->disable_osd1_afbc(priv);
			if (priv->afbcd.ops) {
				priv->afbcd.ops->reset(priv);
				priv->afbcd.ops->disable(priv);
			}
			WRITE_ONCE(meson_crtc->vsync_forced, false);
		}

		writel_relaxed(priv->viu.osd_sc_ctrl0,
				priv->io_base + _REG(VPP_OSD_SC_CTRL0));
		writel_relaxed(priv->viu.osd_sc_i_wh_m1,
				priv->io_base + _REG(VPP_OSD_SCI_WH_M1));
		writel_relaxed(priv->viu.osd_sc_o_h_start_end,
				priv->io_base + _REG(VPP_OSD_SCO_H_START_END));
		writel_relaxed(priv->viu.osd_sc_o_v_start_end,
				priv->io_base + _REG(VPP_OSD_SCO_V_START_END));
		writel_relaxed(priv->viu.osd_sc_v_ini_phase,
				priv->io_base + _REG(VPP_OSD_VSC_INI_PHASE));
		writel_relaxed(priv->viu.osd_sc_v_phase_step,
				priv->io_base + _REG(VPP_OSD_VSC_PHASE_STEP));
		writel_relaxed(priv->viu.osd_sc_h_ini_phase,
				priv->io_base + _REG(VPP_OSD_HSC_INI_PHASE));
		writel_relaxed(priv->viu.osd_sc_h_phase_step,
				priv->io_base + _REG(VPP_OSD_HSC_PHASE_STEP));
		writel_relaxed(priv->viu.osd_sc_h_ctrl0,
				priv->io_base + _REG(VPP_OSD_HSC_CTRL0));
		writel_relaxed(priv->viu.osd_sc_v_ctrl0,
				priv->io_base + _REG(VPP_OSD_VSC_CTRL0));

		if (!priv->viu.osd1_afbcd)
			meson_canvas_config(priv->canvas, priv->canvas_id_osd[0],
					    priv->viu.osd[0].addr,
					    priv->viu.osd[0].stride,
					    priv->viu.osd[0].height,
					    MESON_CANVAS_WRAP_NONE,
					    MESON_CANVAS_BLKMODE_LINEAR, 0);

		/* Enable OSD1 */
		if (meson_crtc->enable_osd1)
			meson_crtc->enable_osd1(priv);

		if (priv->viu.osd1_afbcd) {
			priv->afbcd.ops->reset(priv);
			priv->afbcd.ops->setup(priv);
			priv->afbcd.ops->enable(priv);
			WRITE_ONCE(meson_crtc->vsync_forced, true);
		}
	}
	priv->viu.osd[0].commit = false;

	/* Update the VD1 registers */
	if (priv->viu.vd1_enabled && priv->viu.vd1_commit) {

		if (priv->viu.vd1_afbc) {
			writel_relaxed(priv->viu.vd1_afbc_head_addr,
				       priv->io_base +
				       _REG(AFBC_HEAD_BADDR));
			writel_relaxed(priv->viu.vd1_afbc_body_addr,
				       priv->io_base +
				       _REG(AFBC_BODY_BADDR));
			writel_relaxed(priv->viu.vd1_afbc_en,
				       priv->io_base +
				       _REG(AFBC_ENABLE));
			writel_relaxed(priv->viu.vd1_afbc_mode,
				       priv->io_base +
				       _REG(AFBC_MODE));
			writel_relaxed(priv->viu.vd1_afbc_size_in,
				       priv->io_base +
				       _REG(AFBC_SIZE_IN));
			writel_relaxed(priv->viu.vd1_afbc_dec_def_color,
				       priv->io_base +
				       _REG(AFBC_DEC_DEF_COLOR));
			writel_relaxed(priv->viu.vd1_afbc_conv_ctrl,
				       priv->io_base +
				       _REG(AFBC_CONV_CTRL));
			writel_relaxed(priv->viu.vd1_afbc_size_out,
				       priv->io_base +
				       _REG(AFBC_SIZE_OUT));
			writel_relaxed(priv->viu.vd1_afbc_vd_cfmt_ctrl,
				       priv->io_base +
				       _REG(AFBC_VD_CFMT_CTRL));
			writel_relaxed(priv->viu.vd1_afbc_vd_cfmt_w,
				       priv->io_base +
				       _REG(AFBC_VD_CFMT_W));
			writel_relaxed(priv->viu.vd1_afbc_mif_hor_scope,
				       priv->io_base +
				       _REG(AFBC_MIF_HOR_SCOPE));
			writel_relaxed(priv->viu.vd1_afbc_mif_ver_scope,
				       priv->io_base +
				       _REG(AFBC_MIF_VER_SCOPE));
			writel_relaxed(priv->viu.vd1_afbc_pixel_hor_scope,
				       priv->io_base+
				       _REG(AFBC_PIXEL_HOR_SCOPE));
			writel_relaxed(priv->viu.vd1_afbc_pixel_ver_scope,
				       priv->io_base +
				       _REG(AFBC_PIXEL_VER_SCOPE));
			writel_relaxed(priv->viu.vd1_afbc_vd_cfmt_h,
				       priv->io_base +
				       _REG(AFBC_VD_CFMT_H));
		} else {
			switch (priv->viu.vd1_planes) {
			case 3:
				meson_canvas_config(priv->canvas,
						    priv->canvas_id_vd1_2,
						    priv->viu.vd1_addr2,
						    priv->viu.vd1_stride2,
						    priv->viu.vd1_height2,
						    MESON_CANVAS_WRAP_NONE,
						    MESON_CANVAS_BLKMODE_LINEAR,
						    MESON_CANVAS_ENDIAN_SWAP64);
				fallthrough;
			case 2:
				meson_canvas_config(priv->canvas,
						    priv->canvas_id_vd1_1,
						    priv->viu.vd1_addr1,
						    priv->viu.vd1_stride1,
						    priv->viu.vd1_height1,
						    MESON_CANVAS_WRAP_NONE,
						    MESON_CANVAS_BLKMODE_LINEAR,
						    MESON_CANVAS_ENDIAN_SWAP64);
				fallthrough;
			case 1:
				meson_canvas_config(priv->canvas,
						    priv->canvas_id_vd1_0,
						    priv->viu.vd1_addr0,
						    priv->viu.vd1_stride0,
						    priv->viu.vd1_height0,
						    MESON_CANVAS_WRAP_NONE,
						    MESON_CANVAS_BLKMODE_LINEAR,
						    MESON_CANVAS_ENDIAN_SWAP64);
			}

			writel_relaxed(0, priv->io_base + _REG(AFBC_ENABLE));
		}

		writel_relaxed(priv->viu.vd1_if0_gen_reg,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_GEN_REG));
		writel_relaxed(priv->viu.vd1_if0_gen_reg,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_GEN_REG));
		writel_relaxed(priv->viu.vd1_if0_gen_reg2,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_GEN_REG2));
		writel_relaxed(priv->viu.viu_vd1_fmt_ctrl,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VIU_VD1_FMT_CTRL));
		writel_relaxed(priv->viu.viu_vd1_fmt_ctrl,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VIU_VD2_FMT_CTRL));
		writel_relaxed(priv->viu.viu_vd1_fmt_w,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VIU_VD1_FMT_W));
		writel_relaxed(priv->viu.viu_vd1_fmt_w,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VIU_VD2_FMT_W));
		writel_relaxed(priv->viu.vd1_if0_canvas0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CANVAS0));
		writel_relaxed(priv->viu.vd1_if0_canvas0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CANVAS1));
		writel_relaxed(priv->viu.vd1_if0_canvas0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CANVAS0));
		writel_relaxed(priv->viu.vd1_if0_canvas0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CANVAS1));
		writel_relaxed(priv->viu.vd1_if0_luma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA_X0));
		writel_relaxed(priv->viu.vd1_if0_luma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA_X1));
		writel_relaxed(priv->viu.vd1_if0_luma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA_X0));
		writel_relaxed(priv->viu.vd1_if0_luma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA_X1));
		writel_relaxed(priv->viu.vd1_if0_luma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA_Y0));
		writel_relaxed(priv->viu.vd1_if0_luma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA_Y1));
		writel_relaxed(priv->viu.vd1_if0_luma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA_Y0));
		writel_relaxed(priv->viu.vd1_if0_luma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA_Y1));
		writel_relaxed(priv->viu.vd1_if0_chroma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA_X0));
		writel_relaxed(priv->viu.vd1_if0_chroma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA_X1));
		writel_relaxed(priv->viu.vd1_if0_chroma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA_X0));
		writel_relaxed(priv->viu.vd1_if0_chroma_x0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA_X1));
		writel_relaxed(priv->viu.vd1_if0_chroma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA_Y0));
		writel_relaxed(priv->viu.vd1_if0_chroma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA_Y1));
		writel_relaxed(priv->viu.vd1_if0_chroma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA_Y0));
		writel_relaxed(priv->viu.vd1_if0_chroma_y0,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA_Y1));
		writel_relaxed(priv->viu.vd1_if0_repeat_loop,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_RPT_LOOP));
		writel_relaxed(priv->viu.vd1_if0_repeat_loop,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_RPT_LOOP));
		writel_relaxed(priv->viu.vd1_if0_luma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA0_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_luma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA0_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_luma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA1_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_luma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA1_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_chroma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA0_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_chroma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA0_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_chroma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA1_RPT_PAT));
		writel_relaxed(priv->viu.vd1_if0_chroma0_rpt_pat,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA1_RPT_PAT));
		writel_relaxed(0, priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_LUMA_PSEL));
		writel_relaxed(0, priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_CHROMA_PSEL));
		writel_relaxed(0, priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_LUMA_PSEL));
		writel_relaxed(0, priv->io_base + meson_crtc->viu_offset +
				_REG(VD2_IF0_CHROMA_PSEL));
		writel_relaxed(priv->viu.vd1_range_map_y,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_RANGE_MAP_Y));
		writel_relaxed(priv->viu.vd1_range_map_cb,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_RANGE_MAP_CB));
		writel_relaxed(priv->viu.vd1_range_map_cr,
				priv->io_base + meson_crtc->viu_offset +
				_REG(VD1_IF0_RANGE_MAP_CR));
		writel_relaxed(VPP_VSC_BANK_LENGTH(4) |
			       VPP_HSC_BANK_LENGTH(4) |
			       VPP_SC_VD_EN_ENABLE |
			       VPP_SC_TOP_EN_ENABLE |
			       VPP_SC_HSC_EN_ENABLE |
			       VPP_SC_VSC_EN_ENABLE,
				priv->io_base + _REG(VPP_SC_MISC));
		writel_relaxed(priv->viu.vpp_pic_in_height,
				priv->io_base + _REG(VPP_PIC_IN_HEIGHT));
		writel_relaxed(priv->viu.vpp_postblend_vd1_h_start_end,
			priv->io_base + _REG(VPP_POSTBLEND_VD1_H_START_END));
		writel_relaxed(priv->viu.vpp_blend_vd2_h_start_end,
			priv->io_base + _REG(VPP_BLEND_VD2_H_START_END));
		writel_relaxed(priv->viu.vpp_postblend_vd1_v_start_end,
			priv->io_base + _REG(VPP_POSTBLEND_VD1_V_START_END));
		writel_relaxed(priv->viu.vpp_blend_vd2_v_start_end,
			priv->io_base + _REG(VPP_BLEND_VD2_V_START_END));
		writel_relaxed(priv->viu.vpp_hsc_region12_startp,
				priv->io_base + _REG(VPP_HSC_REGION12_STARTP));
		writel_relaxed(priv->viu.vpp_hsc_region34_startp,
				priv->io_base + _REG(VPP_HSC_REGION34_STARTP));
		writel_relaxed(priv->viu.vpp_hsc_region4_endp,
				priv->io_base + _REG(VPP_HSC_REGION4_ENDP));
		writel_relaxed(priv->viu.vpp_hsc_start_phase_step,
				priv->io_base + _REG(VPP_HSC_START_PHASE_STEP));
		writel_relaxed(priv->viu.vpp_hsc_region1_phase_slope,
			priv->io_base + _REG(VPP_HSC_REGION1_PHASE_SLOPE));
		writel_relaxed(priv->viu.vpp_hsc_region3_phase_slope,
			priv->io_base + _REG(VPP_HSC_REGION3_PHASE_SLOPE));
		writel_relaxed(priv->viu.vpp_line_in_length,
				priv->io_base + _REG(VPP_LINE_IN_LENGTH));
		writel_relaxed(priv->viu.vpp_preblend_h_size,
				priv->io_base + _REG(VPP_PREBLEND_H_SIZE));
		writel_relaxed(priv->viu.vpp_vsc_region12_startp,
				priv->io_base + _REG(VPP_VSC_REGION12_STARTP));
		writel_relaxed(priv->viu.vpp_vsc_region34_startp,
				priv->io_base + _REG(VPP_VSC_REGION34_STARTP));
		writel_relaxed(priv->viu.vpp_vsc_region4_endp,
				priv->io_base + _REG(VPP_VSC_REGION4_ENDP));
		writel_relaxed(priv->viu.vpp_vsc_start_phase_step,
				priv->io_base + _REG(VPP_VSC_START_PHASE_STEP));
		writel_relaxed(priv->viu.vpp_vsc_ini_phase,
				priv->io_base + _REG(VPP_VSC_INI_PHASE));
		writel_relaxed(priv->viu.vpp_vsc_phase_ctrl,
				priv->io_base + _REG(VPP_VSC_PHASE_CTRL));
		writel_relaxed(priv->viu.vpp_hsc_phase_ctrl,
				priv->io_base + _REG(VPP_HSC_PHASE_CTRL));
		writel_relaxed(0x42, priv->io_base + _REG(VPP_SCALE_COEF_IDX));

		/* Enable VD1 */
		if (meson_crtc->enable_vd1)
			meson_crtc->enable_vd1(priv);

	}
	priv->viu.vd1_commit = false;

	/* Complete only the event associated with the updates just applied. */
	event = meson_crtc->event;
	meson_crtc->event = NULL;
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);

	drm_crtc_handle_vblank(priv->crtc);

	spin_lock_irqsave(&priv->drm->event_lock, flags);
	if (event) {
		if (meson_crtc->stalled)
			schedule_work(&meson_crtc->release_work);
		drm_crtc_send_vblank_event(priv->crtc, event);
		drm_crtc_vblank_put(priv->crtc);
	}
	spin_unlock_irqrestore(&priv->drm->event_lock, flags);
}

int meson_crtc_alloc(struct meson_drm *priv)
{
	struct meson_crtc *meson_crtc;

	meson_crtc = drmm_kzalloc(priv->drm, sizeof(*meson_crtc), GFP_KERNEL);
	if (!meson_crtc)
		return -ENOMEM;

	INIT_WORK(&meson_crtc->release_work, meson_crtc_release_work);
	meson_crtc->priv = priv;
	priv->crtc = &meson_crtc->base;

	return drmm_mutex_init(priv->drm, &meson_crtc->hw_lock);
}

int meson_crtc_create(struct meson_drm *priv)
{
	struct drm_crtc *crtc = priv->crtc;
	struct meson_crtc *meson_crtc = to_meson_crtc(crtc);
	int ret;

	ret = drm_crtc_init_with_planes(priv->drm, crtc,
					priv->primary_plane, NULL,
					&meson_crtc_funcs, "meson_crtc");
	if (ret) {
		dev_err(priv->drm->dev, "Failed to init CRTC\n");
		return ret;
	}

	if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A)) {
		meson_crtc->enable_osd1 = meson_g12a_crtc_enable_osd1;
		meson_crtc->enable_vd1 = meson_g12a_crtc_enable_vd1;
		meson_crtc->viu_offset = MESON_G12A_VIU_OFFSET;
		meson_crtc->enable_osd1_afbc =
					meson_crtc_g12a_enable_osd1_afbc;
		meson_crtc->disable_osd1_afbc =
					meson_viu_g12a_disable_osd1_afbc;
		drm_crtc_helper_add(crtc, &meson_g12a_crtc_helper_funcs);
	} else {
		meson_crtc->enable_osd1 = meson_crtc_enable_osd1;
		meson_crtc->enable_vd1 = meson_crtc_enable_vd1;
		if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_GXM)) {
			meson_crtc->enable_osd1_afbc =
					meson_viu_gxm_enable_osd1_afbc;
			meson_crtc->disable_osd1_afbc =
					meson_viu_gxm_disable_osd1_afbc;
		}
		drm_crtc_helper_add(crtc, &meson_crtc_helper_funcs);
	}

	return 0;
}
