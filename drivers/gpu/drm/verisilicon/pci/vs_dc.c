// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/pci.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

#include "vs_crtc.h"
#include "vs_dc_hw.h"
#include "vs_dc.h"
#include "vs_drv.h"
#include "vs_type.h"

static bool vs_h2b_wait_ack(struct vs_drm_private *priv, u32 event_type)
{
	int retry = 0;
	u32 val;

	do {
		mdelay(10);
		val = vs_dc_read_reg(priv->comm_h2b, H2B_DONE);
	} while ((val) && (retry++ < COMM_TRY_CONT));

	dev_info(priv->base.dev, "event type:0x%x set retry:%d\n",
		 event_type, retry);
	if (retry < COMM_TRY_CONT)
		return true;

	return false;
}

static inline void update_format(u32 format, struct dc_hw_fb *fb)
{
	u8 f;

	switch (format) {
	case DRM_FORMAT_XRGB4444:
		f = FORMAT_X4R4G4B4;
		break;
	case DRM_FORMAT_ARGB4444:
	case DRM_FORMAT_RGBA4444:
	case DRM_FORMAT_ABGR4444:
	case DRM_FORMAT_BGRA4444:
		f = FORMAT_A4R4G4B4;
		break;
	case DRM_FORMAT_XRGB1555:
		f = FORMAT_X1R5G5B5;
		break;
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_RGBA5551:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_BGRA5551:
		f = FORMAT_A1R5G5B5;
		break;
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_RGB565:
		f = FORMAT_R5G6B5;
		break;
	case DRM_FORMAT_XRGB8888:
		f = FORMAT_X8R8G8B8;
		break;
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_RGBA8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_BGRA8888:
		f = FORMAT_A8R8G8B8;
		break;
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_YVYU:
		f = FORMAT_YUY2;
		break;
	case DRM_FORMAT_UYVY:
	case DRM_FORMAT_VYUY:
		f = FORMAT_UYVY;
		break;
	case DRM_FORMAT_YVU420:
	case DRM_FORMAT_YUV420:
		f = FORMAT_YV12;
		break;
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		f = FORMAT_NV12;
		break;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
		f = FORMAT_NV16;
		break;
	case DRM_FORMAT_P010:
		f = FORMAT_P010;
		break;
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_RGBA1010102:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_BGRA1010102:
		f = FORMAT_A2R10G10B10;
		break;
	default:
		f = FORMAT_A8R8G8B8;
		break;
	}

	fb->format = f;
}

static inline void update_swizzle(u32 format, struct dc_hw_fb *fb)
{
	fb->swizzle = SWIZZLE_ARGB;
	fb->uv_swizzle = 0;

	switch (format) {
	case DRM_FORMAT_RGBA4444:
	case DRM_FORMAT_RGBA5551:
	case DRM_FORMAT_RGBA8888:
	case DRM_FORMAT_RGBA1010102:
		fb->swizzle = SWIZZLE_RGBA;
		break;
	case DRM_FORMAT_ABGR4444:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_ABGR2101010:
		fb->swizzle = SWIZZLE_ABGR;
		break;
	case DRM_FORMAT_BGRA4444:
	case DRM_FORMAT_BGRA5551:
	case DRM_FORMAT_BGRA8888:
	case DRM_FORMAT_BGRA1010102:
		fb->swizzle = SWIZZLE_BGRA;
		break;
	case DRM_FORMAT_YVYU:
	case DRM_FORMAT_VYUY:
	case DRM_FORMAT_NV21:
	case DRM_FORMAT_NV61:
		fb->uv_swizzle = 1;
		break;
	default:
		break;
	}
}

static inline u8 to_vs_rotation(unsigned int rotation)
{
	u8 rot;

	switch (rotation & DRM_MODE_REFLECT_MASK) {
	case DRM_MODE_REFLECT_X:
		rot = FLIP_X;
		return rot;
	case DRM_MODE_REFLECT_Y:
		rot = FLIP_Y;
		return rot;
	case DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y:
		rot = FLIP_XY;
		return rot;
	default:
		break;
	}

	switch (rotation & DRM_MODE_ROTATE_MASK) {
	case DRM_MODE_ROTATE_0:
		rot = ROT_0;
		break;
	case DRM_MODE_ROTATE_90:
		rot = ROT_90;
		break;
	case DRM_MODE_ROTATE_180:
		rot = ROT_180;
		break;
	case DRM_MODE_ROTATE_270:
		rot = ROT_270;
		break;
	default:
		rot = ROT_0;
		break;
	}

	return rot;
}

static inline u8 to_vs_yuv_color_space(u32 color_space)
{
	u8 cs;

	switch (color_space) {
	case DRM_COLOR_YCBCR_BT601:
		cs = COLOR_SPACE_601;
		break;
	case DRM_COLOR_YCBCR_BT709:
		cs = COLOR_SPACE_709;
		break;
	case DRM_COLOR_YCBCR_BT2020:
		cs = COLOR_SPACE_2020;
		break;
	default:
		cs = COLOR_SPACE_601;
		break;
	}

	return cs;
}

static void dc_deinit(struct device *dev)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);

	dc_hw_enable_interrupt(&dc->hw, 0);
	dc_hw_deinit(&dc->hw);
}

static int dc_init(struct device *dev)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);
	int ret;

	dc->first_frame = true;

	dc_hw_enable_interrupt(&dc->hw, false);

	ret = dc_hw_init(&dc->hw);
	if (ret) {
		dev_err(dev, "failed to init DC HW\n");
		return ret;
	}

	return 0;
}

static void vs_dc_enable(struct device *dev, struct drm_crtc *crtc)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);
	struct vs_crtc_state *crtc_state = to_vs_crtc_state(crtc->state);
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	struct dc_hw_display display;
	struct vs_drm_private *priv = to_vs_priv(crtc->dev);
	int ret;

	display.bus_format = crtc_state->output_fmt;
	display.h_active = mode->hdisplay;
	display.h_total = mode->htotal;
	display.h_sync_start = mode->hsync_start;
	display.h_sync_end = mode->hsync_end;
	if (mode->flags & DRM_MODE_FLAG_PHSYNC)
		display.h_sync_polarity = true;
	else
		display.h_sync_polarity = false;

	display.v_active = mode->vdisplay;
	display.v_total = mode->vtotal;
	display.v_sync_start = mode->vsync_start;
	display.v_sync_end = mode->vsync_end;

	if (mode->flags & DRM_MODE_FLAG_PVSYNC)
		display.v_sync_polarity = true;
	else
		display.v_sync_polarity = false;

	display.sync_mode = crtc_state->sync_mode;
	display.dither_enable = crtc_state->dither_enable;

	display.enable = true;

	/* The pixel clock PLL is owned by the BMC */
	if (dc->pix_clk_rate != mode->clock)
		vs_dc_h2b_assign_task(priv, PIXEL_BIT, mode);

	ret = dc_hw_init(&dc->hw);
	if (ret)
		dev_err(dev, "failed to init DC HW\n");

	if (crtc_state->encoder_type == DRM_MODE_ENCODER_DSI)
		dc_hw_set_out(&dc->hw, OUT_DPI);
	else
		dc_hw_set_out(&dc->hw, OUT_DP);

	dc_hw_setup_display(&dc->hw, &display);
	vs_dc_h2b_assign_task(priv, DC_CRTC_ON, NULL);
}

static void vs_dc_disable(struct device *dev)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);
	struct vs_drm_private *priv = vs_dc_to_priv(dc);
	struct dc_hw_display display;

	display.enable = false;

	dc_hw_setup_display(&dc->hw, &display);
	vs_dc_h2b_assign_task(priv, DC_CRTC_OFF, NULL);
}

static bool vs_dc_mode_fixup(struct device *dev,
			     const struct drm_display_mode *mode,
			     struct drm_display_mode *adjusted_mode)
{
	return true;
}

static void vs_dc_set_gamma(struct device *dev, struct drm_color_lut *lut,
			    unsigned int size)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);
	u16 i, r, g, b;
	u8 bits;

	if (size != dc->hw.info->gamma_size) {
		dev_err(dev, "gamma size does not match!\n");
		return;
	}

	bits = dc->hw.info->gamma_bits;
	for (i = 0; i < size; i++) {
		r = drm_color_lut_extract(lut[i].red, bits);
		g = drm_color_lut_extract(lut[i].green, bits);
		b = drm_color_lut_extract(lut[i].blue, bits);
		dc_hw_update_gamma(&dc->hw, i, r, g, b);
	}
}

static void vs_dc_enable_gamma(struct device *dev, bool enable)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);

	dc_hw_enable_gamma(&dc->hw, enable);
}

static void vs_dc_enable_vblank(struct device *dev, bool enable)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);

	dc_hw_enable_interrupt(&dc->hw, enable);
}

static u32 calc_factor(u32 src, u32 dest)
{
	u32 factor = 1 << 16;

	if (src > 1  &&  dest > 1)
		factor = ((src - 1) << 16) / (dest - 1);

	return factor;
}

static void update_scale(struct dc_hw_scale *scale, int src_w, int src_h,
			 int dst_w, int dst_h, unsigned int rotation)
{
	int temp = 0;

	scale->enable = false;

	if (drm_rotation_90_or_270(rotation)) {
		temp = src_w;
		src_w = src_h;
		src_h = temp;
	}

	if (src_w != dst_w) {
		scale->scale_factor_x = calc_factor(src_w, dst_w);
		scale->enable = true;
	} else {
		scale->scale_factor_x = 1 << 16;
	}
	if (src_h != dst_h) {
		scale->scale_factor_y = calc_factor(src_h, dst_h);
		scale->enable = true;
	} else {
		scale->scale_factor_y = 1 << 16;
	}
}

static void update_fb(struct vs_plane *plane, struct dc_hw_fb *fb,
		      struct drm_plane_state *state)
{
	struct drm_framebuffer *drm_fb = state->fb;
	struct drm_rect *src = &state->src;

	fb->y_address = plane->dma_addr[0];
	fb->y_stride = drm_fb->pitches[0];
	if (drm_fb->format->format == DRM_FORMAT_YVU420) {
		fb->u_address = plane->dma_addr[2];
		fb->v_address = plane->dma_addr[1];
		fb->u_stride = drm_fb->pitches[2];
		fb->v_stride = drm_fb->pitches[1];
	} else {
		fb->u_address = plane->dma_addr[1];
		fb->v_address = plane->dma_addr[2];
		fb->u_stride = drm_fb->pitches[1];
		fb->v_stride = drm_fb->pitches[2];
	}

	fb->width = drm_rect_width(src) >> 16;
	fb->height = drm_rect_height(src) >> 16;
	/* Only linear buffers are supported */
	fb->tile_mode = 0;
	fb->rotation = to_vs_rotation(state->rotation);
	fb->yuv_color_space = to_vs_yuv_color_space(state->color_encoding);
	fb->enable = state->visible;
	update_format(drm_fb->format->format, fb);
	update_swizzle(drm_fb->format->format, fb);
}

static void update_degamma(struct vs_dc *dc, struct vs_plane *plane,
			   struct vs_plane_state *plane_state)
{
	dc_hw_update_degamma(&dc->hw, plane->id, plane_state->degamma);
	plane_state->degamma_changed = false;
}

static void update_primary_plane(struct vs_dc *dc, struct vs_plane *plane,
				 struct drm_plane *drm_plane,
				 struct drm_atomic_commit *drm_state)
{
	struct dc_hw_fb fb = { 0 };
	struct dc_hw_scale scale;
	struct drm_plane_state *state =
		 drm_atomic_get_new_plane_state(drm_state, drm_plane);

	struct vs_plane_state *plane_state = to_vs_plane_state(state);
	struct drm_crtc *crtc = state->crtc;
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;

	update_fb(plane, &fb, state);

	update_scale(&scale, fb.width, fb.height,
		     mode->hdisplay, mode->vdisplay, state->rotation);

	if (plane_state->degamma_changed)
		update_degamma(dc, plane, plane_state);

	dc_hw_update_plane(&dc->hw, plane->id, &fb, &scale);
}

static void update_overlay_plane(struct vs_dc *dc, struct vs_plane *plane,
				 struct drm_plane *drm_plane,
				 struct drm_atomic_commit *drm_state)
{
	struct dc_hw_fb fb = {0};
	struct dc_hw_scale scale;
	struct dc_hw_position pos;
	struct dc_hw_blend blend;
	struct drm_plane_state *state =
		 drm_atomic_get_new_plane_state(drm_state, drm_plane);

	struct vs_plane_state *plane_state = to_vs_plane_state(state);
	struct drm_rect *dest = &state->dst;

	update_fb(plane, &fb, state);

	update_scale(&scale, fb.width, fb.height,
		     drm_rect_width(dest), drm_rect_height(dest),
		     state->rotation);

	if (plane_state->degamma_changed)
		update_degamma(dc, plane, plane_state);

	dc_hw_update_plane(&dc->hw, plane->id, &fb, &scale);
	pos.start_x = dest->x1;
	pos.start_y = dest->y1;
	pos.end_x = dest->x2;
	pos.end_y = dest->y2;
	dc_hw_set_position(&dc->hw, &pos);

	blend.alpha = (u8)(state->alpha >> 8);
	blend.blend_mode = (u8)(state->pixel_blend_mode);
	dc_hw_set_blend(&dc->hw, &blend);
}

static void update_cursor_plane(struct vs_dc *dc, struct vs_plane *plane,
				struct drm_plane *drm_plane,
				struct drm_atomic_commit *drm_state)
{
	struct drm_plane_state *state =
		 drm_atomic_get_new_plane_state(drm_state, drm_plane);
	struct dc_hw_cursor cursor;

	cursor.address = plane->dma_addr[0];
	cursor.x = state->crtc_x;
	cursor.y = state->crtc_y;
	cursor.hot_x = state->hotspot_x;
	cursor.hot_y = state->hotspot_y;
	cursor.enable = true;

	dc_hw_update_cursor(&dc->hw, &cursor);
}

static void vs_dc_update_plane(struct device *dev, struct vs_plane *plane,
			       struct drm_plane *drm_plane,
			       struct drm_atomic_commit *drm_state)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);
	enum drm_plane_type type = plane->base.type;

	switch (type) {
	case DRM_PLANE_TYPE_PRIMARY:
		update_primary_plane(dc, plane, drm_plane, drm_state);
		break;
	case DRM_PLANE_TYPE_OVERLAY:
		update_overlay_plane(dc, plane, drm_plane, drm_state);
		break;
	case DRM_PLANE_TYPE_CURSOR:
		update_cursor_plane(dc, plane, drm_plane, drm_state);
		break;
	default:
		break;
	}
}

static void vs_dc_disable_plane(struct device *dev, struct vs_plane *plane)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);
	enum drm_plane_type type = plane->base.type;
	struct dc_hw_fb fb = {0};
	struct dc_hw_cursor cursor = {0};

	switch (type) {
	case DRM_PLANE_TYPE_PRIMARY:
	case DRM_PLANE_TYPE_OVERLAY:
		fb.enable = false;
		dc_hw_update_plane(&dc->hw, plane->id, &fb, NULL);
		break;
	case DRM_PLANE_TYPE_CURSOR:
		cursor.enable = false;
		dc_hw_update_cursor(&dc->hw, &cursor);
		break;
	default:
		break;
	}
}

static bool vs_dc_mod_supported(const struct vs_plane_info *plane_info,
				u64 modifier)
{
	const u64 *mods;

	if (!plane_info->modifiers)
		return false;

	for (mods = plane_info->modifiers; *mods != DRM_FORMAT_MOD_INVALID; mods++) {
		if (*mods == modifier)
			return true;
	}

	return false;
}

static int vs_dc_check_plane(struct device *dev, struct vs_plane *plane,
			     struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_plane_state =
			 drm_atomic_get_new_plane_state(state, &plane->base);

	struct vs_dc *dc = dev_to_vs_dc(dev);
	struct drm_framebuffer *fb = new_plane_state->fb;
	const struct vs_plane_info *plane_info;
	struct drm_crtc *crtc = new_plane_state->crtc;
	struct drm_crtc_state *crtc_state;

	plane_info = &dc->hw.info->planes[plane->id];

	if (fb->width < plane_info->min_width ||
	    fb->width > plane_info->max_width ||
	    fb->height < plane_info->min_height ||
	    fb->height > plane_info->max_height)
		dev_err_once(dev, "buffer size may not support on plane%d.\n",
			     plane->id);

	if (plane->base.type != DRM_PLANE_TYPE_CURSOR &&
	    !vs_dc_mod_supported(plane_info, fb->modifier)) {
		dev_err(dev, "unsupported modifier on plane%d.\n", plane->id);
		return -EINVAL;
	}

	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	if (!crtc_state)
		return -EINVAL;

	return drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
						  plane_info->min_scale,
						  plane_info->max_scale,
						  true, true);
}

static irqreturn_t dc_isr(int irq, void *data)
{
	struct vs_dc *dc = data;

	if (!dc->crtc)
		return IRQ_HANDLED;

	if (!dc->crtc->base.state)
		return IRQ_HANDLED;

	dc_hw_get_interrupt(&dc->hw);

	vs_crtc_handle_vblank(&dc->crtc->base,
			      dc_hw_check_underflow(&dc->hw));

	return IRQ_HANDLED;
}

static void vs_dc_commit(struct device *dev)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);

	if (!dc->first_frame) {
		if (dc_hw_flip_in_progress(&dc->hw))
			udelay(100);

		dc_hw_enable_shadow_register(&dc->hw, false);
	}

	dc_hw_commit(&dc->hw);

	if (dc->first_frame)
		dc->first_frame = false;

	dc_hw_enable_shadow_register(&dc->hw, true);
}

static const struct vs_crtc_funcs dc_crtc_funcs = {
	.enable			= vs_dc_enable,
	.disable		= vs_dc_disable,
	.mode_fixup		= vs_dc_mode_fixup,
	.set_gamma		= vs_dc_set_gamma,
	.enable_gamma		= vs_dc_enable_gamma,
	.enable_vblank		= vs_dc_enable_vblank,
	.commit			= vs_dc_commit,
};

static const struct vs_plane_funcs dc_plane_funcs = {
	.update			= vs_dc_update_plane,
	.disable		= vs_dc_disable_plane,
	.check			= vs_dc_check_plane,
};

static int dc_get_bmc_comm_csr(struct device *dev, struct drm_device *drm_dev)
{
	struct vs_drm_private *priv = to_vs_priv(drm_dev);
	struct pci_dev *pdev = to_pci_dev(drm_dev->dev);
	resource_size_t addr[2];

	addr[0] = pci_resource_start(pdev, VS_CSR_BAR);

	if (priv->flags == VS_DC_FLAG_IS_HOST0) {
		addr[1] = addr[0] + H2B_BASE_OFF;
	} else {
		addr[0] = addr[0] + B2H_SIZE;
		addr[1] = addr[0] + B2H_SIZE + H2B_SIZE;
	}

	priv->comm_b2h = devm_ioremap(dev, addr[0], B2H_SIZE);
	priv->comm_h2b = devm_ioremap(dev, addr[1], H2B_SIZE);
	if (!priv->comm_b2h || !priv->comm_h2b)
		return -ENOMEM;

	priv->node_type = vs_dc_read_reg(priv->comm_h2b, VS_NODE_TYPE);

	return 0;
}

/*
 * Post an event to the BMC firmware. PIXEL_BIT carries the pixel clock of
 * @content (a struct drm_display_mode), MODE_BIT carries the whole mode.
 *
 * The mailbox is a single set of registers, so only one transaction may be
 * in flight: the caller must hold priv->bmc_lock.
 */
void __vs_dc_h2b_assign_task(struct vs_drm_private *priv, u32 event_type,
			     void *content)
{
	struct vs_dc *dc = &priv->dc;
	struct drm_display_mode *mode = content;
	u32 val = 0, i;

	lockdep_assert_held(&priv->bmc_lock);

	val |= event_type;
	for (i = 0; i < COMM_TRY_CONT; i++) {
		if (!vs_dc_read_reg(priv->comm_h2b, H2B_DONE)) {
			if (event_type == PIXEL_BIT) {
				vs_dc_write_reg(priv->comm_h2b, mode->clock,
						H2B_PIXEL);
				dc->pix_clk_rate = mode->clock;
			} else if (event_type == MODE_BIT) {
				memcpy_toio(priv->comm_h2b + H2B_DATA, mode,
					    sizeof(struct drm_display_mode));
			}
			vs_dc_write_reg(priv->comm_h2b, val, H2B_TYPE);
			vs_dc_write_reg(priv->comm_h2b, 1, H2B_DONE);
			break;
		}

		if (event_type == PIXEL_BIT)
			dc->pix_clk_rate = 0;

		dev_dbg(priv->base.dev, "retry set event: 0x%x\n", event_type);
		usleep_range(100, 200);
	}

	if (!vs_h2b_wait_ack(priv, event_type)) {
		vs_dc_write_reg(priv->comm_h2b, 0, H2B_DONE);
		if (event_type == PIXEL_BIT)
			dc->pix_clk_rate = 0;
		dev_err(priv->base.dev, "failed to set 0x%x, step 1\n",
			event_type);
	}
}

void vs_dc_h2b_assign_task(struct vs_drm_private *priv, u32 event_type,
			   void *content)
{
	mutex_lock(&priv->bmc_lock);
	__vs_dc_h2b_assign_task(priv, event_type, content);
	mutex_unlock(&priv->bmc_lock);
}

static int dc_bind(struct device *dev, struct drm_device *drm_dev)
{
	struct vs_drm_private *priv = to_vs_priv(drm_dev);
	struct vs_dc *dc = &priv->dc;
	struct vs_crtc *crtc;
	const struct vs_dc_info *dc_info;
	const struct vs_plane_info *plane_info;
	struct vs_plane *plane;
	struct drm_plane *drm_plane, *tmp;
	int i, ret;

	ret = dc_init(dev);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize DC hardware.\n");
		return ret;
	}

	dc_info = dc->hw.info;

	crtc = vs_crtc_create(drm_dev, dc_info);
	if (!crtc) {
		dev_err(dev, "Failed to create CRTC.\n");
		ret = -ENOMEM;
		goto err_clean_dc;
	}

	crtc->dev = dev;
	crtc->funcs = &dc_crtc_funcs;

	for (i = 0; i < dc_info->plane_num; i++) {
		plane_info = &dc_info->planes[i];

		plane = vs_plane_create(drm_dev, plane_info,
					drm_crtc_mask(&crtc->base));
		if (!plane) {
			ret = -ENOMEM;
			goto err_cleanup_planes;
		}

		plane->funcs = &dc_plane_funcs;

		if (plane_info->type == DRM_PLANE_TYPE_PRIMARY) {
			crtc->base.primary = &plane->base;
			drm_dev->mode_config.min_width = plane_info->min_width;
			drm_dev->mode_config.min_height =
						plane_info->min_height;
			drm_dev->mode_config.max_width = plane_info->max_width;
			drm_dev->mode_config.max_height =
						plane_info->max_height;
		}

		if (plane_info->type == DRM_PLANE_TYPE_CURSOR) {
			crtc->base.cursor = &plane->base;
			drm_dev->mode_config.cursor_width =
						plane_info->max_width;
			drm_dev->mode_config.cursor_height =
						plane_info->max_height;
		}
	}

	dc->crtc = crtc;

	if (dc_info->pitch_alignment > priv->pitch_alignment)
		priv->pitch_alignment = dc_info->pitch_alignment;

	return 0;

err_cleanup_planes:
	list_for_each_entry_safe(drm_plane, tmp,
				 &drm_dev->mode_config.plane_list, head)
		if (drm_plane->possible_crtcs == drm_crtc_mask(&crtc->base))
			vs_plane_destroy(drm_plane);

	vs_crtc_destroy(&crtc->base);
err_clean_dc:
	dc_deinit(dev);
	return ret;
}

static void dc_unbind(struct device *dev)
{
	struct vs_dc *dc = dev_to_vs_dc(dev);

	dc_deinit(dev);
	pci_free_irq(to_pci_dev(dev), VS_DC_IRQ, dc);
}

static int dc_request_irq(struct pci_dev *pdev, struct vs_dc *dc)
{
	struct device *dev = &pdev->dev;
	int ret, nr_irqs;

	nr_irqs = pci_alloc_irq_vectors(pdev, VS_MIN_VECS, VS_MAX_VECS,
					PCI_IRQ_MSI | PCI_IRQ_MSIX);
	if (nr_irqs < 0) {
		dev_err(dev, "Failed to allocate msi irqs: %d\n", nr_irqs);
		return nr_irqs;
	}

	dev_dbg(dev, "dc irq: %d, %d vectors\n",
		pci_irq_vector(pdev, VS_DC_IRQ), nr_irqs);

	ret = pci_request_irq(pdev, VS_DC_IRQ, dc_isr, NULL, dc, "%s-dc",
			      dev_name(dev));
	if (ret < 0) {
		dev_err(dev, "Failed to request dc irq: %d\n", ret);
		return ret;
	}

	return 0;
}

int vs_dc_pci_init(struct drm_device *drm_dev)
{
	struct pci_dev *pdev = to_pci_dev(drm_dev->dev);
	struct device *dev = &pdev->dev;
	struct vs_drm_private *priv = to_vs_priv(drm_dev);
	struct vs_dc *dc = &priv->dc;
	resource_size_t addr;
	int ret;
	unsigned int chip_id, chip_revision, chip_patch_revision;
	unsigned int chip_info, product_id;

	ret = dc_request_irq(pdev, dc);
	if (ret)
		return ret;

	addr = pci_resource_start(pdev, VS_DC_BAR);
	dev_dbg(dev, "dc csr: %pa, len: %pa\n", &addr,
		&pdev->resource[VS_DC_BAR].end);

	dc->hw.hi_base = devm_ioremap(dev, addr, HI_BASE_SIZE);
	dc->hw.reg_base = devm_ioremap(dev, addr + DC_REG_BASE, DC_REG_RANGE);
	if (!dc->hw.hi_base || !dc->hw.reg_base)
		return -ENOMEM;

	dc->flags = priv->flags;

	ret = dc_get_bmc_comm_csr(dev, drm_dev);
	if (ret < 0) {
		dev_err(dev, "Failed to map the BMC mailboxes.\n");
		return ret;
	}

	chip_id = hi_read(&dc->hw, 0x0020);
	chip_revision = hi_read(&dc->hw, 0x0024);
	chip_patch_revision = hi_read(&dc->hw, 0x0098);
	chip_info = hi_read(&dc->hw, 0x00A4);
	product_id = hi_read(&dc->hw, 0x00A8);

	dev_info(dev, "DC hardware: chip id 0x%08x, revision 0x%08x, patch revision 0x%08x, info 0x%08x, product id 0x%08x\n",
		 chip_id, chip_revision, chip_patch_revision, chip_info,
		 product_id);

	return dc_bind(dev, drm_dev);
}

void vs_dc_pci_deinit(struct drm_device *drm_dev)
{
	struct device *dev = drm_dev->dev;
	struct vs_drm_private *priv = to_vs_priv(drm_dev);

	vs_dc_write_reg(priv->comm_b2h, 0x1, BMC_DC_REMOVE_STATUS);
	vs_dc_write_reg(priv->comm_h2b, 0, H2B_VCE_MODE);
	dc_unbind(dev);
}
