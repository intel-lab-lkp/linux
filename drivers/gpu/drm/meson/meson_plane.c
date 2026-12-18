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
#include <linux/sizes.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_device.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_print.h>

#include "meson_plane.h"
#include "meson_crtc.h"
#include "meson_registers.h"
#include "meson_viu.h"
#include "meson_pipeline.h"

struct meson_plane {
	struct drm_plane base;
	struct meson_drm *priv;
	unsigned int index;
	bool enabled;
};
#define to_meson_plane(x) container_of(x, struct meson_plane, base)

#define FRAC_16_16(mult, div)    (((mult) << 16) / (div))

#define MESON_MOD_AFBC_VALID_BITS (AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 |   \
				   AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 |    \
				   AFBC_FORMAT_MOD_YTR |                \
				   AFBC_FORMAT_MOD_SPARSE |             \
				   AFBC_FORMAT_MOD_SPLIT)

static int meson_plane_atomic_check(struct drm_plane *plane,
				    struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_plane_state = drm_atomic_get_new_plane_state(state,
										 plane);
	struct meson_plane *meson_plane = to_meson_plane(plane);
	struct drm_framebuffer *fb = new_plane_state->fb;
	struct drm_crtc_state *crtc_state;
	struct meson_crtc_state *meson_crtc_state;
	struct meson_vpu_pipeline_state *pipe_st;
	struct meson_vpu_plane_info *info;
	struct drm_gem_dma_object *gem;
	u32 alignment = 8;
	int ret;

	if (!new_plane_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_crtc_state(state,
					       new_plane_state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);

	meson_crtc_state = to_meson_crtc_state(crtc_state);
	pipe_st = &meson_crtc_state->pipe_st;
	info = &pipe_st->plane_info[drm_plane_index(plane)];
	info->fb = new_plane_state->fb;
	info->enable = !!new_plane_state->fb;
	if (new_plane_state->fb) {
		info->fb_w = new_plane_state->fb->width;
		info->fb_h = new_plane_state->fb->height;
	}
	info->dst_x = new_plane_state->crtc_x;
	info->dst_y = new_plane_state->crtc_y;
	info->dst_w = new_plane_state->crtc_w;
	info->dst_h = new_plane_state->crtc_h;
	info->src_x = new_plane_state->src_x >> 16;
	info->src_y = new_plane_state->src_y >> 16;
	info->src_w = new_plane_state->src_w >> 16;
	info->src_h = new_plane_state->src_h >> 16;
	info->mode_width = crtc_state->mode.hdisplay;
	info->mode_height = crtc_state->mode.vdisplay;
	info->global_alpha = new_plane_state->alpha >> 8;
	info->pixel_blend = new_plane_state->pixel_blend_mode;
	info->zorder = new_plane_state->zpos;

	if (new_plane_state->fb) {
		gem = drm_fb_dma_get_gem_obj(new_plane_state->fb, 0);
		if (!gem)
			return -EINVAL;
		info->phy_addr = gem->dma_addr;
		info->enable = true;
		pipe_st->plane_mask |= BIT(drm_plane_index(plane));
	}

	if (meson_plane->index &&
	    crtc_state->adjusted_mode.flags & DRM_MODE_FLAG_INTERLACE)
		return -EINVAL;

	/* OSD1 can upscale up to 5x; OSD2 is positioned without scaling. */
	ret = drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
						  meson_plane->index ?
						  DRM_PLANE_NO_SCALING : FRAC_16_16(1, 5),
						  DRM_PLANE_NO_SCALING,
						  meson_plane->index != 0, true);
	if (ret)
		return ret;

	if (fb->modifier != DRM_FORMAT_MOD_LINEAR)
		alignment = meson_vpu_is_compatible(meson_plane->priv,
						    VPU_COMPATIBLE_G12A) ? 64 : 16;

	gem = drm_fb_dma_get_gem_obj(fb, 0);
	if (!IS_ALIGNED(gem->dma_addr + fb->offsets[0], alignment))
		return -EINVAL;

	if (!meson_plane->index || !new_plane_state->visible)
		return 0;

	if ((new_plane_state->src.x1 | new_plane_state->src.y1 |
	     new_plane_state->src.x2 | new_plane_state->src.y2) & 0xffff)
		return -EINVAL;

	/* The canvas stride is a 12-bit field in units of eight bytes. */
	if (fb->pitches[0] >= SZ_32K)
		return -EINVAL;

	if (!IS_ALIGNED(fb->pitches[0], 8))
		return -EINVAL;

	return 0;
}

static void meson_plane_atomic_update(struct drm_plane *plane,
				      struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state;
	struct drm_crtc_state *crtc_state;
	struct meson_crtc_state *meson_crtc_state;

	new_state = drm_atomic_get_new_plane_state(state, plane);
	if (!new_state || !new_state->crtc)
		return;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	if (!crtc_state)
		return;

	meson_crtc_state = to_meson_crtc_state(crtc_state);
	meson_vpu_pipeline_plane_update(&meson_crtc_state->pipe_st,
					drm_plane_index(plane));
}

static void meson_plane_atomic_disable(struct drm_plane *plane,
				       struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_state;
	struct drm_crtc_state *crtc_state;
	struct meson_crtc_state *meson_crtc_state;

	old_state = drm_atomic_get_old_plane_state(state, plane);
	if (!old_state || !old_state->crtc)
		return;

	crtc_state = drm_atomic_get_new_crtc_state(state, old_state->crtc);
	if (!crtc_state)
		return;

	meson_crtc_state = to_meson_crtc_state(crtc_state);
	meson_vpu_pipeline_plane_disable(&meson_crtc_state->pipe_st,
					 drm_plane_index(plane));
}

static const struct drm_plane_helper_funcs meson_plane_helper_funcs = {
	.atomic_check	= meson_plane_atomic_check,
	.atomic_disable	= meson_plane_atomic_disable,
	.atomic_update	= meson_plane_atomic_update,
};

static bool meson_plane_format_mod_supported(struct drm_plane *plane,
					     u32 format, u64 modifier)
{
	struct meson_plane *meson_plane = to_meson_plane(plane);
	struct meson_drm *priv = meson_plane->priv;
	struct meson_vpu_pipeline *pipe;
	int i;

	if (modifier == DRM_FORMAT_MOD_INVALID)
		return false;

	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return true;

	if (meson_plane->index)
		return false;

	if (!meson_vpu_is_compatible(priv, VPU_COMPATIBLE_GXM) &&
	    !meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A))
		return false;

	if (modifier & ~DRM_FORMAT_MOD_ARM_AFBC(MESON_MOD_AFBC_VALID_BITS))
		return false;

	for (i = 0 ; i < plane->modifier_count ; ++i)
		if (plane->modifiers[i] == modifier)
			break;

	if (i == plane->modifier_count) {
		DRM_DEBUG_KMS("Unsupported modifier\n");
		return false;
	}

	if (!priv->num_pipelines)
		return false;

	for (i = 0; i < priv->num_pipelines; i++) {
		if (!(plane->possible_crtcs & BIT(i)))
			continue;

		pipe = &priv->pipelines[i];

		if (meson_vpu_pipeline_format_mod_supported(pipe,
							    format, modifier))
			return true;
	}

	return false;
}

static const struct drm_plane_funcs meson_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.destroy		= drm_plane_cleanup,
	.atomic_create_state = drm_atomic_helper_plane_create_state,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_plane_destroy_state,
	.format_mod_supported   = meson_plane_format_mod_supported,
};

static const uint32_t supported_drm_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_RGB888,
	DRM_FORMAT_RGB565,
};

static const u32 supported_drm_formats_osd2[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
};

static const uint64_t format_modifiers_afbc_gxm[] = {
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 |
				AFBC_FORMAT_MOD_SPARSE |
				AFBC_FORMAT_MOD_YTR),
	/* SPLIT mandates SPARSE, RGB modes mandates YTR */
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 |
				AFBC_FORMAT_MOD_YTR |
				AFBC_FORMAT_MOD_SPARSE |
				AFBC_FORMAT_MOD_SPLIT),
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

static const uint64_t format_modifiers_afbc_g12a[] = {
	/*
	 * - TOFIX Support AFBC modifiers for YUV formats (16x16 + TILED)
	 * - SPLIT is mandatory for performances reasons when in 16x16
	 *   block size
	 * - 32x8 block size + SPLIT is mandatory with 4K frame size
	 *   for performances reasons
	 */
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 |
				AFBC_FORMAT_MOD_SPARSE |
				AFBC_FORMAT_MOD_SPLIT),
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 |
				AFBC_FORMAT_MOD_YTR |
				AFBC_FORMAT_MOD_SPARSE |
				AFBC_FORMAT_MOD_SPLIT),
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 |
				AFBC_FORMAT_MOD_SPARSE),
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 |
				AFBC_FORMAT_MOD_YTR |
				AFBC_FORMAT_MOD_SPARSE),
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 |
				AFBC_FORMAT_MOD_SPARSE |
				AFBC_FORMAT_MOD_SPLIT),
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 |
				AFBC_FORMAT_MOD_YTR |
				AFBC_FORMAT_MOD_SPARSE |
				AFBC_FORMAT_MOD_SPLIT),
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

static const uint64_t format_modifiers_default[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

/**
 * meson_plane_create - Register an RGB plane
 * @priv: Meson DRM device
 * @index: OSD index, 0 for the primary plane or 1 for the G12A overlay
 *
 * Return: 0 on success or a negative error code.
 */
int meson_plane_create(struct meson_drm *priv, unsigned int index)
{
	struct meson_plane *meson_plane;
	struct drm_plane *plane;
	const uint64_t *format_modifiers = format_modifiers_default;
	unsigned int blend_modes = BIT(DRM_MODE_BLEND_PIXEL_NONE) |
				   BIT(DRM_MODE_BLEND_COVERAGE);
	int ret;

	meson_plane = devm_kzalloc_obj(priv->drm->dev, *meson_plane);
	if (!meson_plane)
		return -ENOMEM;

	meson_plane->priv = priv;
	meson_plane->index = index;
	plane = &meson_plane->base;

	if (!index) {
		if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_GXM))
			format_modifiers = format_modifiers_afbc_gxm;
		else if (meson_vpu_is_compatible(priv, VPU_COMPATIBLE_G12A))
			format_modifiers = format_modifiers_afbc_g12a;
	}

	ret = drm_universal_plane_init(priv->drm, plane, BIT(0),
				       &meson_plane_funcs,
				       index ? supported_drm_formats_osd2 : supported_drm_formats,
				       index ? ARRAY_SIZE(supported_drm_formats_osd2) :
					       ARRAY_SIZE(supported_drm_formats),
				       format_modifiers,
				       index ? DRM_PLANE_TYPE_OVERLAY : DRM_PLANE_TYPE_PRIMARY,
				       index ? "meson_osd2_plane" : "meson_primary_plane");
	if (ret) {
		devm_kfree(priv->drm->dev, meson_plane);
		return ret;
	}

	drm_plane_helper_add(plane, &meson_plane_helper_funcs);

	ret = drm_plane_create_zpos_immutable_property(plane, index + 1);
	if (ret)
		goto cleanup;

	if (index) {
		ret = drm_plane_create_alpha_property(plane);
		if (ret)
			goto cleanup;

		blend_modes |= BIT(DRM_MODE_BLEND_PREMULTI);
	}

	ret = drm_plane_create_blend_mode_property(plane, blend_modes);
	if (ret)
		goto cleanup;

	if (index)
		priv->osd2_plane = plane;
	else
		priv->primary_plane = plane;

	return 0;

cleanup:
	drm_plane_cleanup(plane);
	return ret;
}
