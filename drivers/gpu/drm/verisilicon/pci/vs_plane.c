// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_vram_helper.h>
#include <drm/drm_modeset_helper_vtables.h>

#include "vs_crtc.h"
#include "vs_dc.h"
#include "vs_drv.h"
#include "vs_plane.h"
#include "vs_type.h"

void vs_plane_destroy(struct drm_plane *plane)
{
	struct vs_plane *vs_plane = to_vs_plane(plane);

	drm_plane_cleanup(plane);
	kfree(vs_plane);
}

/* Called during init and reset to allocate the plane's atomic state. */
static struct drm_plane_state *vs_plane_create_state(struct drm_plane *plane)
{
	struct vs_plane_state *state;

	state = kzalloc_obj(*state);
	if (!state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_plane_state_init(&state->base, plane);

	state->degamma = VS_DEGAMMA_DISABLE;
	state->degamma_changed = false;

	return &state->base;
}

static struct drm_plane_state *
vs_plane_atomic_duplicate_state(struct drm_plane *plane)
{
	struct vs_plane_state *ori_state;
	struct vs_plane_state *state;

	if (WARN_ON(!plane->state))
		return NULL;

	ori_state = to_vs_plane_state(plane->state);
	state = kzalloc_obj(*state);
	if (!state)
		return NULL;

	__drm_atomic_helper_plane_duplicate_state(plane, &state->base);

	state->degamma = ori_state->degamma;
	state->degamma_changed = ori_state->degamma_changed;

	return &state->base;
}

static void vs_plane_atomic_destroy_state(struct drm_plane *plane,
					  struct drm_plane_state *state)
{
	struct vs_plane_state *vs_plane_state = to_vs_plane_state(state);

	__drm_atomic_helper_plane_destroy_state(state);
	kfree(vs_plane_state);
}

static int vs_plane_atomic_set_property(struct drm_plane *plane,
					struct drm_plane_state *state,
					struct drm_property *property,
					uint64_t val)
{
	struct vs_plane *vs_plane = to_vs_plane(plane);
	struct vs_plane_state *vs_plane_state = to_vs_plane_state(state);

	if (property == vs_plane->degamma_mode) {
		if (vs_plane_state->degamma != val) {
			vs_plane_state->degamma = val;
			vs_plane_state->degamma_changed = true;
		} else {
			vs_plane_state->degamma_changed = false;
		}
	} else {
		return -EINVAL;
	}

	return 0;
}

static int vs_plane_atomic_get_property(struct drm_plane *plane,
					const struct drm_plane_state *state,
					struct drm_property *property,
					uint64_t *val)
{
	struct vs_plane *vs_plane = to_vs_plane(plane);
	const struct vs_plane_state *vs_plane_state =
		container_of(state, const struct vs_plane_state, base);

	if (property == vs_plane->degamma_mode)
		*val = vs_plane_state->degamma;
	else
		return -EINVAL;

	return 0;
}

static bool vs_format_mod_supported(struct drm_plane *plane,
				    u32 format, u64 modifier)
{
	int i;

	/*
	 * We always have to allow these modifiers:
	 * 1. Core DRM checks for LINEAR support if userspace does not provide modifiers.
	 * 2. Not passing any modifiers is the same as explicitly passing INVALID.
	 */
	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return true;

	/* Check that the modifier is on the list of the plane's supported modifiers. */
	for (i = 0; i < plane->modifier_count; i++) {
		if (modifier == plane->modifiers[i])
			break;
	}
	if (i == plane->modifier_count)
		return false;

	return true;
}

static const struct drm_plane_funcs vs_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.destroy		= vs_plane_destroy,
	.atomic_create_state	= vs_plane_create_state,
	.atomic_duplicate_state = vs_plane_atomic_duplicate_state,
	.atomic_destroy_state	= vs_plane_atomic_destroy_state,
	.atomic_set_property	= vs_plane_atomic_set_property,
	.atomic_get_property	= vs_plane_atomic_get_property,
	.format_mod_supported	= vs_format_mod_supported,
};

static unsigned char vs_get_plane_number(struct drm_framebuffer *fb)
{
	const struct drm_format_info *info;

	if (!fb)
		return 0;

	info = drm_format_info(fb->format->format);
	if (!info || info->num_planes > MAX_NUM_PLANES)
		return 0;

	return info->num_planes;
}

static int vs_plane_atomic_check(struct drm_plane *plane,
				 struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_plane_state =
			drm_atomic_get_new_plane_state(state, plane);

	struct drm_framebuffer *fb = new_plane_state->fb;
	struct drm_crtc *crtc = new_plane_state->crtc;
	struct vs_plane *vs_plane = to_vs_plane(plane);
	struct vs_crtc *vs_crtc;

	if (!crtc || !fb)
		return 0;

	vs_crtc = to_vs_crtc(crtc);

	return vs_plane->funcs->check(vs_crtc->dev, vs_plane, state);
}

#ifdef CONFIG_DRM_VERISILICON_DC8000_VCE
static int vs_get_vce_format_type(struct drm_framebuffer *fb)
{
	int fmt;

	switch (fb->format->format) {
	case DRM_FORMAT_YUV444:
		fmt = VIDEO_FMT_YUV444;
		break;
	case DRM_FORMAT_NV16:
		fmt  = VIDEO_FMT_NV16;
		break;
	case DRM_FORMAT_NV12:
		fmt = VIDEO_FMT_NV12;
		break;
	case DRM_FORMAT_XRGB8888:
		fmt = VIDEO_FMT_XRGB8888;
		break;
	default:
		fmt = -VIDEO_FMT_BUF_MAX;
		break;
	}

	return fmt;
}

static void vs_send_vce_fb_info(struct drm_framebuffer *fb, u32 offset)
{
	struct vs_drm_private *priv = to_vs_priv(fb->dev);
	unsigned long flags;
	int ret;

	ret = vs_get_vce_format_type(fb);

	if (ret < 0) {
		vs_dc_write_reg(priv->comm_h2b, 0, H2B_VCE_MODE);
		spin_lock_irqsave(&priv->irq_lock, flags);
		priv->vce_fb.width = 0;
		spin_unlock_irqrestore(&priv->irq_lock, flags);
		return;
	}

	vs_dc_write_reg(priv->comm_h2b, 1, H2B_VCE_MODE);
	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->vce_fb.format = ret;
	priv->vce_fb.height = fb->height;
	priv->vce_fb.width = fb->width;
	priv->vce_fb.offset = offset;
	priv->vce_fb.stride = fb->pitches[0];
	spin_unlock_irqrestore(&priv->irq_lock, flags);
}
#else
static inline void vs_send_vce_fb_info(struct drm_framebuffer *fb, u32 offset)
{
}
#endif

static void vs_plane_atomic_update(struct drm_plane *plane,
				   struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state =
			drm_atomic_get_new_plane_state(state, plane);

	unsigned char i, num_planes;
	struct drm_framebuffer *fb;
	struct vs_plane *vs_plane = to_vs_plane(plane);
	struct vs_crtc *vs_crtc;
	struct vs_drm_private *priv;

	if (!new_state->fb || !new_state->crtc)
		return;

	fb = new_state->fb;
	vs_crtc = to_vs_crtc(new_state->crtc);
	priv = to_vs_priv(fb->dev);
	num_planes = vs_get_plane_number(fb);

	for (i = 0; i < num_planes; i++) {
		struct drm_gem_vram_object *gbo = drm_gem_vram_of_gem(fb->obj[i]);
		u32 offset = drm_gem_vram_offset(gbo);

		offset += fb->offsets[i];
		/* The DC sees the memory BAR under a different address */
		vs_plane->dma_addr[i] = priv->scr_addr + offset;

		if (plane->type != DRM_PLANE_TYPE_CURSOR && i == 0)
			vs_send_vce_fb_info(fb, offset);
	}

	vs_plane->funcs->update(vs_crtc->dev, vs_plane, plane, state);
}

static void vs_plane_atomic_disable(struct drm_plane *plane,
				    struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_state =
			drm_atomic_get_old_plane_state(state, plane);
	struct vs_plane *vs_plane = to_vs_plane(plane);
	struct vs_crtc *vs_crtc = to_vs_crtc(old_state->crtc);

	vs_plane->funcs->disable(vs_crtc->dev, vs_plane);
}

static const struct drm_plane_helper_funcs vs_plane_helper_funcs = {
	DRM_GEM_VRAM_PLANE_HELPER_FUNCS,
	.atomic_check	= vs_plane_atomic_check,
	.atomic_update	= vs_plane_atomic_update,
	.atomic_disable = vs_plane_atomic_disable,
};

static const struct drm_prop_enum_list vs_degamma_mode_enum_list[] = {
	{ VS_DEGAMMA_DISABLE,	"disabled" },
	{ VS_DEGAMMA_BT709, "preset degamma for BT709" },
	{ VS_DEGAMMA_BT2020,	"preset degamma for BT2020" },
};

struct vs_plane *vs_plane_create(struct drm_device *drm_dev,
				 const struct vs_plane_info *info,
				 unsigned int possible_crtcs)
{
	struct vs_plane *plane;
	int ret;

	if (!info)
		return NULL;

	plane = kzalloc_obj(*plane);
	if (!plane)
		return NULL;

	plane->id = info->id;
	ret = drm_universal_plane_init(drm_dev, &plane->base, possible_crtcs,
				       &vs_plane_funcs, info->formats,
				       info->num_formats, info->modifiers,
				       info->type,
				       info->name ? info->name : NULL);
	if (ret)
		goto err_free_plane;

	drm_plane_helper_add(&plane->base, &vs_plane_helper_funcs);

	/* Set up the plane properties */
	if (info->degamma_size) {
		plane->degamma_mode =
			drm_property_create_enum(drm_dev, 0, "DEGAMMA_MODE",
						 vs_degamma_mode_enum_list,
						 ARRAY_SIZE(vs_degamma_mode_enum_list));

		if (!plane->degamma_mode)
			goto error_cleanup_plane;

		drm_object_attach_property(&plane->base.base,
					   plane->degamma_mode,
					   VS_DEGAMMA_DISABLE);
	}

	if (info->rotation) {
		ret = drm_plane_create_rotation_property(&plane->base,
							 DRM_MODE_ROTATE_0,
							 info->rotation);
		if (ret)
			goto error_cleanup_plane;
	}

	if (info->blend_mode) {
		ret = drm_plane_create_blend_mode_property(&plane->base,
							   info->blend_mode);
		if (ret)
			goto error_cleanup_plane;
	}

	if (info->constant_alpha) {
		ret = drm_plane_create_alpha_property(&plane->base);
		if (ret)
			goto error_cleanup_plane;
	}

	if (info->color_encoding) {
		ret = drm_plane_create_color_properties(&plane->base,
							info->color_encoding,
							BIT(DRM_COLOR_YCBCR_LIMITED_RANGE),
							DRM_COLOR_YCBCR_BT709,
							DRM_COLOR_YCBCR_LIMITED_RANGE);
		if (ret)
			goto error_cleanup_plane;
	}

	return plane;

error_cleanup_plane:
	drm_plane_cleanup(&plane->base);
err_free_plane:
	kfree(plane);
	return NULL;
}
