// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/soc/qcom/ubwc.h>
#include <media/v4l2-event.h>
#include <media/v4l2-mem2mem.h>

#include "iris_buffer.h"
#include "iris_common.h"
#include "iris_ctrls.h"
#include "iris_instance.h"
#include "iris_power.h"
#include "iris_vdec.h"
#include "iris_vpu_buffer.h"

#define DEFAULT_CODEC_ALIGNMENT 16

int iris_vdec_inst_init(struct iris_inst *inst)
{
	struct iris_core *core = inst->core;
	struct v4l2_format *f;

	inst->fmt_src = kzalloc_obj(*inst->fmt_src);
	inst->fmt_dst = kzalloc_obj(*inst->fmt_dst);

	inst->fw_min_count = 0;

	f = inst->fmt_src;
	f->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	f->fmt.pix_mp.width = DEFAULT_WIDTH;
	f->fmt.pix_mp.height = DEFAULT_HEIGHT;
	f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
	inst->codec = f->fmt.pix_mp.pixelformat;
	f->fmt.pix_mp.num_planes = 1;
	f->fmt.pix_mp.plane_fmt[0].bytesperline = 0;
	f->fmt.pix_mp.plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_INPUT);
	f->fmt.pix_mp.field = V4L2_FIELD_NONE;
	inst->buffers[BUF_INPUT].min_count = iris_vpu_buf_count(inst, BUF_INPUT);
	inst->buffers[BUF_INPUT].size = f->fmt.pix_mp.plane_fmt[0].sizeimage;

	f = inst->fmt_dst;
	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	f->fmt.pix_mp.width = ALIGN(DEFAULT_WIDTH, 128);
	f->fmt.pix_mp.height = ALIGN(DEFAULT_HEIGHT, 32);
	f->fmt.pix_mp.num_planes = 1;
	f->fmt.pix_mp.plane_fmt[0].bytesperline = ALIGN(DEFAULT_WIDTH, 128);
	f->fmt.pix_mp.plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_OUTPUT);
	f->fmt.pix_mp.field = V4L2_FIELD_NONE;
	f->fmt.pix_mp.colorspace = V4L2_COLORSPACE_DEFAULT;
	f->fmt.pix_mp.xfer_func = V4L2_XFER_FUNC_DEFAULT;
	f->fmt.pix_mp.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	f->fmt.pix_mp.quantization = V4L2_QUANTIZATION_DEFAULT;
	inst->buffers[BUF_OUTPUT].min_count = iris_vpu_buf_count(inst, BUF_OUTPUT);
	inst->buffers[BUF_OUTPUT].size = f->fmt.pix_mp.plane_fmt[0].sizeimage;
	inst->frame_rate = MAXIMUM_FPS;

	memcpy(&inst->fw_caps[0], &core->inst_fw_caps_dec[0],
	       INST_FW_CAP_MAX * sizeof(struct platform_inst_fw_cap));

	return iris_ctrls_init(inst);
}

static const u32 iris_vdec_formats_cap[] = {
	V4L2_PIX_FMT_NV12,
	V4L2_PIX_FMT_QC08C,
	V4L2_PIX_FMT_P010,
	V4L2_PIX_FMT_QC10C,
};

static const u32 iris_vdec_formats_noubwc_cap[] = {
	V4L2_PIX_FMT_NV12,
	V4L2_PIX_FMT_P010,
};

static bool check_format(struct iris_inst *inst, u32 pixfmt, u32 type)
{
	const struct qcom_ubwc_cfg_data *ubwc = inst->core->ubwc_cfg;
	unsigned int size, i;
	const u32 *fmt;

	switch (type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		fmt = inst->core->iris_platform_data->inst_iris_fmts;
		size = inst->core->iris_platform_data->inst_iris_fmts_size;
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		if (ubwc->ubwc_enc_version) {
			fmt = iris_vdec_formats_cap;
			size = ARRAY_SIZE(iris_vdec_formats_cap);
		} else {
			fmt = iris_vdec_formats_noubwc_cap;
			size = ARRAY_SIZE(iris_vdec_formats_noubwc_cap);
		}
		break;
	default:
		return false;
	}

	for (i = 0; i < size; i++) {
		if (fmt[i] == pixfmt)
			break;
	}

	if (i == size)
		return false;

	return true;
}

static u32 find_format_by_index(struct iris_inst *inst, u32 index, u32 type)
{
	const struct qcom_ubwc_cfg_data *ubwc = inst->core->ubwc_cfg;
	unsigned int size;
	const u32 *fmt;

	switch (type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		fmt = inst->core->iris_platform_data->inst_iris_fmts;
		size = inst->core->iris_platform_data->inst_iris_fmts_size;
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		if (ubwc->ubwc_enc_version) {
			fmt = iris_vdec_formats_cap;
			size = ARRAY_SIZE(iris_vdec_formats_cap);
		} else {
			fmt = iris_vdec_formats_noubwc_cap;
			size = ARRAY_SIZE(iris_vdec_formats_noubwc_cap);
		}
		break;
	default:
		return 0;
	}

	if (index >= size)
		return 0;

	return fmt[index];
}

int iris_vdec_enum_fmt(struct iris_inst *inst, struct v4l2_fmtdesc *f)
{
	u32 fmt;

	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		fmt = find_format_by_index(inst, f->index, f->type);
		if (!fmt)
			return -EINVAL;

		f->pixelformat = fmt;
		f->flags = V4L2_FMT_FLAG_COMPRESSED | V4L2_FMT_FLAG_DYN_RESOLUTION;
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		fmt = find_format_by_index(inst, f->index, f->type);
		if (!fmt)
			return -EINVAL;
		f->pixelformat = fmt;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int iris_vdec_try_fmt(struct iris_inst *inst, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pixmp = &f->fmt.pix_mp;
	struct v4l2_m2m_ctx *m2m_ctx = inst->m2m_ctx;
	struct v4l2_format *f_inst;
	struct vb2_queue *src_q;
	bool supported;

	memset(pixmp->reserved, 0, sizeof(pixmp->reserved));
	supported = check_format(inst, pixmp->pixelformat, f->type);
	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		if (!supported) {
			f_inst = inst->fmt_src;
			f->fmt.pix_mp.width = f_inst->fmt.pix_mp.width;
			f->fmt.pix_mp.height = f_inst->fmt.pix_mp.height;
			f->fmt.pix_mp.pixelformat = f_inst->fmt.pix_mp.pixelformat;
		}
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		if (!supported) {
			f_inst = inst->fmt_dst;
			f->fmt.pix_mp.pixelformat = f_inst->fmt.pix_mp.pixelformat;
			f->fmt.pix_mp.width = f_inst->fmt.pix_mp.width;
			f->fmt.pix_mp.height = f_inst->fmt.pix_mp.height;
		}

		src_q = v4l2_m2m_get_src_vq(m2m_ctx);
		if (vb2_is_streaming(src_q)) {
			f_inst = inst->fmt_src;
			f->fmt.pix_mp.height = f_inst->fmt.pix_mp.height;
			f->fmt.pix_mp.width = f_inst->fmt.pix_mp.width;
		}
		break;
	default:
		return -EINVAL;
	}

	if (pixmp->field == V4L2_FIELD_ANY)
		pixmp->field = V4L2_FIELD_NONE;

	pixmp->num_planes = 1;

	return 0;
}

int iris_vdec_s_fmt(struct iris_inst *inst, struct v4l2_format *f)
{
	struct v4l2_format *fmt, *output_fmt;
	struct vb2_queue *q;
	u32 codec_align;

	q = v4l2_m2m_get_vq(inst->m2m_ctx, f->type);

	if (vb2_is_busy(q))
		return -EBUSY;

	/* Width and height are optional, so fall back to a valid placeholder
	 * resolution until the real one is decoded from the bitstream.
	 */
	if (f->fmt.pix_mp.width == 0 && f->fmt.pix_mp.height == 0) {
		f->fmt.pix_mp.width = DEFAULT_WIDTH;
		f->fmt.pix_mp.height = DEFAULT_HEIGHT;
	}

	iris_vdec_try_fmt(inst, f);

	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		if (!check_format(inst, f->fmt.pix_mp.pixelformat, f->type))
			return -EINVAL;

		fmt = inst->fmt_src;
		fmt->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		fmt->fmt.pix_mp.pixelformat = f->fmt.pix_mp.pixelformat;
		inst->codec = fmt->fmt.pix_mp.pixelformat;
		codec_align = inst->codec == V4L2_PIX_FMT_HEVC ? 32 : 16;
		fmt->fmt.pix_mp.width = ALIGN(f->fmt.pix_mp.width, codec_align);
		fmt->fmt.pix_mp.height = ALIGN(f->fmt.pix_mp.height, codec_align);
		fmt->fmt.pix_mp.num_planes = 1;
		fmt->fmt.pix_mp.plane_fmt[0].bytesperline = 0;
		fmt->fmt.pix_mp.plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_INPUT);
		inst->buffers[BUF_INPUT].min_count = iris_vpu_buf_count(inst, BUF_INPUT);
		inst->buffers[BUF_INPUT].size = fmt->fmt.pix_mp.plane_fmt[0].sizeimage;

		fmt->fmt.pix_mp.colorspace = f->fmt.pix_mp.colorspace;
		fmt->fmt.pix_mp.xfer_func = f->fmt.pix_mp.xfer_func;
		fmt->fmt.pix_mp.ycbcr_enc = f->fmt.pix_mp.ycbcr_enc;
		fmt->fmt.pix_mp.quantization = f->fmt.pix_mp.quantization;

		output_fmt = inst->fmt_dst;
		output_fmt->fmt.pix_mp.colorspace = f->fmt.pix_mp.colorspace;
		output_fmt->fmt.pix_mp.xfer_func = f->fmt.pix_mp.xfer_func;
		output_fmt->fmt.pix_mp.ycbcr_enc = f->fmt.pix_mp.ycbcr_enc;
		output_fmt->fmt.pix_mp.quantization = f->fmt.pix_mp.quantization;

		/* Update capture format based on new ip w/h */
		output_fmt->fmt.pix_mp.width = ALIGN(f->fmt.pix_mp.width, 128);
		output_fmt->fmt.pix_mp.height = ALIGN(f->fmt.pix_mp.height, 32);
		inst->buffers[BUF_OUTPUT].min_count = iris_vpu_buf_count(inst, BUF_OUTPUT);
		inst->buffers[BUF_OUTPUT].size = iris_get_buffer_size(inst, BUF_OUTPUT);

		inst->crop.left = 0;
		inst->crop.top = 0;
		inst->crop.width = f->fmt.pix_mp.width;
		inst->crop.height = f->fmt.pix_mp.height;
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		if (!check_format(inst, f->fmt.pix_mp.pixelformat, f->type))
			return -EINVAL;

		fmt = inst->fmt_dst;
		fmt->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		fmt->fmt.pix_mp.pixelformat = f->fmt.pix_mp.pixelformat;
		fmt->fmt.pix_mp.num_planes = 1;
		switch (f->fmt.pix_mp.pixelformat) {
		case V4L2_PIX_FMT_P010:
			fmt->fmt.pix_mp.width = ALIGN(f->fmt.pix_mp.width, 128);
			fmt->fmt.pix_mp.height = ALIGN(f->fmt.pix_mp.height, 32);
			fmt->fmt.pix_mp.plane_fmt[0].bytesperline =
				ALIGN(f->fmt.pix_mp.width * 2, 256);
			break;
		case V4L2_PIX_FMT_QC10C:
			fmt->fmt.pix_mp.width = roundup(f->fmt.pix_mp.width, 192);
			fmt->fmt.pix_mp.height = ALIGN(f->fmt.pix_mp.height, 16);
			fmt->fmt.pix_mp.plane_fmt[0].bytesperline =
				ALIGN(f->fmt.pix_mp.width * 4 / 3, 256);
			break;
		case V4L2_PIX_FMT_NV12:
		case V4L2_PIX_FMT_QC08C:
			fmt->fmt.pix_mp.width = ALIGN(f->fmt.pix_mp.width, 128);
			fmt->fmt.pix_mp.height = ALIGN(f->fmt.pix_mp.height, 32);
			fmt->fmt.pix_mp.plane_fmt[0].bytesperline =
				ALIGN(f->fmt.pix_mp.width, 128);
			break;
		}
		fmt->fmt.pix_mp.plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_OUTPUT);
		inst->buffers[BUF_OUTPUT].min_count = iris_vpu_buf_count(inst, BUF_OUTPUT);
		inst->buffers[BUF_OUTPUT].size = fmt->fmt.pix_mp.plane_fmt[0].sizeimage;

		inst->crop.top = 0;
		inst->crop.left = 0;
		inst->crop.width = f->fmt.pix_mp.width;
		inst->crop.height = f->fmt.pix_mp.height;
		break;
	default:
		return -EINVAL;
	}
	memcpy(f, fmt, sizeof(*fmt));

	return 0;
}

int iris_vdec_validate_format(struct iris_inst *inst, u32 pixelformat)
{
	bool supported;

	supported = check_format(inst, pixelformat, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (!supported)
		supported = check_format(inst, pixelformat, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);

	return supported ? 0 : -EINVAL;
}

int iris_vdec_subscribe_event(struct iris_inst *inst, const struct v4l2_event_subscription *sub)
{
	int ret = 0;

	switch (sub->type) {
	case V4L2_EVENT_EOS:
		ret = v4l2_event_subscribe(&inst->fh, sub, 0, NULL);
		break;
	case V4L2_EVENT_SOURCE_CHANGE:
		ret = v4l2_src_change_event_subscribe(&inst->fh, sub);
		break;
	case V4L2_EVENT_CTRL:
		ret = v4l2_ctrl_subscribe_event(&inst->fh, sub);
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

void iris_vdec_src_change(struct iris_inst *inst)
{
	struct v4l2_m2m_ctx *m2m_ctx = inst->m2m_ctx;
	struct v4l2_event event = {0};
	struct vb2_queue *src_q;

	src_q = v4l2_m2m_get_src_vq(m2m_ctx);
	if (!vb2_is_streaming(src_q))
		return;

	event.type = V4L2_EVENT_SOURCE_CHANGE;
	event.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION;
	v4l2_event_queue_fh(&inst->fh, &event);
}

bool iris_vdec_crop_fits(struct iris_inst *inst, u32 width, u32 height)
{
	struct v4l2_pix_format_mplane *pixmp_op = &inst->fmt_dst->fmt.pix_mp;

	return width <= pixmp_op->width && height <= pixmp_op->height;
}

void iris_vdec_cancel_crop(struct iris_inst *inst)
{
	iris_vdec_free_pending(inst);
	inst->crop_last = NULL;
	inst->drc_crop_only = false;
	inst->drc_crop_stopped = false;
	iris_inst_change_sub_state(inst, IRIS_INST_SUB_DRC | IRIS_INST_SUB_DRC_LAST, 0);
}

void iris_vdec_crop_start(struct iris_inst *inst, u32 width, u32 height)
{
	struct v4l2_pix_format_mplane *pixmp_ip = &inst->fmt_src->fmt.pix_mp;

	inst->frame_width = width;
	inst->frame_height = height;
	pixmp_ip->width = width;
	pixmp_ip->height = height;
	inst->crop.left = 0;
	inst->crop.top = 0;
	inst->crop.width = width;
	inst->crop.height = height;
	inst->drc_crop_only = true;
	inst->last_buffer_dequeued = false;
	iris_vdec_src_change(inst);
}

static bool iris_vdec_copy_frame(struct iris_buffer *buf, struct iris_pending_frame *f)
{
	void *vaddr = vb2_plane_vaddr(&buf->vb2.vb2_buf, 0);

	if (!vaddr || !buf->data_size)
		return false;

	f->data = kvmalloc(buf->data_size, GFP_KERNEL);
	if (!f->data)
		return false;

	memcpy(f->data, vaddr + buf->data_offset, buf->data_size);
	f->size = buf->data_size;
	f->timestamp = buf->timestamp;
	f->flags = buf->flags & ~V4L2_BUF_FLAG_LAST;
	f->buf = NULL;

	return true;
}

static struct iris_buffer *iris_vdec_first_deferred(struct iris_inst *inst)
{
	struct v4l2_m2m_buffer *mb;

	v4l2_m2m_for_each_dst_buf(inst->m2m_ctx, mb) {
		struct iris_buffer *b = to_iris_buffer(&mb->vb);

		if (b->attr & BUF_ATTR_DEFERRED)
			return b;
	}

	return NULL;
}

/*
 * Holding the frame in the last capture buffer the client has given us would
 * leave no buffer to signal LAST with, so keep a copy and return it empty.
 */
bool iris_vdec_hold_frame(struct iris_inst *inst, struct iris_buffer *buf, u32 width, u32 height)
{
	struct iris_pending_frame *f;
	struct v4l2_m2m_buffer *mb;
	bool last_free = true;

	if (inst->nr_pending >= ARRAY_SIZE(inst->pending))
		return false;

	f = &inst->pending[inst->nr_pending];
	f->width = width;
	f->height = height;

	if (inst->drc_crop_only) {
		v4l2_m2m_for_each_dst_buf(inst->m2m_ctx, mb) {
			struct iris_buffer *b = to_iris_buffer(&mb->vb);

			if (b != buf && b->attr & (BUF_ATTR_QUEUED | BUF_ATTR_DEFERRED)) {
				last_free = false;
				break;
			}
		}
	} else {
		last_free = false;
	}

	if (last_free && iris_vdec_copy_frame(buf, f)) {
		inst->nr_pending++;
		buf->data_size = 0;
		buf->flags |= V4L2_BUF_FLAG_LAST;
		return false;
	}

	f->buf = buf;
	f->data = NULL;
	inst->nr_pending++;

	return true;
}

void iris_vdec_save_pending(struct iris_inst *inst)
{
	u32 i, n = 0;

	for (i = 0; i < inst->nr_pending; i++) {
		struct iris_pending_frame *f = &inst->pending[i];

		if (f->buf && !iris_vdec_copy_frame(f->buf, f))
			continue;
		inst->pending[n++] = *f;
	}
	inst->nr_pending = n;
}

void iris_vdec_free_pending(struct iris_inst *inst)
{
	u32 i;

	for (i = 0; i < inst->nr_pending; i++) {
		struct iris_pending_frame *f = &inst->pending[i];

		if (f->buf) {
			f->buf->flags |= V4L2_BUF_FLAG_ERROR;
			iris_vb2_buffer_done(inst, f->buf);
		}
		kvfree(f->data);
	}
	inst->nr_pending = 0;
}

static void iris_vdec_return_last(struct iris_inst *inst, struct iris_buffer *buf)
{
	struct vb2_v4l2_buffer *vbuf = &buf->vb2;

	buf->attr &= ~BUF_ATTR_DEFERRED;
	v4l2_m2m_dst_buf_remove_by_buf(inst->m2m_ctx, vbuf);
	vbuf->flags |= V4L2_BUF_FLAG_LAST;
	vbuf->sequence = inst->sequence_cap++;
	vbuf->field = V4L2_FIELD_NONE;
	vb2_set_plane_payload(&vbuf->vb2_buf, 0, 0);
	inst->crop_last = vbuf;
	inst->last_buffer_dequeued = true;
	v4l2_m2m_buf_done(vbuf, VB2_BUF_STATE_DONE);
}

int iris_vdec_release_pending(struct iris_inst *inst)
{
	struct iris_buffer *dst;
	int ret;

	while (inst->nr_pending) {
		struct iris_pending_frame *f = &inst->pending[0];

		if ((f->width != inst->frame_width || f->height != inst->frame_height) &&
		    iris_vdec_crop_fits(inst, f->width, f->height)) {
			ret = iris_inst_change_sub_state(inst, 0, IRIS_INST_SUB_DRC |
							 IRIS_INST_SUB_DRC_LAST);
			if (ret)
				return ret;
			iris_vdec_crop_start(inst, f->width, f->height);
			dst = iris_vdec_first_deferred(inst);
			if (dst)
				iris_vdec_return_last(inst, dst);
			return 0;
		}

		if (f->buf) {
			iris_vb2_buffer_done(inst, f->buf);
		} else {
			void *vaddr;

			dst = iris_vdec_first_deferred(inst);
			if (!dst || vb2_plane_size(&dst->vb2.vb2_buf, 0) < f->size)
				return 0;

			vaddr = vb2_plane_vaddr(&dst->vb2.vb2_buf, 0);
			if (!vaddr)
				return 0;

			memcpy(vaddr, f->data, f->size);
			kvfree(f->data);
			dst->data_offset = 0;
			dst->data_size = f->size;
			dst->timestamp = f->timestamp;
			dst->flags = f->flags;
			dst->attr &= ~BUF_ATTR_DEFERRED;
			iris_vb2_buffer_done(inst, dst);
		}

		inst->nr_pending--;
		memmove(&inst->pending[0], &inst->pending[1],
			inst->nr_pending * sizeof(inst->pending[0]));
	}

	return iris_queue_deferred_buffers(inst, BUF_OUTPUT);
}

int iris_vdec_streamon_input(struct iris_inst *inst)
{
	int ret;

	ret = iris_set_properties(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_alloc_and_queue_persist_bufs(inst, BUF_PERSIST);
	if (ret)
		return ret;

	iris_get_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);

	ret = iris_destroy_dequeued_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_create_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_queue_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	inst->frame_counter = 0;

	return iris_process_streamon_input(inst);
}

int iris_vdec_streamon_output(struct iris_inst *inst)
{
	const struct iris_hfi_session_ops *hfi_ops = inst->hfi_session_ops;
	int ret;

	if (inst->drc_crop_stopped) {
		inst->drc_crop_stopped = false;
		ret = iris_inst_state_change_streamon(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		if (ret)
			return ret;
		inst->last_buffer_dequeued = false;
		ret = iris_inst_change_sub_state(inst, IRIS_INST_SUB_DRC | IRIS_INST_SUB_DRC_LAST |
						 IRIS_INST_SUB_OUTPUT_PAUSE, 0);
		if (ret)
			return ret;
		return iris_vdec_release_pending(inst);
	}

	ret = hfi_ops->session_set_config_params(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (ret)
		return ret;

	iris_get_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

	if (!(inst->drc_sufficient && inst->sub_state & IRIS_INST_SUB_DRC &&
	      !list_empty(&inst->buffers[BUF_DPB].list))) {
		ret = iris_destroy_dequeued_internal_buffers(inst,
							     V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		if (ret)
			return ret;

		ret = iris_create_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		if (ret)
			return ret;
	}

	ret = iris_process_streamon_output(inst);
	if (ret)
		goto error;

	ret = iris_queue_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (ret)
		goto error;

	return ret;

error:
	iris_session_streamoff(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

	return ret;
}

int iris_vdec_qbuf(struct iris_inst *inst, struct vb2_v4l2_buffer *vbuf)
{
	struct iris_buffer *buf = to_iris_buffer(vbuf);
	struct vb2_buffer *vb2 = &vbuf->vb2_buf;
	u64 cur_buf_ns, delta_ns;
	struct vb2_queue *q;
	int ret;

	ret = iris_vb2_buffer_to_driver(vb2, buf);
	if (ret)
		return ret;

	if (buf->type == BUF_INPUT)
		iris_set_ts_metadata(inst, vbuf);

	q = v4l2_m2m_get_vq(inst->m2m_ctx, vb2->type);
	if (!vb2_is_streaming(q) ||
	    (buf->type == BUF_OUTPUT &&
	     (inst->capture_setup_pending || inst->drc_crop_only))) {
		buf->attr |= BUF_ATTR_DEFERRED;
		return 0;
	}

	if (buf->type == BUF_OUTPUT && inst->nr_pending) {
		buf->attr |= BUF_ATTR_DEFERRED;
		return iris_vdec_release_pending(inst);
	}

	if (buf->type == BUF_INPUT) {
		cur_buf_ns = ktime_get_ns();

		if (!inst->frame_counter)
			inst->last_buf_ns = cur_buf_ns;

		inst->frame_counter++;
		delta_ns = cur_buf_ns - inst->last_buf_ns;

		if (delta_ns >= NSEC_PER_SEC) {
			inst->frame_rate = clamp_t(u32, inst->frame_counter, DEFAULT_FPS,
						   MAXIMUM_FPS);
			inst->frame_counter = 0;
		}
	}

	iris_scale_power(inst);

	return iris_queue_buffer(inst, buf);
}

int iris_vdec_setup_pending_capture(struct iris_inst *inst)
{
	int ret;

	inst->capture_setup_pending = false;

	ret = iris_vdec_streamon_output(inst);
	if (ret)
		return ret;

	ret = iris_queue_internal_deferred_buffers(inst, BUF_DPB);
	if (ret)
		return ret;

	return iris_queue_deferred_buffers(inst, BUF_OUTPUT);
}

int iris_vdec_start_cmd(struct iris_inst *inst)
{
	const struct iris_hfi_session_ops *hfi_ops = inst->hfi_session_ops;
	enum iris_inst_sub_state clear_sub_state = 0;
	struct vb2_queue *dst_vq;
	int ret;

	dst_vq = v4l2_m2m_get_dst_vq(inst->m2m_ctx);

	if (inst->capture_setup_pending &&
	    inst->sub_state & IRIS_INST_SUB_FIRST_IPSC)
		return iris_vdec_setup_pending_capture(inst);

	if (inst->sub_state & IRIS_INST_SUB_DRC &&
	    inst->sub_state & IRIS_INST_SUB_DRC_LAST) {
		vb2_clear_last_buffer_dequeued(dst_vq);
		clear_sub_state = IRIS_INST_SUB_DRC | IRIS_INST_SUB_DRC_LAST;

		if (inst->drc_crop_only) {
			inst->drc_crop_only = false;
			inst->last_buffer_dequeued = false;
			if (inst->crop_last &&
			    inst->crop_last->vb2_buf.state == VB2_BUF_STATE_DONE) {
				inst->crop_last->flags &= ~V4L2_BUF_FLAG_LAST;
				inst->crop_last->flags |= V4L2_BUF_FLAG_ERROR;
			}
			inst->crop_last = NULL;

			ret = iris_inst_change_sub_state(inst, clear_sub_state, 0);
			if (ret)
				return ret;

			return iris_vdec_release_pending(inst);
		}

		if (inst->flush_responses_pending) {
			ret = iris_wait_for_session_response(inst, true);
			if (ret)
				return ret;
		}

		ret = iris_queue_dequeued_internal_buffers(inst, BUF_DPB);
		if (ret)
			return ret;

		if (inst->sub_state & IRIS_INST_SUB_INPUT_PAUSE) {
			ret = hfi_ops->session_resume_drc(inst,
							  V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
			if (ret)
				return ret;
			clear_sub_state |= IRIS_INST_SUB_INPUT_PAUSE;
		}
		if (inst->sub_state & IRIS_INST_SUB_OUTPUT_PAUSE) {
			ret = hfi_ops->session_resume_drc(inst,
							  V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
			if (ret)
				return ret;
			clear_sub_state |= IRIS_INST_SUB_OUTPUT_PAUSE;
		}
	} else if (inst->sub_state & IRIS_INST_SUB_DRAIN &&
		   inst->sub_state & IRIS_INST_SUB_DRAIN_LAST) {
		vb2_clear_last_buffer_dequeued(dst_vq);
		clear_sub_state = IRIS_INST_SUB_DRAIN | IRIS_INST_SUB_DRAIN_LAST;
		if (inst->sub_state & IRIS_INST_SUB_INPUT_PAUSE) {
			if (hfi_ops->session_resume_drain) {
				ret =
				hfi_ops->session_resume_drain(inst,
							      V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
				if (ret)
					return ret;
			}

			clear_sub_state |= IRIS_INST_SUB_INPUT_PAUSE;
		}
		if (inst->sub_state & IRIS_INST_SUB_OUTPUT_PAUSE) {
			if (hfi_ops->session_resume_drain) {
				ret =
				hfi_ops->session_resume_drain(inst,
							      V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
				if (ret)
					return ret;
			}

			clear_sub_state |= IRIS_INST_SUB_OUTPUT_PAUSE;
		}
	} else {
		dev_err(inst->core->dev, "start called before receiving last_flag\n");
		iris_inst_change_state(inst, IRIS_INST_ERROR);
		return -EBUSY;
	}

	return iris_inst_change_sub_state(inst, clear_sub_state, 0);
}

int iris_vdec_stop_cmd(struct iris_inst *inst)
{
	const struct iris_hfi_session_ops *hfi_ops = inst->hfi_session_ops;
	int ret;

	ret = hfi_ops->session_drain(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	return iris_inst_change_sub_state(inst, 0, IRIS_INST_SUB_DRAIN);
}
