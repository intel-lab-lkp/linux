// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/array_size.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_framebuffer.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>

#include "meson_block_common.h"

static int meson_gxm_afbcd_pixel_fmt(u64 modifier, uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return OSD1_AFBCD_RGB32;
	/* TOFIX support mode formats */
	default:
		DRM_DEBUG("unsupported afbc format[%08x]\n", format);
		return -EINVAL;
	}
}

static void gxm_osd_afbc_init(struct meson_vpu_block *block,
			      struct meson_vpu_pipeline *pipe)
{
	meson_rdma_write_register(pipe->rdma_handle, OSD1_AFBCD_ENABLE, 0);
}

static void gxm_osd_afbc_enable(struct meson_vpu_block *block,
				struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel;
	struct meson_vpu_plane_info *plane_info = &pipe_st->plane_info[0];
	struct drm_framebuffer *fb = plane_info->fb;

	if (!plane_info->enable || !fb ||
	    !(fb->modifier & DRM_FORMAT_MOD_ARM_AFBC(MESON_MOD_AFBC_VALID_BITS)))
		return;

	channel = pipe_st->pipeline->rdma_handle;

	meson_rdma_write_register(channel, OSD1_AFBCD_ENABLE,
				  FIELD_PREP(OSD1_AFBCD_ID_FIFO_THRD, 0x40) |
				  OSD1_AFBCD_DEC_ENABLE);
}

static void gxm_osd_afbc_disable(struct meson_vpu_block *block,
				 struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel;

	channel = pipe_st->pipeline->rdma_handle;

	/* disable_osd1_afbc start */
	/* Disable AFBCD path for OSD1 */
	meson_rdma_write_register(channel, OSD1_AFBCD_ENABLE, 0);
}

static void gxm_osd_afbc_setup(struct meson_vpu_block *block,
			       struct meson_vpu_pipeline_state *pipe_st)
{
	u32 conv_lbuf_len, mode;
	struct meson_rdma_channel *channel;
	struct meson_vpu_plane_info *plane_info = &pipe_st->plane_info[0];
	struct drm_framebuffer *fb = plane_info->fb;

	if (!(fb->modifier & DRM_FORMAT_MOD_ARM_AFBC(MESON_MOD_AFBC_VALID_BITS))
	    || !plane_info->enable)
		return;

	mode = FIELD_PREP(OSD1_AFBCD_MIF_URGENT, 3) |
		   FIELD_PREP(OSD1_AFBCD_HOLD_LINE_NUM, 4) |
		   FIELD_PREP(OSD1_AFBCD_RGBA_EXCHAN_CTRL, 0x34) |
		   meson_gxm_afbcd_pixel_fmt(fb->modifier,
					     fb->format->format);
	if (fb->modifier & AFBC_FORMAT_MOD_SPARSE)
		mode |= OSD1_AFBCD_HREG_HALF_BLOCK;

	if (fb->modifier & AFBC_FORMAT_MOD_SPLIT)
		mode |= OSD1_AFBCD_HREG_BLOCK_SPLIT;

	channel = pipe_st->pipeline->rdma_handle;

	/* Enable Mali AFBC Unpack */
	meson_rdma_write_register(channel, OSD1_AFBCD_MODE, mode);
	meson_rdma_write_register(channel, OSD1_AFBCD_SIZE_IN,
				FIELD_PREP(OSD1_AFBCD_HREG_VSIZE_IN,
				  fb->width) |
				FIELD_PREP(OSD1_AFBCD_HREG_HSIZE_IN,
				  fb->height));
	meson_rdma_write_register(channel,
				  OSD1_AFBCD_HDR_PTR,
				  plane_info->phy_addr >> 4);
	meson_rdma_write_register(channel,
				  OSD1_AFBCD_FRAME_PTR,
				  plane_info->phy_addr >> 4);
	meson_rdma_write_register(channel,
				  OSD1_AFBCD_CHROMA_PTR,
				  (0xe4 << 24) | (plane_info->phy_addr & 0xffffff));
	if (fb->width <= 128)
		conv_lbuf_len = 32;
	else if (fb->width <= 256)
		conv_lbuf_len = 64;
	else if (fb->width <= 512)
		conv_lbuf_len = 128;
	else if (fb->width <= 1024)
		conv_lbuf_len = 256;
	else if (fb->width <= 2048)
		conv_lbuf_len = 512;
	else
		conv_lbuf_len = 1024;
	meson_rdma_write_register(channel,
				  OSD1_AFBCD_CONV_CTRL,
				  conv_lbuf_len);
	meson_rdma_write_register(channel,
				  OSD1_AFBCD_PIXEL_HSCOPE,
				  FIELD_PREP(OSD1_AFBCD_DEC_PIXEL_BGN_H, 0) |
				  FIELD_PREP(OSD1_AFBCD_DEC_PIXEL_END_H,
				  fb->width - 1));
	meson_rdma_write_register(channel,
				  OSD1_AFBCD_PIXEL_VSCOPE,
				  FIELD_PREP(OSD1_AFBCD_DEC_PIXEL_BGN_V, 0) |
				  FIELD_PREP(OSD1_AFBCD_DEC_PIXEL_END_V,
				  fb->height - 1));
}

/* osd afbc operation for g12a/g12b/sm1 */
static int meson_g12a_afbcd_pixel_fmt(u64 modifier, uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
		/* YTR is forbidden for non XBGR formats */
		if (modifier & AFBC_FORMAT_MOD_YTR)
			return -EINVAL;
		fallthrough;
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return MAFBC_FMT_RGBA8888;
	case DRM_FORMAT_RGB888:
		/* YTR is forbidden for non XBGR formats */
		if (modifier & AFBC_FORMAT_MOD_YTR)
			return -EINVAL;
		return MAFBC_FMT_RGB888;
	case DRM_FORMAT_RGB565:
		/* YTR is forbidden for non XBGR formats */
		if (modifier & AFBC_FORMAT_MOD_YTR)
			return -EINVAL;
		return MAFBC_FMT_RGB565;
	/* TOFIX support mode formats */
	default:
		DRM_DEBUG("unsupported afbc format[%08x]\n", format);
		return -EINVAL;
	}
}

static int meson_g12a_afbcd_bpp(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return 32;
	case DRM_FORMAT_RGB888:
		return 24;
	case DRM_FORMAT_RGB565:
		return 16;
	/* TOFIX support mode formats */
	default:
		DRM_ERROR("unsupported afbc format[%08x]\n", format);
		return 0;
	}
}

static void g12a_osd_afbc_init(struct meson_vpu_block *block,
			       struct meson_vpu_pipeline *pipe)
{
	struct meson_rdma_channel *rdma_channel;

	rdma_channel = pipe->rdma_handle;

	meson_rdma_write_register_bits(rdma_channel,
				       MALI_AFBCD_MANUAL_RESET,
				       MALI_AFBCD_MANUAL_RESET,
				       MALI_AFBCD_TOP_CTRL);

	meson_rdma_write_register_bits(rdma_channel,
				       OSD_PATH_OSD_AXI_SEL_OSD1_AFBCD, 0,
				       OSD_PATH_MISC_CTRL);
	meson_rdma_write_register_bits(rdma_channel, VIU_OSD1_MALI_UNPACK_EN, 0,
				       VIU_OSD1_MALI_UNPACK_CTRL);
	meson_rdma_write_register(rdma_channel, VIU_SW_RESET,
				  VIU_SW_RESET_G12A_AFBC_ARB |
				  VIU_SW_RESET_G12A_OSD1_AFBCD);
	meson_rdma_write_register(rdma_channel, VIU_SW_RESET, 0);
	meson_rdma_write_register(rdma_channel, VPU_MAFBC_SURFACE_CFG, 0);
}

static void g12a_osd_afbc_enable(struct meson_vpu_block *block,
				 struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *rdma_channel;
	struct drm_framebuffer *fb = pipe_st->plane_info[0].fb;

	if (!(fb->modifier & DRM_FORMAT_MOD_ARM_AFBC(MESON_MOD_AFBC_VALID_BITS))
	    || !pipe_st->plane_info->enable)
		return;

	rdma_channel = pipe_st->pipeline->rdma_handle;

	meson_rdma_write_register(rdma_channel, VPU_MAFBC_IRQ_MASK,
				  VPU_MAFBC_IRQ_SURFACES_COMPLETED |
				  VPU_MAFBC_IRQ_CONFIGURATION_SWAPPED |
				  VPU_MAFBC_IRQ_DECODE_ERROR |
				  VPU_MAFBC_IRQ_DETILING_ERROR);

	meson_rdma_write_register(rdma_channel, VPU_MAFBC_SURFACE_CFG,
				  VPU_MAFBC_S0_ENABLE);

	meson_rdma_write_register(rdma_channel, VPU_MAFBC_COMMAND,
				  VPU_MAFBC_DIRECT_SWAP);
}

static void g12a_osd_afbc_disable(struct meson_vpu_block *block,
				  struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *rdma_channel;

	rdma_channel = pipe_st->pipeline->rdma_handle;

	/* disable_osd1_afbc start */
	/* Disable AFBCD path for OSD1 */
	meson_rdma_write_register_bits(rdma_channel,
				       OSD_PATH_OSD_AXI_SEL_OSD1_AFBCD, 0,
				       OSD_PATH_MISC_CTRL);

	/* Disable AFBCD unpack */
	meson_rdma_write_register_bits(rdma_channel, VIU_OSD1_MALI_UNPACK_EN, 0,
				       VIU_OSD1_MALI_UNPACK_CTRL);
	/* disable_osd1_afbc end */
	meson_rdma_write_register_bits(rdma_channel, VPU_MAFBC_S0_ENABLE, 0,
				       VPU_MAFBC_SURFACE_CFG);
}

static void g12a_osd_afbc_setup(struct meson_vpu_block *block,
				struct meson_vpu_pipeline_state *pipe_st)
{
	int format;
	u32 afbc_order = OSD1_MALI_ORDER_ARGB;
	struct meson_vpu_plane_info *plane_info = &pipe_st->plane_info[0];
	struct drm_framebuffer *fb = plane_info->fb;
	struct meson_rdma_channel *rdma_channel = pipe_st->pipeline->rdma_handle;

	if (!(fb->modifier & DRM_FORMAT_MOD_ARM_AFBC(MESON_MOD_AFBC_VALID_BITS))
	    || !plane_info->enable) {
		meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_SURFACE_CFG, 0x0);
		return;
	}

	format = meson_g12a_afbcd_pixel_fmt(fb->modifier, fb->format->format);

	/* Enable Mali AFBC Unpack */
	meson_rdma_write_register_bits(rdma_channel, VIU_OSD1_MALI_UNPACK_EN,
				       VIU_OSD1_MALI_UNPACK_EN,
				       VIU_OSD1_MALI_UNPACK_CTRL);

	switch (fb->format->format) {
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		afbc_order = OSD1_MALI_ORDER_ABGR;
		break;
	}

	/* Setup RGBA Reordering */
	meson_rdma_write_register_bits(rdma_channel,
				       VIU_OSD1_MALI_AFBCD_A_REORDER |
				       VIU_OSD1_MALI_AFBCD_B_REORDER |
				       VIU_OSD1_MALI_AFBCD_G_REORDER |
				       VIU_OSD1_MALI_AFBCD_R_REORDER,
				       afbc_order,
				       VIU_OSD1_MALI_UNPACK_CTRL);

	/* Select AFBCD path for OSD1 */
	meson_rdma_write_register_bits(rdma_channel,
				       OSD_PATH_OSD_AXI_SEL_OSD1_AFBCD,
				       OSD_PATH_OSD_AXI_SEL_OSD1_AFBCD,
				       OSD_PATH_MISC_CTRL);

	if (fb->modifier & AFBC_FORMAT_MOD_YTR)
		format |= VPU_MAFBC_YUV_TRANSFORM;

	if (fb->modifier & AFBC_FORMAT_MOD_SPLIT)
		format |= VPU_MAFBC_BLOCK_SPLIT;

	if (fb->modifier & AFBC_FORMAT_MOD_TILED)
		format |= VPU_MAFBC_TILED_HEADER_EN;

	if ((fb->modifier & AFBC_FORMAT_MOD_BLOCK_SIZE_MASK) ==
	    AFBC_FORMAT_MOD_BLOCK_SIZE_32x8)
		format |= FIELD_PREP(VPU_MAFBC_SUPER_BLOCK_ASPECT, 1);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_FORMAT_SPECIFIER_S0, format);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_HEADER_BUF_ADDR_LOW_S0,
				  plane_info->phy_addr);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_HEADER_BUF_ADDR_HIGH_S0, 0);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_BUFFER_WIDTH_S0,
				  fb->width);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_BUFFER_HEIGHT_S0,
				  ALIGN(fb->height, 32));

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_BOUNDING_BOX_X_START_S0, 0);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_BOUNDING_BOX_X_END_S0,
				  fb->width - 1);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_BOUNDING_BOX_Y_START_S0, 0);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_BOUNDING_BOX_Y_END_S0,
				  fb->height - 1);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_OUTPUT_BUF_ADDR_LOW_S0,
				  MESON_G12A_AFBCD_OUT_ADDR);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_OUTPUT_BUF_ADDR_HIGH_S0, 0);

	meson_rdma_write_register(rdma_channel,
				  VPU_MAFBC_OUTPUT_BUF_STRIDE_S0, fb->width *
				  (meson_g12a_afbcd_bpp(fb->format->format) /
				  8));
	meson_rdma_write_register(rdma_channel, VPU_MAFBC_IRQ_MASK,
				  VPU_MAFBC_IRQ_SURFACES_COMPLETED |
				  VPU_MAFBC_IRQ_CONFIGURATION_SWAPPED |
				  VPU_MAFBC_IRQ_DECODE_ERROR |
				  VPU_MAFBC_IRQ_DETILING_ERROR);
	meson_rdma_write_register(rdma_channel, VPU_MAFBC_SURFACE_CFG,
				  VPU_MAFBC_S0_ENABLE);
	meson_rdma_write_register(rdma_channel, VPU_MAFBC_COMMAND, 1);

}

static int meson_osd_afbc_init(struct meson_vpu_block *block,
				struct meson_vpu_pipeline *pipe)
{
	if (block->variant->caps & BIT(CAP_OSD_AFBCD_GXM))
		gxm_osd_afbc_init(block, pipe);
	else if (block->variant->caps & BIT(CAP_OSD_AFBCD_G12A))
		g12a_osd_afbc_init(block, pipe);
	return 0;
}

static void meson_osd_afbc_enable(struct meson_vpu_block *block,
				  struct meson_vpu_pipeline_state *pipe_st)
{
	if (block->variant->caps & BIT(CAP_OSD_AFBCD_GXM))
		gxm_osd_afbc_enable(block, pipe_st);
	else if (block->variant->caps & BIT(CAP_OSD_AFBCD_G12A))
		g12a_osd_afbc_enable(block, pipe_st);
}

static void meson_osd_afbc_disable(struct meson_vpu_block *block,
				   struct meson_vpu_pipeline_state *pipe_st)
{
	if (block->variant->caps & BIT(CAP_OSD_AFBCD_GXM))
		gxm_osd_afbc_disable(block, pipe_st);
	else if (block->variant->caps & BIT(CAP_OSD_AFBCD_G12A))
		g12a_osd_afbc_disable(block, pipe_st);
}

static void meson_osd_afbc_setup(struct meson_vpu_block *block,
				 struct meson_vpu_pipeline_state *pipe_st)
{
	if (block->variant->caps & BIT(CAP_OSD_AFBCD_GXM))
		gxm_osd_afbc_setup(block, pipe_st);
	else if (block->variant->caps & BIT(CAP_OSD_AFBCD_G12A))
		g12a_osd_afbc_setup(block, pipe_st);
}

static bool meson_osd_afbc_format_mod_supported(struct meson_vpu_block *block,
						u32 format, u64 modifier)
{
	if (modifier & ~DRM_FORMAT_MOD_ARM_AFBC(MESON_MOD_AFBC_VALID_BITS))
		return false;

	if (block->variant->caps & BIT(CAP_OSD_AFBCD_GXM)) {
		if ((modifier & AFBC_FORMAT_MOD_BLOCK_SIZE_MASK) ==
		    AFBC_FORMAT_MOD_BLOCK_SIZE_32x8)
			return false;
		if (!(modifier & AFBC_FORMAT_MOD_YTR))
			return false;
		return meson_gxm_afbcd_pixel_fmt(modifier, format) >= 0;
	}

	if (block->variant->caps & BIT(CAP_OSD_AFBCD_G12A))
		return meson_g12a_afbcd_pixel_fmt(modifier, format) >= 0;

	return false;
}

/* osd scaler operation for g12a/g12b/sm1 */
const struct meson_vpu_block_ops meson_osd_afbc_ops = {
	.init_block = meson_osd_afbc_init,
	.enable_block = meson_osd_afbc_enable,
	.disable_block = meson_osd_afbc_disable,
	.setup_block = meson_osd_afbc_setup,
	.format_mod_supported = meson_osd_afbc_format_mod_supported,
};
