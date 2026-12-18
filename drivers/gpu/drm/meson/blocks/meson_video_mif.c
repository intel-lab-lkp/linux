// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/array_size.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_framebuffer.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>

#include "meson_block_common.h"

static int meson_vd_mif_init(struct meson_vpu_block *block,
			      struct meson_vpu_pipeline *pipe)
{

	return meson_alloc_canvases(pipe->canvas, pipe->canvas_vd, VD_CANVAS_NUM);
}

static void meson_vd_mif_fini(struct meson_vpu_block *block)
{
	struct meson_vpu_pipeline *pipe = block->pipeline;

	meson_free_canvases(pipe->canvas, pipe->canvas_vd, VD_CANVAS_NUM);
}

static void meson_vd_mif_enable(struct meson_vpu_block *block,
				struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel = pipe_st->pipeline->rdma_handle;
	u32 reg = block->variant->reg_offset + VD1_IF0_GEN_REG;

	meson_rdma_write_register_bits(channel, VD_ENABLE, VD_ENABLE, reg);
}

static void meson_vd_mif_disable(struct meson_vpu_block *block,
				 struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel = pipe_st->pipeline->rdma_handle;
	u32 reg = block->variant->reg_offset + VD1_IF0_GEN_REG;

	meson_rdma_write_register_bits(channel, VD_ENABLE, 0, reg);
}

static void meson_vd_mif_setup(struct meson_vpu_block *block,
			       struct meson_vpu_pipeline_state *pipe_st)
{
	struct drm_framebuffer *fb;
	struct drm_gem_dma_object *gem;
	struct meson_rdma_channel *rdma_channel;
	struct meson_vpu_plane_info *info;
	struct meson_vpu_pipeline *pipe;
	u32 fmt_ctrl = 0;
	u32 gen_reg = 0, gen_reg2 = 0;
	u32 vd_addr, vd_stride, vd_height;
	u8 canvas_id[3];
	u32 canvas0 = 0;
	u32 reg_offset = block->variant->reg_offset;
	bool vd1_afbc = false;

	pipe = pipe_st->pipeline;
	rdma_channel = pipe->rdma_handle;
	info = &pipe_st->plane_info[1];
	fb = info->fb;
	memcpy(canvas_id, &pipe->canvas_vd[pipe->front_idx * 3],
	       sizeof(canvas_id));
	pipe->front_idx ^= 1;

	if ((fb->modifier & DRM_FORMAT_MOD_AMLOGIC_FBC(0, 0)) ==
			    DRM_FORMAT_MOD_AMLOGIC_FBC(0, 0))
		vd1_afbc = true;

	if (!vd1_afbc) {
		gen_reg = VD_URGENT_CHROMA | VD_URGENT_LUMA | VD_HOLD_LINES(9) |
				VD_CHRO_RPT_LASTL_CTRL | VD_ENABLE;
	}

	/* None will match for AFBC Only formats */
	switch (fb->format->format) {
	/* TOFIX DRM_FORMAT_RGB888 should be supported */
	case DRM_FORMAT_YUYV:
		gen_reg |= VD_BYTES_PER_PIXEL(1);
		canvas0 = CANVAS_ADDR2(canvas_id[0]) |
					CANVAS_ADDR1(canvas_id[0]) |
					CANVAS_ADDR0(canvas_id[0]);
		fmt_ctrl = VD_HORZ_Y_C_RATIO(1) | /* /2 */
				VD_HORZ_FMT_EN |
				VD_VERT_RPT_LINE0 |
				VD_VERT_INITIAL_PHASE(12) |
				VD_VERT_PHASE_STEP(16) | /* /2 */
				VD_VERT_FMT_EN;
		break;
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		gen_reg |= VD_SEPARATE_EN;
		canvas0 = CANVAS_ADDR2(canvas_id[1]) |
					CANVAS_ADDR1(canvas_id[1]) |
					CANVAS_ADDR0(canvas_id[0]);
		if (fb->format->format == DRM_FORMAT_NV12)
			gen_reg2 = VD_COLOR_MAP(1);
		else
			gen_reg2 = VD_COLOR_MAP(2);
		fmt_ctrl = VD_HORZ_Y_C_RATIO(1) | /* /2 */
				VD_HORZ_FMT_EN |
				VD_VERT_RPT_LINE0 |
				VD_VERT_INITIAL_PHASE(12) |
				VD_VERT_PHASE_STEP(8) | /* /4 */
				VD_VERT_FMT_EN;
		break;
	case DRM_FORMAT_YUV444:
	case DRM_FORMAT_YUV422:
	case DRM_FORMAT_YUV420:
	case DRM_FORMAT_YUV411:
	case DRM_FORMAT_YUV410:
		gen_reg |= VD_SEPARATE_EN;
		canvas0 = CANVAS_ADDR2(canvas_id[2]) |
					CANVAS_ADDR1(canvas_id[1]) |
					CANVAS_ADDR0(canvas_id[0]);
		switch (fb->format->format) {
		case DRM_FORMAT_YUV422:
			fmt_ctrl = VD_HORZ_Y_C_RATIO(1) | /* /2 */
					VD_HORZ_FMT_EN |
					VD_VERT_RPT_LINE0 |
					VD_VERT_INITIAL_PHASE(12) |
					VD_VERT_PHASE_STEP(16) | /* /2 */
					VD_VERT_FMT_EN;
			break;
		case DRM_FORMAT_YUV420:
			fmt_ctrl = VD_HORZ_Y_C_RATIO(1) | /* /2 */
					VD_HORZ_FMT_EN |
					VD_VERT_RPT_LINE0 |
					VD_VERT_INITIAL_PHASE(12) |
					VD_VERT_PHASE_STEP(8) | /* /4 */
					VD_VERT_FMT_EN;
			break;
		case DRM_FORMAT_YUV411:
			fmt_ctrl = VD_HORZ_Y_C_RATIO(2) | /* /4 */
					VD_HORZ_FMT_EN |
					VD_VERT_RPT_LINE0 |
					VD_VERT_INITIAL_PHASE(12) |
					VD_VERT_PHASE_STEP(16) | /* /2 */
					VD_VERT_FMT_EN;
			break;
		case DRM_FORMAT_YUV410:
			fmt_ctrl = VD_HORZ_Y_C_RATIO(2) | /* /4 */
					VD_HORZ_FMT_EN |
					VD_VERT_RPT_LINE0 |
					VD_VERT_INITIAL_PHASE(12) |
					VD_VERT_PHASE_STEP(8) | /* /4 */
					VD_VERT_FMT_EN;
			break;
		}
		break;
	}

	switch (fb->format->num_planes) {
	case 3:
		gem = drm_fb_dma_get_gem_obj(fb, 2);
		vd_addr = gem->dma_addr + fb->offsets[2];
		vd_stride = fb->pitches[2];
		vd_height = drm_format_info_plane_height(fb->format,
						fb->height, 2);
		DRM_DEBUG("plane 2 addr 0x%x stride %d height %d\n",
			 vd_addr,
			 vd_stride,
			 vd_height);
		meson_canvas_config(pipe->canvas, canvas_id[2], vd_addr,
				    vd_stride, vd_height,
				    MESON_CANVAS_WRAP_NONE,
				    MESON_CANVAS_BLKMODE_LINEAR,
				    MESON_CANVAS_ENDIAN_SWAP64);
		fallthrough;
	case 2:
		gem = drm_fb_dma_get_gem_obj(fb, 1);
		vd_addr = gem->dma_addr + fb->offsets[1];
		vd_stride = fb->pitches[1];
		vd_height = drm_format_info_plane_height(fb->format,
						fb->height, 1);
		DRM_DEBUG("plane 1 addr 0x%x stride %d height %d\n",
			 vd_addr,
			 vd_stride,
			 vd_height);
		meson_canvas_config(pipe->canvas, canvas_id[1], vd_addr,
				    vd_stride, vd_height,
				    MESON_CANVAS_WRAP_NONE,
				    MESON_CANVAS_BLKMODE_LINEAR,
				    MESON_CANVAS_ENDIAN_SWAP64);
		fallthrough;
	case 1:
		gem = drm_fb_dma_get_gem_obj(fb, 0);
		vd_addr = gem->dma_addr + fb->offsets[0];
		vd_stride = fb->pitches[0];
		vd_height = drm_format_info_plane_height(fb->format,
						     fb->height, 0);
		DRM_DEBUG("plane 0 addr 0x%x stride %d height %d\n",
			 vd_addr,
			 vd_stride,
			 vd_height);
		meson_canvas_config(pipe->canvas, canvas_id[0], vd_addr,
				    vd_stride, vd_height,
				    MESON_CANVAS_WRAP_NONE,
				    MESON_CANVAS_BLKMODE_LINEAR,
				    MESON_CANVAS_ENDIAN_SWAP64);
	}

	meson_rdma_write_register(rdma_channel, AFBC_ENABLE, 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_GEN_REG, gen_reg);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_GEN_REG2, gen_reg2);
	meson_rdma_write_register(rdma_channel, reg_offset + VIU_VD1_FMT_CTRL, fmt_ctrl);

	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_CANVAS0, canvas0);

	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_RPT_LOOP, 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_LUMA0_RPT_PAT,
				  info->interlace ? 8 : 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_CHROMA0_RPT_PAT,
				  info->interlace ? 8 : 0);

	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_LUMA_PSEL, 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_CHROMA_PSEL, 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_RANGE_MAP_Y, 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_RANGE_MAP_CB, 0);
	meson_rdma_write_register(rdma_channel, reg_offset + VD1_IF0_RANGE_MAP_CR, 0);
}

/* vd afbc operation for g12a/g12b/sm1 */
const struct meson_vpu_block_ops meson_vd_mif_ops = {
	.init_block = meson_vd_mif_init,
	.fini_block = meson_vd_mif_fini,
	.enable_block = meson_vd_mif_enable,
	.disable_block = meson_vd_mif_disable,
	.setup_block = meson_vd_mif_setup,
};
