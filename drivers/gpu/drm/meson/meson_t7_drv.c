// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/clk.h>
#include <linux/devm-helpers.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/meson/meson_sm.h>
#include <linux/interrupt.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/display/drm_hdmi_helper.h>
#include <drm/display/drm_hdmi_state_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "meson_t7.h"

#define OSD_ENABLE			BIT(21)
#define OSD_MEM_LINEAR_ADDR		BIT(2)
#define OSD_BLK0_ENABLE			BIT(0)
#define OSD_GLOBAL_ALPHA_SHIFT		12
#define OSD_REPLACE_EN			BIT(14)
#define OSD_ENDIANNESS_LE		BIT(15)
#define OSD_BLK_MODE_16			(0x04 << 8)
#define OSD_BLK_MODE_32			(0x05 << 8)
#define OSD_COLOR_MATRIX_32_ARGB	(0x01 << 2)
#define OSD_COLOR_MATRIX_32_ABGR	(0x02 << 2)
#define OSD_COLOR_MATRIX_16_RGB565	(0x04 << 2)
/* OSD FIFO depth and burst settings, from the vendor kernel. */
#define OSD_FIFO_CTRL_DEFAULT		0x82820501

#define OSD_BLEND_DIN_MUX(din, osd)	((osd) << ((din) * 4))
#define OSD_BLEND_DIN_NONE		4
#define OSD_BLEND_DIN_EN_SHIFT		20
#define OSD_BLEND2_PREMULT		(3U << 27)
#define OSD_BLEND_HOLD_LINES(n)		((u32)(n) << 29)
#define OSD_BLEND_SCOPE_NONE		0xffffffff

#define T7_CURSOR_SIZE			256

#define VENC_INTCTRL_ENCP_VSYNC_EN	BIT(9)

#define OSD1_HDR2_TOP_EN		BIT(13)
#define OSD1_HDR2_ONLY_MAT		BIT(16)

#define T7_INFOFRAME_BANK_AVI		0
#define T7_INFOFRAME_BANK_SPD		3
#define T7_INFOFRAME_BANK_VENDOR	5

struct t7_osd {
	u32 ctrl_stat;
	u32 ctrl_stat2;
	u32 blk0_cfg_w0;
	u32 blk0_cfg_w1;
	u32 blk0_cfg_w2;
	u32 blk0_cfg_w3;
	u32 blk0_cfg_w4;
	u32 blk1_cfg_w4;
	u32 blk2_cfg_w4;
	u32 fifo_ctrl_stat;
	u32 mali_unpack_ctrl;
	u32 dimm_ctrl;
	u32 wrap;
	u32 scope_h;
	u32 scope_v;
	unsigned int din;
	unsigned int id;
};

static const struct t7_osd t7_osd1 = {
	.ctrl_stat = VIU_OSD1_CTRL_STAT,
	.ctrl_stat2 = VIU_OSD1_CTRL_STAT2,
	.blk0_cfg_w0 = VIU_OSD1_BLK0_CFG_W0,
	.blk0_cfg_w1 = VIU_OSD1_BLK0_CFG_W1,
	.blk0_cfg_w2 = VIU_OSD1_BLK0_CFG_W2,
	.blk0_cfg_w3 = VIU_OSD1_BLK0_CFG_W3,
	.blk0_cfg_w4 = VIU_OSD1_BLK0_CFG_W4,
	.blk1_cfg_w4 = VIU_OSD1_BLK1_CFG_W4,
	.blk2_cfg_w4 = VIU_OSD1_BLK2_CFG_W4,
	.fifo_ctrl_stat = VIU_OSD1_FIFO_CTRL_STAT,
	.mali_unpack_ctrl = VIU_OSD1_MALI_UNPACK_CTRL,
	.dimm_ctrl = VIU_OSD1_DIMM_CTRL,
	.wrap = VPP_WRAP_OSD1_MATRIX,
	.scope_h = VIU_OSD_BLEND_DIN0_SCOPE_H,
	.scope_v = VIU_OSD_BLEND_DIN0_SCOPE_V,
	.din = 0,
	.id = 0,
};

static const struct t7_osd t7_osd2 = {
	.ctrl_stat = VIU_OSD2_CTRL_STAT,
	.ctrl_stat2 = VIU_OSD2_CTRL_STAT2,
	.blk0_cfg_w0 = VIU_OSD2_BLK0_CFG_W0,
	.blk0_cfg_w1 = VIU_OSD2_BLK0_CFG_W1,
	.blk0_cfg_w2 = VIU_OSD2_BLK0_CFG_W2,
	.blk0_cfg_w3 = VIU_OSD2_BLK0_CFG_W3,
	.blk0_cfg_w4 = VIU_OSD2_BLK0_CFG_W4,
	.blk1_cfg_w4 = VIU_OSD2_BLK1_CFG_W4,
	.blk2_cfg_w4 = VIU_OSD2_BLK2_CFG_W4,
	.fifo_ctrl_stat = VIU_OSD2_FIFO_CTRL_STAT,
	.mali_unpack_ctrl = VIU_OSD2_MALI_UNPACK_CTRL,
	.dimm_ctrl = VIU_OSD2_DIMM_CTRL,
	.wrap = VPP_WRAP_OSD2_MATRIX,
	.scope_h = VIU_OSD_BLEND_DIN1_SCOPE_H,
	.scope_v = VIU_OSD_BLEND_DIN1_SCOPE_V,
	.din = 1,
	.id = 1,
};

static const struct t7_osd *const t7_osds[T7_NUM_OSD] = { &t7_osd1, &t7_osd2 };

static void t7_osd_disable(struct meson_t7_drm *t7, const struct t7_osd *osd)
{
	t7_vpu_bits(t7, osd->ctrl_stat, 0, 0, 1);
	t7_vpu_bits(t7, VIU_OSD_BLEND_CTRL, 0,
		    OSD_BLEND_DIN_EN_SHIFT + osd->din, 1);
	t7_vpu_write(t7, osd->scope_h, OSD_BLEND_SCOPE_NONE);
	t7_vpu_write(t7, osd->scope_v, OSD_BLEND_SCOPE_NONE);
	t7->osd_hw_on &= ~BIT(osd->id);
}

static void t7_osd_write(struct meson_t7_drm *t7, const struct t7_osd *osd,
			 const struct t7_osd_state *s, bool blend)
{
	t7_vpu_write(t7, osd->blk0_cfg_w0, s->cfg_w0);
	t7_vpu_write(t7, osd->blk0_cfg_w1, s->cfg_w1);
	t7_vpu_write(t7, osd->blk0_cfg_w2, s->cfg_w2);
	t7_vpu_write(t7, osd->blk0_cfg_w3, s->cfg_w3);
	t7_vpu_write(t7, osd->blk0_cfg_w4, s->cfg_w4);
	t7_vpu_write(t7, osd->blk1_cfg_w4, s->addr);
	t7_vpu_bits(t7, osd->blk2_cfg_w4, s->stride, 0, 12);

	t7_vpu_bits(t7, osd->mali_unpack_ctrl, 0, 31, 1);
	t7_vpu_bits(t7, osd->mali_unpack_ctrl, s->premult, 28, 1);

	t7_vpu_bits(t7, osd->ctrl_stat2, 0xff, 6, 8);
	t7_vpu_bits(t7, osd->ctrl_stat2, !s->alpha, 14, 1);
	t7_vpu_bits(t7, osd->ctrl_stat2, 0, 1, 1);

	t7_vpu_write(t7, osd->fifo_ctrl_stat, OSD_FIFO_CTRL_DEFAULT);
	t7_vpu_write(t7, osd->dimm_ctrl, 0);

	/* (7 << 24): vendor kernel default; global alpha 0x100 is opaque. */
	t7_vpu_write(t7, osd->ctrl_stat,
		     (7 << 24) | OSD_ENABLE | (0x100 << OSD_GLOBAL_ALPHA_SHIFT) |
		     OSD_MEM_LINEAR_ADDR | OSD_BLK0_ENABLE);
	t7->osd_hw_on |= BIT(osd->id);

	if (!blend)
		return;

	t7_vpu_write(t7, osd->scope_h, s->scope_h);
	t7_vpu_write(t7, osd->scope_v, s->scope_v);
	t7_vpu_bits(t7, VIU_OSD_BLEND_CTRL, 1,
		    OSD_BLEND_DIN_EN_SHIFT + osd->din, 1);
}

static void t7_osd_apply(struct meson_t7_drm *t7, bool two_step)
{
	unsigned int i;

	for (i = 0; i < T7_NUM_OSD; i++) {
		const struct t7_osd_state *s = &t7->osd_pend[i];

		if (!(t7->osd_dirty & BIT(i)))
			continue;

		if (!s->enable) {
			t7_osd_disable(t7, t7_osds[i]);
			t7->osd_dirty &= ~BIT(i);
		} else if (two_step && !(t7->osd_hw_on & BIT(i))) {
			t7_osd_write(t7, t7_osds[i], s, false);
		} else {
			t7_osd_write(t7, t7_osds[i], s, true);
			t7->osd_dirty &= ~BIT(i);
		}
	}
}

static void t7_osd_matrix_set(struct meson_t7_drm *t7, bool limited)
{
	u32 gain = limited ? 876 : 1024;
	u32 offset = limited ? 64 : 0;
	unsigned int i;

	for (i = 0; i < T7_NUM_OSD; i++) {
		u32 m = t7_osds[i]->wrap;

		t7_vpu_write(t7, m + WRAP_MATRIX_PRE_OFFSET0_1, 0);
		t7_vpu_write(t7, m + WRAP_MATRIX_PRE_OFFSET2, 0);
		t7_vpu_write(t7, m + WRAP_MATRIX_COEF00_01, gain);
		t7_vpu_write(t7, m + WRAP_MATRIX_COEF02_10, 0);
		t7_vpu_write(t7, m + WRAP_MATRIX_COEF11_12, gain);
		t7_vpu_write(t7, m + WRAP_MATRIX_COEF20_21, gain << 16);
		t7_vpu_write(t7, m + WRAP_MATRIX_COEF22, 0);
		t7_vpu_write(t7, m + WRAP_MATRIX_OFFSET0_1, (offset << 16) | offset);
		t7_vpu_write(t7, m + WRAP_MATRIX_OFFSET2, offset);
		t7_vpu_bits(t7, m + WRAP_MATRIX_EN_CTRL, 1, 0, 1);
	}
}

static void t7_osd1_hdr2_bypass(struct meson_t7_drm *t7)
{
	u32 v = t7_vpu_read(t7, OSD1_HDR2_CTRL);

	t7_vpu_write(t7, OSD1_HDR2_CTRL,
		     v & ~(OSD1_HDR2_TOP_EN | OSD1_HDR2_ONLY_MAT));
	t7_vpu_write(t7, OSD1_HDR2_MATRIXI_EN_CTRL, 0);
	t7_vpu_write(t7, OSD1_HDR2_MATRIXO_EN_CTRL, 0);
	drm_dbg_driver(&t7->drm, "OSD1 HDR2 ctrl %08x -> %08x\n", v,
		       t7_vpu_read(t7, OSD1_HDR2_CTRL));
}

/*
 * The firmware owns the routing of the video encoders to the HDMI TX. Ask
 * it to connect ENCP, then select ENCP as the VIU source (0x3c, from the
 * vendor kernel).
 */
static void t7_venc_route(struct meson_t7_drm *t7)
{
	int ret;

	ret = meson_sm_call(t7->sm, SM_HDCPTX_IOOPR, NULL, T7_CONF_ENC_IDX, 1, 0, 0, 0);
	if (ret)
		drm_err(&t7->drm, "encoder routing failed: %d\n", ret);

	ret = regmap_update_bits(t7->sysctrl, SYSCTRL_VPU_SECURE_REG0,
				 SYSCTRL_VPU_SECURE_ENC, 0);
	if (ret)
		drm_err(&t7->drm, "VPU secure bit: %d\n", ret);
	t7_vpu_write(t7, VPU_VIU_VENC_MUX_CTRL, 0x3c);
}

static void t7_vpp_init(struct meson_t7_drm *t7)
{
	t7_vpu_write(t7, VIU_OSD1_CTRL_STAT, 0);
	t7_vpu_write(t7, VIU_OSD2_CTRL_STAT, 0);
	t7_vpu_write(t7, VIU_OSD3_CTRL_STAT, 0);
	t7_vpu_write(t7, VIU_OSD4_CTRL_STAT, 0);

	/* Vendor U-Boot defaults: hold lines, and the matrix probe select. */
	t7_vpu_write(t7, VPP_HOLD_LINES, 0x08080808);
	t7_vpu_bits(t7, VPP_MATRIX_CTRL, 0xf, 11, 4);

	t7_vpu_bits(t7, VPP_VD1_DSC_CTRL, 1, 4, 1);
	t7_vpu_bits(t7, VPP_VD1_DSC_CTRL, 0, 5, 1);
	t7_vpu_bits(t7, VPP_VD2_DSC_CTRL, 1, 4, 1);
	t7_vpu_bits(t7, VPP_VD2_DSC_CTRL, 0, 5, 1);
	t7_vpu_bits(t7, VPP_VD3_DSC_CTRL, 1, 4, 1);
	t7_vpu_bits(t7, VPP_VD3_DSC_CTRL, 0, 5, 1);

	/*
	 * As the vendor U-Boot: OSD Dolby bypass on (bits 14 and 19), and the
	 * 12-bit OSD input path (bits 15 and 20 clear).
	 */
	t7_vpu_bits(t7, MALI_AFBCD_TOP_CTRL, 1, 14, 1);
	t7_vpu_bits(t7, MALI_AFBCD_TOP_CTRL, 0, 15, 1);
	t7_vpu_bits(t7, MALI_AFBCD_TOP_CTRL, 0, 16, 1);
	t7_vpu_bits(t7, MALI_AFBCD_TOP_CTRL, 1, 19, 1);
	t7_vpu_bits(t7, MALI_AFBCD_TOP_CTRL, 0, 20, 1);
	t7_vpu_bits(t7, MALI_AFBCD_TOP_CTRL, 0, 21, 1);
	t7_vpu_bits(t7, MALI_AFBCD1_TOP_CTRL, 1, 19, 1);
	t7_vpu_bits(t7, MALI_AFBCD1_TOP_CTRL, 0, 20, 1);
	t7_vpu_bits(t7, MALI_AFBCD2_TOP_CTRL, 1, 19, 1);
	t7_vpu_bits(t7, MALI_AFBCD2_TOP_CTRL, 0, 20, 1);

	t7_vpu_bits(t7, VPP_OSD1_SCALE_CTRL, 2, 0, 3);
	t7_vpu_bits(t7, VPP_OSD2_SCALE_CTRL, 3, 0, 3);
	t7_vpu_write(t7, T7_VPP_OSD_SC_CTRL0, 0);
	t7_vpu_write(t7, T7_OSD2_SC_CTRL0, 0);

	t7_osd1_hdr2_bypass(t7);
	t7_osd_matrix_set(t7, false);

	/* OSDn feeds blend input n (vendor kernel default). */
	t7_vpu_write(t7, OSD_PATH_MISC_CTRL, 0x43210000);

	t7_vpu_write(t7, VD1_BLEND_SRC_CTRL, 0);
	t7_vpu_write(t7, VD2_BLEND_SRC_CTRL, 0);
	t7_vpu_write(t7, OSD1_BLEND_SRC_CTRL, (4 << 8) | BIT(20));

	t7_vpu_write(t7, VIU_OSD_BLEND_CTRL,
		     OSD_BLEND_HOLD_LINES(4) | OSD_BLEND2_PREMULT |
		     OSD_BLEND_DIN_MUX(0, 1) |
		     OSD_BLEND_DIN_MUX(1, 2) |
		     OSD_BLEND_DIN_MUX(2, OSD_BLEND_DIN_NONE) |
		     OSD_BLEND_DIN_MUX(3, OSD_BLEND_DIN_NONE));
	t7_osd_disable(t7, &t7_osd1);
	t7_osd_disable(t7, &t7_osd2);
	t7_vpu_write(t7, VIU_OSD_BLEND_DUMMY_DATA0, 0);
	t7_vpu_write(t7, VIU_OSD_BLEND_DUMMY_ALPHA, 0);

	t7_vpu_write(t7, VENC_INTCTRL, 0);
}

static void t7_blend_setup(struct meson_t7_drm *t7, u32 w, u32 h)
{
	t7_vpu_write(t7, VIU_OSD_BLEND_BLEND0_SIZE, (h << 16) | w);
	t7_vpu_write(t7, VIU_OSD_BLEND_BLEND1_SIZE, (h << 16) | w);

	t7_vpu_write(t7, VPP_OSD1_IN_SIZE, (h << 16) | w);
	t7_vpu_write(t7, VPP_OSD1_BLD_H_SCOPE, w - 1);
	t7_vpu_write(t7, VPP_OSD1_BLD_V_SCOPE, h - 1);
	t7_vpu_write(t7, VPP_PREBLEND_H_SIZE, (h << 16) | w);
	t7_vpu_write(t7, VPP_POSTBLEND_H_SIZE, w);
	t7_vpu_write(t7, VPP_OUT_H_V_SIZE, (w << 16) | h);
	/* Enable the postblend and the OSD paths (vendor kernel value). */
	t7_vpu_write(t7, VPP_MISC, t7_vpu_read(t7, VPP_MISC) | 0x488);
}

static const u32 t7_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_RGB565,
};

struct t7_plane {
	struct drm_plane base;
	const struct t7_osd *osd;
};

static const struct t7_osd *t7_plane_osd(struct drm_plane *plane)
{
	return container_of(plane, struct t7_plane, base)->osd;
}

static int t7_plane_atomic_check(struct drm_plane *plane,
				 struct drm_atomic_commit *state)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	bool cursor = plane->type == DRM_PLANE_TYPE_CURSOR;
	struct drm_crtc_state *cs = NULL;
	int ret;

	if (ps->crtc)
		cs = drm_atomic_get_new_crtc_state(state, ps->crtc);

	ret = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING, cursor, true);
	if (ret || !ps->visible)
		return ret;

	/* The OSD takes the address and the line stride in 16-byte units. */
	if (ps->fb->offsets[0] & 0xf || ps->fb->pitches[0] & 0xf)
		return -EINVAL;

	if (cursor && (drm_rect_width(&ps->src) >> 16 > T7_CURSOR_SIZE ||
		       drm_rect_height(&ps->src) >> 16 > T7_CURSOR_SIZE))
		return -EINVAL;

	return 0;
}

static void t7_plane_atomic_update(struct drm_plane *plane,
				   struct drm_atomic_commit *state)
{
	struct meson_t7_drm *t7 = to_t7(plane->dev);
	const struct t7_osd *osd = t7_plane_osd(plane);
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct t7_osd_state *s = &t7->osd_next[osd->id];
	struct drm_framebuffer *fb = ps->fb;
	struct drm_rect *d = &ps->dst;
	u32 src_x = ps->src.x1 >> 16, src_y = ps->src.y1 >> 16;
	u32 w = drm_rect_width(&ps->src) >> 16;
	u32 h = drm_rect_height(&ps->src) >> 16;
	u32 cfg0 = OSD_ENDIANNESS_LE;
	dma_addr_t addr;

	*s = (struct t7_osd_state){};
	t7->osd_staged |= BIT(osd->id);

	if (!ps->visible)
		return;

	s->alpha = fb->format->has_alpha &&
		   ps->pixel_blend_mode != DRM_MODE_BLEND_PIXEL_NONE;
	s->premult = s->alpha && ps->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI;

	addr = drm_fb_dma_get_gem_addr(fb, ps, 0);
	addr -= src_y * fb->pitches[0] + src_x * fb->format->cpp[0];

	switch (fb->format->format) {
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		cfg0 |= OSD_BLK_MODE_32 | OSD_COLOR_MATRIX_32_ABGR;
		break;
	case DRM_FORMAT_RGB565:
		cfg0 |= OSD_BLK_MODE_16 | OSD_COLOR_MATRIX_16_RGB565;
		break;
	default:
		cfg0 |= OSD_BLK_MODE_32 | OSD_COLOR_MATRIX_32_ARGB;
		break;
	}

	s->enable = true;
	s->cfg_w0 = cfg0;
	s->cfg_w1 = ((src_x + w - 1) << 16) | src_x;
	s->cfg_w2 = ((src_y + h - 1) << 16) | src_y;
	s->cfg_w3 = ((d->x2 - 1) << 16) | d->x1;
	s->cfg_w4 = ((d->y2 - 1) << 16) | d->y1;
	s->addr = addr >> 4;
	s->stride = fb->pitches[0] >> 4;
	s->scope_h = s->cfg_w3;
	s->scope_v = s->cfg_w4;
}

static void t7_plane_atomic_disable(struct drm_plane *plane,
				    struct drm_atomic_commit *state)
{
	struct meson_t7_drm *t7 = to_t7(plane->dev);
	const struct t7_osd *osd = t7_plane_osd(plane);

	t7->osd_next[osd->id] = (struct t7_osd_state){};
	t7->osd_staged |= BIT(osd->id);
}

static const struct drm_plane_helper_funcs t7_plane_helper_funcs = {
	.atomic_check = t7_plane_atomic_check,
	.atomic_update = t7_plane_atomic_update,
	.atomic_disable = t7_plane_atomic_disable,
};

static const struct drm_plane_funcs t7_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.atomic_create_state = drm_atomic_helper_plane_create_state,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static void t7_encp_set_timing(struct meson_t7_drm *t7,
			       const struct drm_display_mode *m)
{
	u32 hact = m->hdisplay, htot = m->htotal;
	u32 hfront = m->hsync_start - m->hdisplay;
	u32 hsync = m->hsync_end - m->hsync_start;
	u32 vact = m->vdisplay, vtot = m->vtotal;
	u32 vfront = m->vsync_start - m->vdisplay;
	u32 vsync = m->vsync_end - m->vsync_start;
	u32 de_h_end = htot - (hfront - 5);
	u32 de_h_begin = de_h_end - hact;
	u32 de_v_end = vtot - (vfront - 1);
	u32 de_v_begin = de_v_end - vact;

	t7_vpu_write(t7, ENCP_VIDEO_EN, 0);
	t7_vpu_write(t7, ENCI_VIDEO_EN, 0);
	t7_vpu_write(t7, VPU_VENC_CTRL, 1);

	t7_vpu_write(t7, ENCP_DVI_HSO_BEGIN, 5);
	t7_vpu_write(t7, ENCP_DVI_HSO_END, 5 + hsync);
	t7_vpu_write(t7, ENCP_DVI_VSO_BLINE_EVN, 1);
	t7_vpu_write(t7, ENCP_DVI_VSO_ELINE_EVN, 1 + vsync);
	t7_vpu_write(t7, ENCP_DVI_VSO_BEGIN_EVN, 5);
	t7_vpu_write(t7, ENCP_DVI_VSO_END_EVN, 5);
	t7_vpu_write(t7, ENCP_DE_H_BEGIN, de_h_begin);
	t7_vpu_write(t7, ENCP_DE_H_END, de_h_end);
	t7_vpu_write(t7, ENCP_DE_V_BEGIN_EVEN, de_v_begin);
	t7_vpu_write(t7, ENCP_DE_V_END_EVEN, de_v_end);

	/* ENCP progressive mode settings, from the vendor kernel. */
	t7_vpu_write(t7, ENCP_VIDEO_MODE, 0x0040 | BIT(14));
	t7_vpu_write(t7, ENCP_VIDEO_MODE_ADV, 0x18);
	t7_vpu_write(t7, ENCP_VIDEO_HAVON_BEGIN, de_h_begin - 2);
	t7_vpu_write(t7, ENCP_VIDEO_HAVON_END, de_h_end - 3);
	t7_vpu_write(t7, ENCP_VIDEO_VAVON_BLINE, de_v_begin);
	t7_vpu_write(t7, ENCP_VIDEO_VAVON_ELINE, de_v_end - 1);
	t7_vpu_write(t7, ENCP_VIDEO_HSO_BEGIN, 3);
	t7_vpu_write(t7, ENCP_VIDEO_HSO_END, 3 + hsync);
	t7_vpu_write(t7, ENCP_VIDEO_VSO_BEGIN, 0);
	t7_vpu_write(t7, ENCP_VIDEO_VSO_END, 0);
	t7_vpu_write(t7, ENCP_VIDEO_VSO_BLINE, 1);
	t7_vpu_write(t7, ENCP_VIDEO_VSO_ELINE, 1 + vsync);
	t7_vpu_write(t7, ENCP_VIDEO_MAX_PXCNT, htot - 1);
	t7_vpu_write(t7, ENCP_VIDEO_MAX_LNCNT, vtot - 1);

	t7_venc_route(t7);
}

static void t7_crtc_atomic_enable(struct drm_crtc *crtc,
				  struct drm_atomic_commit *state)
{
	struct meson_t7_drm *t7 = to_t7(crtc->dev);
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_display_mode *m = &crtc_state->adjusted_mode;
	struct drm_connector_state *conn_state;
	struct drm_connector *connector;
	u32 hsel, vsel;

	connector = drm_atomic_get_new_connector_for_encoder(state, &t7->encoder);
	if (drm_WARN_ON(&t7->drm, !connector))
		return;
	conn_state = drm_atomic_get_new_connector_state(state, connector);

	/*
	 * Plane registers written after about line 8 of the frame tear
	 * (measured on the VIM4), so the vsync handler only writes them up
	 * to line 6, or to the end of the vsync pulse if that is earlier.
	 */
	t7->vsync_limit = min_t(u32, 6, 1 + m->vsync_end - m->vsync_start);

	t7_blend_setup(t7, m->hdisplay, m->vdisplay);
	t7_osd_matrix_set(t7, conn_state->hdmi.is_limited_range);

	t7_vpu_write(t7, ENCP_VIDEO_EN, 0);
	t7_vpu_write(t7, ENCI_VIDEO_EN, 0);
	if (meson_t7_hdmi_set_clk(t7, m, conn_state->hdmi.tmds_char_rate))
		drm_err(&t7->drm, "HDMI clocks failed\n");
	t7_encp_set_timing(t7, m);

	/* RGB 4:4:4, 8 bpc, from the vendor kernel. */
	t7_vpu_write(t7, VPU_HDMI_FMT_CTRL, (2 << 2) | BIT(10) | (2 << 22));
	t7_vpu_write(t7, VPU_HDMI_DITH_CNTL, 0);
	meson_t7_hdmi_config(t7, m, connector->display_info.is_hdmi);
	drm_atomic_helper_connector_hdmi_update_infoframes(connector, state);

	t7_vpu_bits(t7, ENCP_VIDEO_SYNC_MODE, 0, 4, 1);

	hsel = !!(m->flags & DRM_MODE_FLAG_PHSYNC);
	vsel = !!(m->flags & DRM_MODE_FLAG_PVSYNC);
	t7_vpu_write(t7, VPU_HDMI_SETTING,
		     1 | (hsel << 2) | (vsel << 3) | (3 << 16));

	t7_vpu_write(t7, ENCP_VIDEO_EN, 1);
	if (meson_t7_hdmi_phy_on(t7))
		drm_err(&t7->drm, "HDMI PHY power on failed\n");

	drm_crtc_vblank_on(crtc);
}

static void t7_crtc_atomic_disable(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct meson_t7_drm *t7 = to_t7(crtc->dev);
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);

	spin_lock_irq(&crtc->dev->event_lock);
	t7->osd_dirty = 0;
	if (t7->event) {
		drm_crtc_send_vblank_event(crtc, t7->event);
		t7->event = NULL;
	}
	if (t7->vbl_held) {
		t7->vbl_held = false;
		drm_crtc_vblank_put(crtc);
	}
	spin_unlock_irq(&crtc->dev->event_lock);

	drm_crtc_vblank_off(crtc);

	t7_osd_disable(t7, &t7_osd2);
	t7_osd_disable(t7, &t7_osd1);
	t7_vpu_write(t7, VPU_HDMI_SETTING, 0);
	t7_vpu_write(t7, ENCP_VIDEO_EN, 0);
	meson_t7_hdmi_disable(t7);

	/* Planes are not committed on an inactive CRTC: complete here. */
	if (crtc_state->event && !crtc_state->active) {
		spin_lock_irq(&crtc->dev->event_lock);
		drm_crtc_send_vblank_event(crtc, crtc_state->event);
		spin_unlock_irq(&crtc->dev->event_lock);
		crtc_state->event = NULL;
	}
}

static void t7_crtc_atomic_flush(struct drm_crtc *crtc,
				 struct drm_atomic_commit *state)
{
	struct meson_t7_drm *t7 = to_t7(crtc->dev);
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_pending_vblank_event *event = crtc_state->event;
	unsigned int i;

	crtc_state->event = NULL;

	spin_lock_irq(&crtc->dev->event_lock);
	for (i = 0; i < T7_NUM_OSD; i++)
		if (t7->osd_staged & BIT(i))
			t7->osd_pend[i] = t7->osd_next[i];
	t7->osd_dirty |= t7->osd_staged;
	t7->osd_staged = 0;

	if (!crtc_state->active || drm_crtc_vblank_get(crtc)) {
		t7_osd_apply(t7, false);
		if (event)
			drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irq(&crtc->dev->event_lock);
		return;
	}

	if (t7->vbl_held)
		drm_crtc_vblank_put(crtc);
	t7->vbl_held = true;

	/*
	 * A legacy cursor update does not wait for the previous flip, so an
	 * older event can still be pending here. Its frame is replaced by
	 * this one, so complete it now.
	 */
	if (event) {
		if (t7->event)
			drm_crtc_send_vblank_event(crtc, t7->event);
		t7->event = event;
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

static enum drm_mode_status t7_crtc_mode_valid(struct drm_crtc *crtc,
					       const struct drm_display_mode *m)
{
	if (m->flags & DRM_MODE_FLAG_INTERLACE)
		return MODE_NO_INTERLACE;
	if (m->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	if (m->flags & DRM_MODE_FLAG_DBLCLK)
		return MODE_BAD;
	/* t7_encp_set_timing() needs these minimum front porches. */
	if (m->hsync_start - m->hdisplay < 6)
		return MODE_HBLANK_NARROW;
	if (m->vsync_start - m->vdisplay < 1)
		return MODE_VBLANK_NARROW;

	return MODE_OK;
}

static const struct drm_crtc_helper_funcs t7_crtc_helper_funcs = {
	.mode_valid = t7_crtc_mode_valid,
	.atomic_enable = t7_crtc_atomic_enable,
	.atomic_disable = t7_crtc_atomic_disable,
	.atomic_flush = t7_crtc_atomic_flush,
};

static int t7_enable_vblank(struct drm_crtc *crtc)
{
	struct meson_t7_drm *t7 = to_t7(crtc->dev);

	t7_vpu_write(t7, VENC_INTCTRL, VENC_INTCTRL_ENCP_VSYNC_EN);
	return 0;
}

static void t7_disable_vblank(struct drm_crtc *crtc)
{
	struct meson_t7_drm *t7 = to_t7(crtc->dev);

	t7_vpu_write(t7, VENC_INTCTRL, 0);
}

static const struct drm_crtc_funcs t7_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = t7_enable_vblank,
	.disable_vblank = t7_disable_vblank,
};

static irqreturn_t t7_vsync_irq(int irq, void *arg)
{
	struct meson_t7_drm *t7 = arg;
	struct drm_crtc *crtc = &t7->crtc;
	struct drm_pending_vblank_event *event = NULL;
	bool put = false;
	u32 line;

	spin_lock(&t7->drm.event_lock);
	/*
	 * A late interrupt leaves the planes for the next frame: see
	 * vsync_limit. A plane is switched on in two frames, fetch first and
	 * blend next, or its first frame shows garbage.
	 */
	line = (t7_vpu_read(t7, VPU_VENCP_STAT) >> 16) & 0x1fff;
	if (t7->osd_dirty && line <= t7->vsync_limit)
		t7_osd_apply(t7, true);
	if (!t7->osd_dirty) {
		event = t7->event;
		t7->event = NULL;
		put = t7->vbl_held;
		t7->vbl_held = false;
	}
	spin_unlock(&t7->drm.event_lock);

	drm_crtc_handle_vblank(crtc);

	if (event || put) {
		spin_lock(&t7->drm.event_lock);
		if (event)
			drm_crtc_send_vblank_event(crtc, event);
		if (put)
			drm_crtc_vblank_put(crtc);
		spin_unlock(&t7->drm.event_lock);
	}

	return IRQ_HANDLED;
}

static int t7_connector_get_modes(struct drm_connector *connector)
{
	return drm_edid_connector_add_modes(connector);
}

static int t7_connector_detect_ctx(struct drm_connector *connector,
				   struct drm_modeset_acquire_ctx *ctx,
				   bool force)
{
	struct meson_t7_drm *t7 = to_t7(connector->dev);
	enum drm_connector_status status;
	int ret, idx;

	if (!drm_dev_enter(&t7->drm, &idx))
		return connector_status_disconnected;

	status = meson_t7_hdmi_hpd(t7) ? connector_status_connected :
					 connector_status_disconnected;
	drm_dev_exit(idx);

	/*
	 * Always run the hotplug helper: a monitor can be replaced within
	 * the debounce time, with no visible status change.
	 */
	ret = drm_atomic_helper_connector_hdmi_hotplug(connector, ctx, status);
	return ret == -EDEADLK ? ret : status;
}

static const struct drm_edid *t7_connector_read_edid(struct drm_connector *connector)
{
	return meson_t7_hdmi_read_edid(to_t7(connector->dev), connector);
}

static enum drm_mode_status
t7_connector_tmds_char_rate_valid(const struct drm_connector *connector,
				  const struct drm_display_mode *mode,
				  unsigned long long tmds_rate)
{
	return meson_t7_hdmi_clock_valid(to_t7(connector->dev), tmds_rate);
}

static int t7_write_infoframe(struct drm_connector *connector, u8 bank,
			      const u8 *buffer, size_t len)
{
	if (len > 31)
		return -EINVAL;

	meson_t7_hdmi_write_infoframe(to_t7(connector->dev), bank, buffer, len);
	return 0;
}

static int t7_clear_infoframe(struct drm_connector *connector, u8 bank)
{
	meson_t7_hdmi_clear_infoframe(to_t7(connector->dev), bank);
	return 0;
}

static int t7_avi_write(struct drm_connector *connector, const u8 *buffer,
			size_t len)
{
	return t7_write_infoframe(connector, T7_INFOFRAME_BANK_AVI, buffer, len);
}

static int t7_avi_clear(struct drm_connector *connector)
{
	return t7_clear_infoframe(connector, T7_INFOFRAME_BANK_AVI);
}

static int t7_vendor_write(struct drm_connector *connector, const u8 *buffer,
			   size_t len)
{
	return t7_write_infoframe(connector, T7_INFOFRAME_BANK_VENDOR, buffer, len);
}

static int t7_vendor_clear(struct drm_connector *connector)
{
	return t7_clear_infoframe(connector, T7_INFOFRAME_BANK_VENDOR);
}

static int t7_spd_write(struct drm_connector *connector, const u8 *buffer,
			size_t len)
{
	return t7_write_infoframe(connector, T7_INFOFRAME_BANK_SPD, buffer, len);
}

static int t7_spd_clear(struct drm_connector *connector)
{
	return t7_clear_infoframe(connector, T7_INFOFRAME_BANK_SPD);
}

static const struct drm_connector_hdmi_funcs t7_connector_hdmi_funcs = {
	.vendor = "Amlogic",
	.product = "T7",
	.supported_hdmi_ver = HDMI_VERSION_1_4,
	.supported_formats = BIT(DRM_OUTPUT_COLOR_FORMAT_RGB444),
	.max_bpc = 8,
	.tmds_char_rate_valid = t7_connector_tmds_char_rate_valid,
	.read_edid = t7_connector_read_edid,
	.avi = {
		.clear_infoframe = t7_avi_clear,
		.write_infoframe = t7_avi_write,
	},
	.hdmi = {
		.clear_infoframe = t7_vendor_clear,
		.write_infoframe = t7_vendor_write,
	},
	.spd = {
		.clear_infoframe = t7_spd_clear,
		.write_infoframe = t7_spd_write,
	},
};

static const struct drm_connector_helper_funcs t7_connector_helper_funcs = {
	.detect_ctx = t7_connector_detect_ctx,
	.force_ctx = drm_atomic_helper_connector_hdmi_force_ctx,
	.get_modes = t7_connector_get_modes,
	.atomic_check = drm_atomic_helper_connector_hdmi_check,
	.mode_valid = drm_hdmi_connector_mode_valid,
};

static struct drm_connector_state *
t7_connector_create_state(struct drm_connector *connector)
{
	struct drm_connector_state *conn_state;

	conn_state = drm_atomic_helper_connector_create_state(connector);
	if (IS_ERR(conn_state))
		return conn_state;

	__drm_atomic_helper_connector_hdmi_state_init(conn_state, connector);
	return conn_state;
}

static const struct drm_connector_funcs t7_connector_funcs = {
	.debugfs_init = drm_hdmi_connector_debugfs_init,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_create_state = t7_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs t7_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/*
 * As drm_atomic_helper_commit_tail_rpm(): the CRTC, and with it the vsync
 * interrupt, is on before the planes are committed. The plane registers
 * are written by the vsync handler, which sends the event when they are
 * on the screen, so wait for flip_done rather than for one more vblank.
 */
static void t7_atomic_commit_tail(struct drm_atomic_commit *state)
{
	struct drm_device *dev = state->dev;

	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_modeset_enables(dev, state);
	drm_atomic_helper_commit_planes(dev, state,
					DRM_PLANE_COMMIT_ACTIVE_ONLY);
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_wait_for_flip_done(dev, state);
	drm_atomic_helper_cleanup_planes(dev, state);
}

static const struct drm_mode_config_helper_funcs t7_mode_config_helpers = {
	.atomic_commit_tail = t7_atomic_commit_tail,
};

DEFINE_DRM_GEM_DMA_FOPS(t7_fops);

static const struct drm_driver t7_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &t7_fops,
	DRM_GEM_DMA_DRIVER_OPS_WITH_DUMB_CREATE(drm_gem_dma_dumb_create),
	DRM_FBDEV_DMA_DRIVER_OPS,
	/* Same name as meson-drm: Mesa pairs "meson" with the Mali GPU. */
	.name = "meson",
	.desc = "Amlogic T7 VPU",
	.major = 1,
	.minor = 0,
};

static struct drm_plane *t7_plane_create(struct meson_t7_drm *t7,
					 const struct t7_osd *osd,
					 enum drm_plane_type type,
					 unsigned int blend_modes)
{
	struct t7_plane *plane;
	int ret;

	plane = drmm_universal_plane_alloc(&t7->drm, struct t7_plane, base, 1,
					   &t7_plane_funcs, t7_formats,
					   ARRAY_SIZE(t7_formats), NULL, type,
					   osd->id ? "osd2" : "osd1");
	if (IS_ERR(plane))
		return ERR_CAST(plane);

	plane->osd = osd;
	drm_plane_helper_add(&plane->base, &t7_plane_helper_funcs);
	ret = drm_plane_create_blend_mode_property(&plane->base, blend_modes);
	if (ret)
		return ERR_PTR(ret);

	return &plane->base;
}

static int t7_kms_init(struct meson_t7_drm *t7)
{
	struct drm_device *drm = &t7->drm;
	struct drm_plane *primary, *cursor;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	drm->mode_config.min_width = 64;
	drm->mode_config.min_height = 64;
	drm->mode_config.max_width = 4096;
	drm->mode_config.max_height = 4096;
	drm->mode_config.cursor_width = T7_CURSOR_SIZE;
	drm->mode_config.cursor_height = T7_CURSOR_SIZE;
	drm->mode_config.funcs = &t7_mode_config_funcs;
	drm->mode_config.helper_private = &t7_mode_config_helpers;

	primary = t7_plane_create(t7, &t7_osd1, DRM_PLANE_TYPE_PRIMARY,
				  BIT(DRM_MODE_BLEND_PIXEL_NONE) |
				  BIT(DRM_MODE_BLEND_PREMULTI));
	if (IS_ERR(primary))
		return PTR_ERR(primary);

	cursor = t7_plane_create(t7, &t7_osd2, DRM_PLANE_TYPE_CURSOR,
				 BIT(DRM_MODE_BLEND_PIXEL_NONE) |
				 BIT(DRM_MODE_BLEND_PREMULTI) |
				 BIT(DRM_MODE_BLEND_COVERAGE));
	if (IS_ERR(cursor))
		return PTR_ERR(cursor);

	ret = drmm_crtc_init_with_planes(drm, &t7->crtc, primary, cursor,
					 &t7_crtc_funcs, "venc0");
	if (ret)
		return ret;
	drm_crtc_helper_add(&t7->crtc, &t7_crtc_helper_funcs);

	ret = drmm_encoder_init(drm, &t7->encoder, NULL,
				DRM_MODE_ENCODER_TMDS, "hdmitx");
	if (ret)
		return ret;
	t7->encoder.possible_crtcs = drm_crtc_mask(&t7->crtc);

	drm_connector_helper_add(&t7->connector, &t7_connector_helper_funcs);
	ret = drmm_connector_hdmi_init(drm, &t7->connector, &t7_connector_funcs,
				       &t7_connector_hdmi_funcs,
				       DRM_MODE_CONNECTOR_HDMIA, NULL);
	if (ret)
		return ret;

	ret = drm_connector_attach_broadcast_rgb_property(&t7->connector);
	if (ret)
		return ret;
	t7->connector.polled = DRM_CONNECTOR_POLL_HPD;

	ret = drm_connector_attach_encoder(&t7->connector, &t7->encoder);
	if (ret)
		return ret;

	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;

	return drm_mode_config_create_initial_state(drm);
}

static void t7_hpd_work(struct work_struct *work)
{
	struct meson_t7_drm *t7 = container_of(to_delayed_work(work),
					       struct meson_t7_drm, hpd_work);
	int idx;

	if (!drm_dev_enter(&t7->drm, &idx))
		return;

	drm_connector_helper_hpd_irq_event(&t7->connector);
	drm_dev_exit(idx);
}

static irqreturn_t t7_hpd_irq(int irq, void *arg)
{
	struct meson_t7_drm *t7 = arg;

	if (!meson_t7_hdmi_hpd_irq_status(t7))
		return IRQ_NONE;

	/*
	 * HDMITX_TOP_HPD_FILTER removes glitches of a few microseconds only.
	 * The HPD line can toggle for a few hundred milliseconds while a
	 * plug is inserted, so read the EDID when it is stable.
	 */
	mod_delayed_work(system_dfl_wq, &t7->hpd_work, msecs_to_jiffies(500));
	return IRQ_HANDLED;
}

static const char * const t7_clks[] = {
	"vpu_intr", "hdmitx_apb", "vpu", "vapb",
	"hdmitx_sys", "hdmitx_prif", "hdmitx_200m",
};

static void t7_hw_init(struct meson_t7_drm *t7)
{
	t7_vpp_init(t7);
	meson_t7_hdmi_init(t7);
}

static int t7_hdmitx_regs_init(struct platform_device *pdev,
			       struct meson_t7_drm *t7)
{
	struct device *dev = &pdev->dev;
	void __iomem *top, *cor;
	struct device_node *np;

	np = of_parse_phandle(dev->of_node, "amlogic,secure-monitor", 0);
	if (!np)
		return dev_err_probe(dev, -ENODEV, "no secure monitor\n");

	t7->sm = meson_sm_get(np);
	of_node_put(np);
	if (!t7->sm)
		return -EPROBE_DEFER;

	top = devm_platform_ioremap_resource_byname(pdev, "hdmitx_top");
	if (IS_ERR(top))
		return PTR_ERR(top);

	cor = devm_platform_ioremap_resource_byname(pdev, "hdmitx_cor");
	if (IS_ERR(cor))
		return PTR_ERR(cor);

	return meson_t7_hdmi_regmaps_init(t7, top, cor);
}

static void t7_rpm_put(void *data)
{
	pm_runtime_put_sync(data);
}

static const char * const t7_pd_names[] = { "vpu", "vi_clk1", "vi_clk2" };

static int t7_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dev_pm_domain_attach_data pd_data = {
		.pd_names = t7_pd_names,
		.num_pd_names = ARRAY_SIZE(t7_pd_names),
		.pd_flags = PD_FLAG_DEV_LINK_ON,
	};
	struct dev_pm_domain_list *pd_list;
	struct clk *clk;
	struct meson_t7_drm *t7;
	unsigned int i;
	int ret;

	t7 = devm_drm_dev_alloc(dev, &t7_drm_driver, struct meson_t7_drm, drm);
	if (IS_ERR(t7))
		return PTR_ERR(t7);
	t7->dev = dev;
	platform_set_drvdata(pdev, t7);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(36));
	if (ret)
		return dev_err_probe(dev, ret, "DMA mask\n");

	ret = drmm_mutex_init(&t7->drm, &t7->tx_lock);
	if (ret)
		return ret;

	t7->vpu = devm_platform_ioremap_resource_byname(pdev, "vpu");
	if (IS_ERR(t7->vpu))
		return PTR_ERR(t7->vpu);

	t7->phy = devm_phy_get(dev, NULL);
	if (IS_ERR(t7->phy))
		return dev_err_probe(dev, PTR_ERR(t7->phy), "HDMI PHY\n");

	t7->sysctrl = syscon_regmap_lookup_by_phandle(dev->of_node,
						      "amlogic,sysctrl");
	if (IS_ERR(t7->sysctrl))
		return dev_err_probe(dev, PTR_ERR(t7->sysctrl),
				     "system controller\n");

	ret = t7_hdmitx_regs_init(pdev, t7);
	if (ret)
		return ret;

	t7->vsync_irq = platform_get_irq_byname(pdev, "vsync");
	if (t7->vsync_irq < 0)
		return t7->vsync_irq;

	t7->hpd_irq = platform_get_irq_byname(pdev, "hpd");
	if (t7->hpd_irq < 0)
		return t7->hpd_irq;

	ret = devm_pm_domain_attach_list(dev, &pd_data, &pd_list);
	if (ret < 0)
		return dev_err_probe(dev, ret, "power domains\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	/*
	 * The VPU and HDMI TX state is not saved, so the power domains stay
	 * on while the driver is bound. Runtime PM only powers them on
	 * through the device links of PD_FLAG_DEV_LINK_ON.
	 */
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, t7_rpm_put, dev);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(t7_clks); i++) {
		clk = devm_clk_get_enabled(dev, t7_clks[i]);
		if (IS_ERR(clk))
			return dev_err_probe(dev, PTR_ERR(clk), "clock %s\n", t7_clks[i]);
	}

	t7->hdmi_pll = devm_clk_get(dev, "hdmi_pll");
	if (IS_ERR(t7->hdmi_pll))
		return dev_err_probe(dev, PTR_ERR(t7->hdmi_pll), "HDMI PLL\n");

	t7->vclk = devm_clk_get(dev, "vclk");
	if (IS_ERR(t7->vclk))
		return dev_err_probe(dev, PTR_ERR(t7->vclk), "video clock\n");

	t7->vid_clks[0].id = "cts_encp";
	t7->vid_clks[1].id = "cts_encl";
	t7->vid_clks[2].id = "hdmi_tx";
	t7->vid_clks[3].id = "hdmi_tx_fe";
	t7->vid_clks[4].id = "hdmi_tx_pnx";
	ret = devm_clk_bulk_get(dev, T7_NUM_VID_CLKS, t7->vid_clks);
	if (ret)
		return dev_err_probe(dev, ret, "video clocks\n");

	t7_hw_init(t7);

	ret = t7_kms_init(t7);
	if (ret)
		return ret;

	ret = devm_request_irq(dev, t7->vsync_irq, t7_vsync_irq, 0,
			       "meson-t7-vsync", t7);
	if (ret)
		return ret;

	drmm_kms_helper_poll_init(&t7->drm);

	ret = devm_delayed_work_autocancel(dev, &t7->hpd_work, t7_hpd_work);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, t7->hpd_irq, NULL, t7_hpd_irq,
					IRQF_ONESHOT, "meson-t7-hpd", t7);
	if (ret)
		return ret;

	ret = drm_dev_register(&t7->drm, 0);
	if (ret)
		return ret;

	drm_client_setup(&t7->drm, NULL);
	return 0;
}

static void t7_remove(struct platform_device *pdev)
{
	struct meson_t7_drm *t7 = platform_get_drvdata(pdev);

	drm_dev_unplug(&t7->drm);
	drm_atomic_helper_shutdown(&t7->drm);
}

static void t7_shutdown(struct platform_device *pdev)
{
	struct meson_t7_drm *t7 = platform_get_drvdata(pdev);

	drm_atomic_helper_shutdown(&t7->drm);
}

static int t7_pm_suspend(struct device *dev)
{
	struct meson_t7_drm *t7 = dev_get_drvdata(dev);
	int ret;

	disable_irq(t7->hpd_irq);
	cancel_delayed_work_sync(&t7->hpd_work);

	ret = drm_mode_config_helper_suspend(&t7->drm);
	if (ret)
		enable_irq(t7->hpd_irq);

	return ret;
}

static int t7_pm_resume(struct device *dev)
{
	struct meson_t7_drm *t7 = dev_get_drvdata(dev);
	int ret;

	/* The VPU and HDMI TX lose their state in system suspend. */
	t7_hw_init(t7);
	enable_irq(t7->hpd_irq);

	ret = drm_mode_config_helper_resume(&t7->drm);

	/* A monitor can be changed while the system sleeps. */
	mod_delayed_work(system_dfl_wq, &t7->hpd_work, 0);

	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(t7_pm_ops, t7_pm_suspend, t7_pm_resume);

static const struct of_device_id t7_of_match[] = {
	{ .compatible = "amlogic,t7-vpu-hdmi" },
	{ }
};
MODULE_DEVICE_TABLE(of, t7_of_match);

static struct platform_driver t7_platform_driver = {
	.probe = t7_probe,
	.remove = t7_remove,
	.shutdown = t7_shutdown,
	.driver = {
		.name = "meson-t7-drm",
		.of_match_table = t7_of_match,
		.pm = pm_sleep_ptr(&t7_pm_ops),
	},
};
module_platform_driver(t7_platform_driver);

MODULE_AUTHOR("Lucas Tanure <tanure@linux.com>");
MODULE_DESCRIPTION("Amlogic T7 VPU and HDMI TX DRM driver");
MODULE_LICENSE("GPL");
