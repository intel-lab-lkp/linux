// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-buf.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mtk-vcp.h>

#include "venc_drv_base.h"

#if IS_REACHABLE(CONFIG_MTK_VCP)

#define VENC_VCP_BITSTREAM_ALIGN	128

struct venc_vcp_instance {
	struct mtk_vcp_venc_session *session;
	unsigned int planes;
	bool prepend_header;
};

static int venc_vcp_init(struct mtk_vcodec_enc_ctx *ctx)
{
	struct venc_vcp_instance *inst;
	struct device *vcp = ctx->dev->plat_dev->dev.parent;
	int ret;

	inst = kzalloc_obj(*inst);
	if (!inst)
		return -ENOMEM;

	inst->session = mtk_vcp_venc_open(vcp);
	if (IS_ERR(inst->session)) {
		ret = PTR_ERR(inst->session);
		kfree(inst);
		return ret;
	}

	ctx->drv_handle = inst;
	return 0;
}

static int venc_vcp_set_param(void *handle, enum venc_set_param_type type,
			      struct venc_enc_param *param)
{
	struct venc_vcp_instance *inst = handle;
	struct mtk_vcp_venc_settings settings;
	u32 value;

	switch (type) {
	case VENC_SET_PARAM_ENC:
		settings = (struct mtk_vcp_venc_settings) {
			.format = param->input_yuv_fmt,
			.width = param->width,
			.height = param->height,
			.buffer_width = param->buf_width,
			.buffer_height = param->buf_height,
			.bitrate = param->bitrate,
			.framerate = max_t(u32, param->frm_rate, 1),
			.gop_size = param->gop_size,
			.intra_period = param->intra_period,
			.profile = param->h264_profile,
			.level = param->h264_level,
		};
		inst->planes = (settings.format == VENC_YUV_FORMAT_NV12 ||
				settings.format == VENC_YUV_FORMAT_NV21) ? 2 : 3;
		inst->prepend_header = false;
		return mtk_vcp_venc_setup(inst->session, &settings);
	case VENC_SET_PARAM_PREPEND_HEADER:
		inst->prepend_header = true;
		return 0;
	case VENC_SET_PARAM_FORCE_INTRA:
	case VENC_SET_PARAM_SKIP_FRAME:
		return mtk_vcp_venc_update(inst->session, type, 0, false);
	case VENC_SET_PARAM_ADJUST_BITRATE:
		value = param->bitrate;
		break;
	case VENC_SET_PARAM_ADJUST_FRAMERATE:
		value = max_t(u32, param->frm_rate, 1);
		break;
	case VENC_SET_PARAM_GOP_SIZE:
		value = param->gop_size;
		break;
	case VENC_SET_PARAM_INTRA_PERIOD:
		value = param->intra_period;
		break;
	default:
		return -EINVAL;
	}
	return mtk_vcp_venc_update(inst->session, type, value, true);
}

static int venc_vcp_copy_header(struct mtk_vcodec_mem *bs, const void *header,
				u32 bytes, u32 prefix)
{
	int ret;

	if (bs->dmabuf) {
		ret = dma_buf_begin_cpu_access(bs->dmabuf, DMA_BIDIRECTIONAL);
		if (ret)
			return ret;
	}
	memcpy(bs->va, header, bytes);
	/* Annex B permits trailing zero bytes before the next start code. */
	memset(bs->va + bytes, 0, prefix - bytes);
	if (bs->dmabuf)
		return dma_buf_end_cpu_access(bs->dmabuf, DMA_BIDIRECTIONAL);
	return 0;
}

static int venc_vcp_encode(void *handle, enum venc_start_opt opt,
			   struct venc_frm_buf *frame, struct mtk_vcodec_mem *bs,
			   struct venc_done_result *result)
{
	struct venc_vcp_instance *inst = handle;
	bool frame_mode = opt == VENC_START_OPT_ENCODE_FRAME;
	dma_addr_t input[MTK_VCODEC_MAX_PLANES];
	u32 sizes[MTK_VCODEC_MAX_PLANES];
	const void *header = NULL;
	u32 header_size, prefix = 0;
	unsigned int i;
	int ret;

	if (!frame_mode && opt != VENC_START_OPT_ENCODE_SEQUENCE_HEADER)
		return -EINVAL;
	if (!frame_mode || inst->prepend_header) {
		if (!bs->va)
			return -EFAULT;
		ret = mtk_vcp_venc_encode_header(inst->session, &header, &header_size);
		if (ret)
			return ret;
		prefix = frame_mode ? ALIGN(header_size, VENC_VCP_BITSTREAM_ALIGN) : header_size;
		if (prefix > bs->size || (frame_mode && prefix == bs->size))
			return -ENOSPC;
	}
	if (frame_mode) {
		for (i = 0; i < inst->planes; i++) {
			input[i] = frame->fb_addr[i].dma_addr;
			sizes[i] = frame->fb_addr[i].size;
		}
		ret = mtk_vcp_venc_encode(inst->session, input, sizes, inst->planes,
					  bs->dma_addr + prefix, bs->size - prefix,
					  &result->bs_size, &result->is_key_frm);
		if (ret)
			return ret;
	} else {
		result->bs_size = 0;
		result->is_key_frm = false;
	}
	if (header) {
		ret = venc_vcp_copy_header(bs, header, header_size, prefix);
		if (ret)
			return ret;
		result->bs_size += prefix;
		inst->prepend_header = false;
	}

	return 0;
}

static int venc_vcp_deinit(void *handle)
{
	struct venc_vcp_instance *inst = handle;

	mtk_vcp_venc_close(inst->session);
	kfree(inst);
	return 0;
}

const struct venc_common_if venc_vcp_if = {
	.init = venc_vcp_init,
	.encode = venc_vcp_encode,
	.set_param = venc_vcp_set_param,
	.deinit = venc_vcp_deinit,
};

MODULE_IMPORT_NS("DMA_BUF");

#endif
