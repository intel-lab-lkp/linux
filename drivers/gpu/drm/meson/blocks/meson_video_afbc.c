// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/array_size.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_framebuffer.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>

#include "meson_block_common.h"

static int meson_vd_afbc_init(struct meson_vpu_block *block,
			       struct meson_vpu_pipeline *pipe)
{
	/* No software resources need to be allocated for this decoder. */
	return 0;
}

static void meson_vd_afbc_enable(struct meson_vpu_block *block,
				 struct meson_vpu_pipeline_state *pipe_st)
{
	/* setup_block programs the decoder enable and frame configuration. */
}

static void meson_vd_afbc_disable(struct meson_vpu_block *block,
				  struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel = pipe_st->pipeline->rdma_handle;

	meson_rdma_write_register(channel, AFBC_ENABLE, 0);
}

static void meson_vd_afbc_setup(struct meson_vpu_block *block,
				struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *rdma_channel;
	struct drm_framebuffer *fb;
	struct drm_gem_dma_object *gem;
	bool vd_afbc = false;
	u32 vd_afbc_mode, vd_afbc_en, vd_afbc_conv_ctrl, vd_afbc_dec_def_color;
	u32 vd_afbc_vd_cfmt_ctrl;
	u32 vd_afbc_head_addr, vd_afbc_body_addr;
	u32 vd_addr, vd_stride, vd_height;
	struct meson_vpu_plane_info *info = &pipe_st->plane_info[1];

	rdma_channel = pipe_st->pipeline->rdma_handle;

	fb = info->fb;

	if ((fb->modifier & DRM_FORMAT_MOD_AMLOGIC_FBC(0, 0)) ==
			    DRM_FORMAT_MOD_AMLOGIC_FBC(0, 0)) {
		vd_afbc = true;

		vd_afbc_mode = AFBC_MIF_URGENT(3) |
					  AFBC_HOLD_LINE_NUM(8) |
					  AFBC_BURST_LEN(2);

		if (fb->modifier & DRM_FORMAT_MOD_AMLOGIC_FBC(0,
						AMLOGIC_FBC_OPTION_MEM_SAVING))
			vd_afbc_mode |= AFBC_BLK_MEM_MODE;

		if ((fb->modifier & __fourcc_mod_amlogic_layout_mask) ==
				AMLOGIC_FBC_LAYOUT_SCATTER)
			vd_afbc_mode |= AFBC_SCATTER_MODE;

		vd_afbc_en = 0x1600 | AFBC_DEC_ENABLE;

		vd_afbc_conv_ctrl = AFBC_CONV_LBUF_LEN(256);

		vd_afbc_dec_def_color = AFBC_DEF_COLOR_Y(1023);

		/* 420: horizontal / 2, vertical / 4 */
		vd_afbc_vd_cfmt_ctrl = AFBC_HORZ_RPT_PIXEL0 |
						  AFBC_HORZ_Y_C_RATIO(1) |
						  AFBC_HORZ_FMT_EN |
						  AFBC_VERT_RPT_LINE0 |
						  AFBC_VERT_INITIAL_PHASE(12) |
						  AFBC_VERT_PHASE_STEP(8) |
						  AFBC_VERT_FMT_EN;

		switch (fb->format->format) {
		/* AFBC Only formats */
		case DRM_FORMAT_YUV420_10BIT:
			vd_afbc_mode |=
				AFBC_COMPBITS_YUV(AFBC_COMPBITS_10BIT);
			vd_afbc_dec_def_color |=
					AFBC_DEF_COLOR_U(512) |
					AFBC_DEF_COLOR_V(512);
			break;
		case DRM_FORMAT_YUV420_8BIT:
			vd_afbc_dec_def_color |=
					AFBC_DEF_COLOR_U(128) |
					AFBC_DEF_COLOR_V(128);
			break;
		}
	}

	if (vd_afbc) {
		gem = drm_fb_dma_get_gem_obj(fb, 0);
		vd_addr = gem->dma_addr + fb->offsets[0];
		vd_stride = fb->pitches[0];
		vd_height =
			drm_format_info_plane_height(fb->format,
						     fb->height, 0);
		if (vd_afbc_mode & AFBC_SCATTER_MODE) {
			/*
			 * In Scatter mode, the header contains the physical
			 * body content layout, thus the body content
			 * size isn't needed.
			 */
			vd_afbc_head_addr = vd_addr >> 4;
			vd_afbc_body_addr = 0;
		} else {
			/* Default mode is 4k per superblock */
			unsigned long block_size = 4096;
			unsigned long body_size;

			/* 8bit mem saving mode is 3072bytes per superblock */
			if (vd_afbc_mode & AFBC_BLK_MEM_MODE)
				block_size = 3072;

			body_size = (ALIGN(vd_stride, 64) / 64) *
				    (ALIGN(vd_height, 32) / 32) *
				    block_size;

			vd_afbc_body_addr = vd_addr >> 4;
			/* Header is after body content */
			vd_afbc_head_addr = (vd_addr + body_size) >> 4;
		}
	}

	if (vd_afbc) {
		meson_rdma_write_register(rdma_channel, AFBC_ENABLE,
					  vd_afbc_en);
		if (block->variant->caps & BIT(CAP_VPP_BLEND_G12A))
			meson_rdma_write_register(rdma_channel,
						  VD1_AFBCD0_MISC_CTRL,
						  VD1_AXI_SEL_AFBC |
						  AFBC_VD1_SEL);
		if (block->variant->caps & BIT(CAP_VPP_BLEND_GXBB))
			meson_rdma_write_register_bits(rdma_channel,
						       VIU_CTRL0_AFBC_TO_VD1,
						       VIU_CTRL0_AFBC_TO_VD1,
						       VIU_MISC_CTRL0);
	} else {
		meson_rdma_write_register(rdma_channel, AFBC_ENABLE, 0);
		if (block->variant->caps & BIT(CAP_VPP_BLEND_G12A))
			meson_rdma_write_register(rdma_channel,
						  VD1_AFBCD0_MISC_CTRL, 0);
		if (block->variant->caps & BIT(CAP_VPP_BLEND_GXBB))
			meson_rdma_write_register_bits(rdma_channel,
						       VIU_CTRL0_AFBC_TO_VD1,
						       0, VIU_MISC_CTRL0);
		return;
	}

	meson_rdma_write_register(rdma_channel, AFBC_HEAD_BADDR,
				  vd_afbc_head_addr);
	meson_rdma_write_register(rdma_channel, AFBC_BODY_BADDR,
				  vd_afbc_body_addr);
	meson_rdma_write_register(rdma_channel, AFBC_MODE, vd_afbc_mode);
	meson_rdma_write_register(rdma_channel, AFBC_DEC_DEF_COLOR,
				  vd_afbc_dec_def_color);
	meson_rdma_write_register(rdma_channel, AFBC_CONV_CTRL,
				  vd_afbc_conv_ctrl);
	meson_rdma_write_register(rdma_channel, AFBC_VD_CFMT_CTRL,
				  vd_afbc_vd_cfmt_ctrl);
}

/* vd scaler operation for g12a/g12b/sm1 */
const struct meson_vpu_block_ops meson_vd_afbc_ops = {
	.init_block = meson_vd_afbc_init,
	.enable_block = meson_vd_afbc_enable,
	.disable_block = meson_vd_afbc_disable,
	.setup_block = meson_vd_afbc_setup,
};
