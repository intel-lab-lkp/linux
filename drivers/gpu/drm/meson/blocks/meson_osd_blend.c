// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/array_size.h>
#include <linux/soc/amlogic/meson-canvas.h>

#include <drm/drm_framebuffer.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>

#include "meson_block_common.h"

static int meson_osd_blend_init(struct meson_vpu_block *block,
				 struct meson_vpu_pipeline *pipe)
{
	struct meson_rdma_channel *channel = pipe->rdma_handle;
	u32 val = (u32)VIU_OSD_BLEND_REORDER(0, 1) |
		  (u32)VIU_OSD_BLEND_REORDER(1, 0) |
		  (u32)VIU_OSD_BLEND_REORDER(2, 0) |
		  (u32)VIU_OSD_BLEND_REORDER(3, 0) |
		  (u32)VIU_OSD_BLEND_DIN_EN(1) |
		  (u32)VIU_OSD_BLEND1_DIN3_BYPASS_TO_DOUT1 |
		  (u32)VIU_OSD_BLEND1_DOUT_BYPASS_TO_BLEND2 |
		  (u32)VIU_OSD_BLEND_DIN0_BYPASS_TO_DOUT0 |
		  (u32)VIU_OSD_BLEND_BLEN2_PREMULT_EN(1) |
		  (u32)VIU_OSD_BLEND_HOLD_LINES(4);

	meson_rdma_write_register(channel, VIU_OSD_BLEND_CTRL, val);

	meson_rdma_write_register(channel, VIU_OSD_BLEND_DUMMY_DATA0, 0);
	return 0;
}

static void meson_osd_blend_enable(struct meson_vpu_block *block,
				   struct meson_vpu_pipeline_state *pipe_st)
{
	meson_osd_blend_init(block, pipe_st->pipeline);
}

static void meson_osd_blend_disable(struct meson_vpu_block *block,
				    struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel = pipe_st->pipeline->rdma_handle;

	meson_rdma_write_register(channel, VIU_OSD_BLEND_CTRL, 0);
}

static void meson_osd_blend_setup(struct meson_vpu_block *block,
				  struct meson_vpu_pipeline_state *pipe_st)
{
	struct meson_rdma_channel *channel = pipe_st->pipeline->rdma_handle;
	struct meson_vpu_plane_info *plane_info = &pipe_st->plane_info[0];
	uint32_t osd_blend_din0_scope_h;
	uint32_t  osd_blend_din0_scope_v;
	uint32_t osd_blend0_size;
	uint32_t osd_blend1_size;
	u32 dst_y, dst_h;

	if (plane_info->interlace) {
		dst_y = plane_info->dst_y >> 1;
		dst_h = plane_info->dst_h >> 1;
	} else {
		dst_y = plane_info->dst_y;
		dst_h = plane_info->dst_h;
	}

	osd_blend_din0_scope_h = ((plane_info->dst_x + plane_info->dst_w - 1) << 16) |
				  plane_info->dst_x;
	osd_blend_din0_scope_v = ((dst_y + dst_h - 1) << 16) | dst_y;


	osd_blend0_size = (dst_h << 16) | plane_info->dst_w;
	osd_blend1_size = (dst_h << 16) | plane_info->dst_w;

	meson_rdma_write_register(channel, VIU_OSD_BLEND_DIN0_SCOPE_H, osd_blend_din0_scope_h);
	meson_rdma_write_register(channel, VIU_OSD_BLEND_DIN0_SCOPE_V, osd_blend_din0_scope_v);
	meson_rdma_write_register(channel, VIU_OSD_BLEND_BLEND0_SIZE, osd_blend0_size);
	meson_rdma_write_register(channel, VIU_OSD_BLEND_BLEND1_SIZE, osd_blend1_size);
}

/* vpp blend operation for g12a/g12b/sm1 */
const struct meson_vpu_block_ops meson_osd_blend_ops = {
	.init_block = meson_osd_blend_init,
	.enable_block = meson_osd_blend_enable,
	.disable_block = meson_osd_blend_disable,
	.setup_block = meson_osd_blend_setup,
};
