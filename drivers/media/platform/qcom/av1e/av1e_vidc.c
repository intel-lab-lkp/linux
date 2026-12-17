// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * V4L2 stateful encoder interface.
 *
 * One open file is one FW session, its id is only taken at the first STREAMON
 * so that opens are not limited by the FW session count. Opening the device
 * boots the firmware. The V4L2 calls map onto these HFI commands:
 *
 *   STREAMON (both queues)	HFI_CMD_OPEN, properties,
 *				HFI_CMD_SESSION_GET_SEQ_HEADER, HFI_CMD_START
 *   device_run			HFI_CMD_SESSION_ENC_FRAME
 *   STREAMOFF			HFI_CMD_STOP, HFI_CMD_CLOSE
 *
 * The OUTPUT queue takes linear NV12: Y plane of bytesperline x height
 * followed by the UV plane, both aligned as the firmware requires. The
 * CAPTURE queue returns one AV1 temporal unit (OBU stream, "Section 5" low
 * overhead format) per buffer.
 */

#include <linux/sizes.h>
#include <linux/slab.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "av1e_core.h"
#include "av1e_session.h"
#include "av1e_vidc.h"

#define AV1E_DRV_NAME			"qcom-av1e"

/* Frame size limits and default format */
#define AV1E_DEF_MIN_DIM		128
#define AV1E_DEF_MAX_DIM		8192
#define AV1E_DEF_WIDTH			1280
#define AV1E_DEF_HEIGHT			720

/* Encoding defaults */
#define AV1E_DEF_BITRATE		10000000
#define AV1E_DEF_GOP			60
#define AV1E_DEF_FPS			30

/* Room for the temporal delimiter and sequence header added by the driver */
#define AV1E_BITS_HEADROOM		4096

/* Upper bound for a user supplied CAPTURE sizeimage */
#define AV1E_MAX_BITS_SIZE		SZ_32M

/* Frames queued to the FW per session */
#define AV1E_MAX_INFLIGHT		8

struct av1e_buf {
	struct v4l2_m2m_buffer m2m;
	struct list_head list;
	u32 daddr;
	u32 tag;
};

/*
 * struct av1e_inst - one open file
 *
 * @lock: serialises the ioctls.
 *	It is the vb2 queue lock as well.
 * @buf_lock: protects the in-flight lists and the state flags, which are
 *	touched from device_run, the IRQ thread and the ioctls.
 * @in_width/@in_height: OUTPUT format size, the height is the aligned Y
 *	scanline count.
 *	It is the crop bounds, @crop is what gets encoded.
 * @dst_min_size: CAPTURE sizeimage the FW needs for the OUTPUT format.
 * @closing: release in progress, no new job is started.
 */
struct av1e_inst {
	struct v4l2_fh fh;
	struct av1e_core *core;
	struct mutex lock;		/* see @lock */
	spinlock_t buf_lock;		/* see @buf_lock */
	struct av1e_session sess;

	struct v4l2_pix_format_mplane fmt_src;
	struct v4l2_pix_format_mplane fmt_dst;
	u32 dst_min_size;
	u32 in_width;
	u32 in_height;
	struct v4l2_rect crop;
	struct v4l2_fract timeperframe;

	struct av1e_dyn_props dyn;
	struct list_head src_inflight;
	struct list_head dst_inflight;
	u32 num_src_inflight;
	u32 num_dst_inflight;
	u32 tag;
	u32 sequence_out;
	u32 sequence_cap;
	bool started;
	bool error;
	bool closing;
};

static struct av1e_inst *av1e_fh_to_inst(struct v4l2_fh *fh)
{
	return container_of(fh, struct av1e_inst, fh);
}

static struct av1e_inst *av1e_file_to_inst(struct file *filp)
{
	return av1e_fh_to_inst(file_to_v4l2_fh(filp));
}

static struct av1e_buf *av1e_to_buf(struct vb2_v4l2_buffer *vbuf)
{
	return container_of(vbuf, struct av1e_buf, m2m.vb);
}

/*
 * The firmware range narrows the driver one, a zero max means no limit. Both
 * ends are even for NV12, an empty range falls back to the driver defaults.
 */
static void av1e_dim_range(u32 fw_min, u32 fw_max, u32 *min, u32 *max)
{
	*min = ALIGN(max_t(u32, fw_min, AV1E_DEF_MIN_DIM), 2);
	*max = ALIGN_DOWN(min_t(u32, fw_max ?: AV1E_DEF_MAX_DIM, AV1E_DEF_MAX_DIM), 2);
	if (*min > *max) {
		*min = AV1E_DEF_MIN_DIM;
		*max = AV1E_DEF_MAX_DIM;
	}
}

static void av1e_dim_limits(struct av1e_core *core, u32 *min_w, u32 *max_w, u32 *min_h,
			    u32 *max_h)
{
	const struct av1e_codec_caps *caps = &core->caps;

	av1e_dim_range(caps->min_width, caps->max_width, min_w, max_w);
	av1e_dim_range(caps->min_height, caps->max_height, min_h, max_h);
}

/*
 * Compute the OUTPUT layout for @width x @height with the firmware buffer
 * requirements and the matching CAPTURE size.
 */
static int av1e_calc_fmt(struct av1e_inst *inst, u32 width, u32 height,
			 struct v4l2_pix_format_mplane *src, u32 *dst_size)
{
	struct av1e_session_prop prop = {
		.input_width = width,
		.input_height = height,
		.output_width = width,
		.output_height = height,
		.color_format = HFI_COLOR_FMT_NV12,
	};
	struct av1e_res_reqs r;
	u32 int_size[2], bits_size;
	int ret;

	ret = av1e_calc_buffer_reqs(&prop, &r, int_size, &bits_size);
	if (ret)
		return ret;

	src->width = width;
	/* Y scanlines, so that UV starts at bytesperline * height */
	src->height = r.height[1];
	src->pixelformat = V4L2_PIX_FMT_NV12;
	src->field = V4L2_FIELD_NONE;
	src->num_planes = 1;
	src->plane_fmt[0].bytesperline = r.stride[1];
	src->plane_fmt[0].sizeimage = r.size[1] + r.size[3];
	memset(src->plane_fmt[0].reserved, 0, sizeof(src->plane_fmt[0].reserved));

	if (dst_size)
		*dst_size = bits_size + AV1E_BITS_HEADROOM;

	return 0;
}

static int av1e_set_src_fmt(struct av1e_inst *inst, u32 width, u32 height)
{
	struct v4l2_pix_format_mplane *dst = &inst->fmt_dst;
	u32 dst_size;
	int ret;

	ret = av1e_calc_fmt(inst, width, height, &inst->fmt_src, &dst_size);
	if (ret)
		return ret;

	inst->fmt_src.colorspace = inst->fmt_src.colorspace ?: V4L2_COLORSPACE_REC709;
	/*
	 * Stateful encoder spec: the crop is reset to the whole OUTPUT format,
	 * the application sets the visible size with S_SELECTION.
	 */
	inst->in_width = inst->fmt_src.width;
	inst->in_height = inst->fmt_src.height;
	inst->crop.left = 0;
	inst->crop.top = 0;
	inst->crop.width = inst->in_width;
	inst->crop.height = inst->in_height;

	dst->width = inst->in_width;
	dst->height = inst->in_height;
	dst->pixelformat = V4L2_PIX_FMT_AV1;
	dst->field = V4L2_FIELD_NONE;
	dst->num_planes = 1;
	dst->plane_fmt[0].bytesperline = 0;
	dst->plane_fmt[0].sizeimage = dst_size;
	inst->dst_min_size = dst_size;
	dst->colorspace = inst->fmt_src.colorspace;
	dst->xfer_func = inst->fmt_src.xfer_func;
	dst->ycbcr_enc = inst->fmt_src.ycbcr_enc;
	dst->quantization = inst->fmt_src.quantization;

	return 0;
}

/* Atomic context, core->sess_lock held */
static void av1e_session_err(struct av1e_session *sess)
{
	struct av1e_inst *inst = sess->priv;
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;

	WRITE_ONCE(inst->error, true);
	vb2_queue_error(v4l2_m2m_get_src_vq(ctx));
	vb2_queue_error(v4l2_m2m_get_dst_vq(ctx));
}

static const struct av1e_session_ops av1e_session_ops = {
	.error = av1e_session_err,
};

static int av1e_job_ready(void *priv)
{
	struct av1e_inst *inst = priv;
	unsigned long flags;
	int ready;

	/*
	 * The core fence space is not checked here. A fence completes once
	 * the FW has read its submission, av1e_session_submit() waits briefly.
	 */
	spin_lock_irqsave(&inst->buf_lock, flags);
	ready = inst->started && !inst->error && !inst->closing &&
		inst->num_src_inflight < AV1E_MAX_INFLIGHT &&
		inst->num_dst_inflight < AV1E_MAX_INFLIGHT;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	return ready;
}

static bool av1e_take_inflight(struct av1e_inst *inst, struct av1e_buf *buf, bool src)
{
	unsigned long flags;
	bool found;

	spin_lock_irqsave(&inst->buf_lock, flags);
	found = !list_empty(&buf->list);
	if (found) {
		list_del_init(&buf->list);
		if (src)
			inst->num_src_inflight--;
		else
			inst->num_dst_inflight--;
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	return found;
}

/*
 * Queue one frame to the FW and finish the m2m job right away, the FW
 * pipelines frames and returns them through the MsgQ.
 */
static void av1e_device_run(void *priv)
{
	struct av1e_inst *inst = priv;
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
	struct av1e_session *sess = &inst->sess;
	struct vb2_v4l2_buffer *src_vb, *dst_vb;
	struct av1e_enc_frame frame = { };
	struct av1e_dyn_props dyn;
	struct av1e_buf *src, *dst;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (!inst->started || inst->error) {
		spin_unlock_irqrestore(&inst->buf_lock, flags);
		goto finish;
	}

	src_vb = v4l2_m2m_src_buf_remove(ctx);
	dst_vb = v4l2_m2m_dst_buf_remove(ctx);
	if (!src_vb || !dst_vb) {
		/* m2m only runs the job with both queues ready */
		if (src_vb)
			v4l2_m2m_buf_queue(ctx, src_vb);
		if (dst_vb)
			v4l2_m2m_buf_queue(ctx, dst_vb);
		spin_unlock_irqrestore(&inst->buf_lock, flags);
		goto finish;
	}

	src = av1e_to_buf(src_vb);
	dst = av1e_to_buf(dst_vb);
	src->tag = ++inst->tag;
	dst->tag = src->tag;
	list_add_tail(&src->list, &inst->src_inflight);
	list_add_tail(&dst->list, &inst->dst_inflight);
	inst->num_src_inflight++;
	inst->num_dst_inflight++;
	dyn = inst->dyn;
	memset(&inst->dyn, 0, sizeof(inst->dyn));
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	/* Linear NV12 in one buffer: input[1] = Y, input[3] = UV, metadata 0 */
	frame.timestamp = src_vb->vb2_buf.timestamp;
	frame.input[1] = src->daddr + src_vb->vb2_buf.planes[0].data_offset;
	frame.input[3] = frame.input[1] + sess->yuv_req.size[1];
	frame.output = dst->daddr;
	frame.output_len = vb2_plane_size(&dst_vb->vb2_buf, 0);
	frame.tag = src->tag;

	ret = av1e_session_process_frame(sess, &frame, &dyn);
	if (ret) {
		dev_err(inst->core->dev, "session %u: encode frame failed %d\n", sess->id, ret);
		if (av1e_take_inflight(inst, src, true))
			v4l2_m2m_buf_done(src_vb, VB2_BUF_STATE_ERROR);
		if (av1e_take_inflight(inst, dst, false))
			v4l2_m2m_buf_done(dst_vb, VB2_BUF_STATE_ERROR);
	}

	spin_lock_irqsave(&inst->buf_lock, flags);
	/* Put back what was not sent */
	if (ret) {
		/* With its value, unless a newer one was set since */
		if (dyn.frame_rate_chng && !inst->dyn.frame_rate_chng) {
			inst->dyn.frame_rate = dyn.frame_rate;
			inst->dyn.frame_rate_chng = true;
		}
		if (dyn.bitrate_chng && !inst->dyn.bitrate_chng) {
			inst->dyn.bitrate = dyn.bitrate;
			inst->dyn.bitrate_chng = true;
		}
		inst->dyn.inject_key_frame |= dyn.inject_key_frame;
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);
finish:
	v4l2_m2m_job_finish(inst->core->m2m_dev, ctx);
}

const struct v4l2_m2m_ops av1e_m2m_ops = {
	.device_run = av1e_device_run,
	.job_ready = av1e_job_ready,
};

static int av1e_queue_setup(struct vb2_queue *q, unsigned int *num_buffers,
			    unsigned int *num_planes, unsigned int sizes[],
			    struct device *alloc_devs[])
{
	struct av1e_inst *inst = vb2_get_drv_priv(q);
	struct v4l2_pix_format_mplane *fmt;

	fmt = V4L2_TYPE_IS_OUTPUT(q->type) ? &inst->fmt_src : &inst->fmt_dst;

	if (*num_planes) {
		if (*num_planes != 1 || sizes[0] < fmt->plane_fmt[0].sizeimage)
			return -EINVAL;
		return 0;
	}

	*num_planes = 1;
	sizes[0] = fmt->plane_fmt[0].sizeimage;

	return 0;
}

static int av1e_buf_init(struct vb2_buffer *vb)
{
	struct av1e_buf *buf = av1e_to_buf(to_vb2_v4l2_buffer(vb));
	dma_addr_t daddr = vb2_dma_contig_plane_dma_addr(vb, 0);

	INIT_LIST_HEAD(&buf->list);

	buf->daddr = daddr;

	return 0;
}

static int av1e_buf_prepare(struct vb2_buffer *vb)
{
	struct av1e_inst *inst = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct v4l2_pix_format_mplane *fmt;

	fmt = V4L2_TYPE_IS_OUTPUT(vb->type) ? &inst->fmt_src : &inst->fmt_dst;
	if (vb2_plane_size(vb, 0) < fmt->plane_fmt[0].sizeimage)
		return -EINVAL;

	if (V4L2_TYPE_IS_OUTPUT(vb->type)) {
		/* The FW reads a whole frame from data_offset */
		if (vb->planes[0].data_offset >
		    vb2_plane_size(vb, 0) - fmt->plane_fmt[0].sizeimage)
			return -EINVAL;
		if (vbuf->field == V4L2_FIELD_ANY)
			vbuf->field = V4L2_FIELD_NONE;
		if (vbuf->field != V4L2_FIELD_NONE)
			return -EINVAL;
	}

	return 0;
}

static void av1e_buf_queue(struct vb2_buffer *vb)
{
	struct av1e_inst *inst = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	v4l2_m2m_buf_queue(inst->fh.m2m_ctx, vbuf);
}

static u32 av1e_fps_q16(const struct v4l2_fract *tpf)
{
	u64 q16;

	if (!tpf->numerator || !tpf->denominator)
		return AV1E_DEF_FPS << 16;

	q16 = div_u64((u64)tpf->denominator << 16, tpf->numerator);

	return clamp_t(u64, q16, 1, U32_MAX);
}

/* Session properties from the V4L2 state */
static void av1e_fill_session_prop(struct av1e_inst *inst)
{
	struct av1e_session_prop *p = &inst->sess.prop;
	const struct av1e_codec_caps *caps = &inst->core->caps;

	memset(p, 0, sizeof(*p));
	p->input_width = inst->in_width;
	p->input_height = inst->in_height;
	p->output_width = inst->crop.width;
	p->output_height = inst->crop.height;
	p->color_format = HFI_COLOR_FMT_NV12;
	p->profile = HFI_AV1_PROFILE_MAIN;
	p->level = V4L2_MPEG_VIDEO_AV1_LEVEL_5_1;
	p->tier = HFI_AV1_TIER_MAIN;
	p->frame_rate = av1e_fps_q16(&inst->timeperframe);
	if (caps->max_frame_rate)
		p->frame_rate = min(p->frame_rate, caps->max_frame_rate);
	p->quality_vs_speed = 50;
	p->low_power = false;
	p->gop_size = AV1E_DEF_GOP;
	p->secure = false;
	p->rc_mode = AV1E_RC_PEAK_CONSTRAINED_VBR;
	p->bitrate = AV1E_DEF_BITRATE;
	p->peak_bitrate = 2 * AV1E_DEF_BITRATE;
	p->min_qp = caps->min_qp;
	p->max_qp = caps->max_qp;
	p->initial_qp = (caps->min_qp + caps->max_qp) / 2;
}

static void av1e_return_buffers(struct av1e_inst *inst, struct vb2_queue *q,
				enum vb2_buffer_state state)
{
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
	struct vb2_v4l2_buffer *vbuf;
	struct av1e_buf *buf, *tmp;
	unsigned long flags;
	LIST_HEAD(done);

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		list_splice_init(&inst->src_inflight, &done);
		inst->num_src_inflight = 0;
	} else {
		list_splice_init(&inst->dst_inflight, &done);
		inst->num_dst_inflight = 0;
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	list_for_each_entry_safe(buf, tmp, &done, list) {
		list_del_init(&buf->list);
		vb2_buffer_done(&buf->m2m.vb.vb2_buf, state);
	}

	for (;;) {
		if (V4L2_TYPE_IS_OUTPUT(q->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx);
		if (!vbuf)
			break;
		v4l2_m2m_buf_done(vbuf, state);
	}
}

static int av1e_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct av1e_inst *inst = vb2_get_drv_priv(q);
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
	struct vb2_queue *other;
	unsigned long flags;
	int ret;

	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		inst->sequence_out = 0;
		other = v4l2_m2m_get_dst_vq(ctx);
	} else {
		inst->sequence_cap = 0;
		other = v4l2_m2m_get_src_vq(ctx);
	}

	if (!vb2_is_streaming(other))
		return 0;

	/* The FW failed since open or since the last run: reset and reboot it */
	ret = av1e_core_init(inst->core);
	if (ret) {
		dev_dbg(inst->core->dev, "core recovery failed %d\n", ret);
		av1e_return_buffers(inst, q, VB2_BUF_STATE_QUEUED);
		return ret;
	}

	/* The session is kept until the file is closed */
	if (!inst->sess.id) {
		ret = av1e_session_create(&inst->sess);
		if (ret) {
			dev_dbg(inst->core->dev, "no free session %d\n", ret);
			av1e_return_buffers(inst, q, VB2_BUF_STATE_QUEUED);
			return ret;
		}
	}

	/* Both queues are streaming now */
	av1e_fill_session_prop(inst);
	/* A START failure is reported after av1e_session_start() returns */
	WRITE_ONCE(inst->error, false);
	ret = av1e_session_start(&inst->sess);
	if (ret) {
		dev_err(inst->core->dev, "session %u: start failed %d\n", inst->sess.id, ret);
		av1e_return_buffers(inst, q, VB2_BUF_STATE_QUEUED);
		return ret;
	}

	spin_lock_irqsave(&inst->buf_lock, flags);
	inst->started = true;
	inst->tag = 0;
	memset(&inst->dyn, 0, sizeof(inst->dyn));
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	return 0;
}

static void av1e_stop_streaming(struct vb2_queue *q)
{
	struct av1e_inst *inst = vb2_get_drv_priv(q);
	unsigned long flags;
	bool started;

	spin_lock_irqsave(&inst->buf_lock, flags);
	started = inst->started;
	inst->started = false;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	/* The FW is done with every buffer afterwards */
	if (started)
		av1e_session_stop(&inst->sess);

	av1e_return_buffers(inst, q, VB2_BUF_STATE_ERROR);
	if (started) {
		struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
		struct vb2_queue *other = V4L2_TYPE_IS_OUTPUT(q->type) ?
					  v4l2_m2m_get_dst_vq(ctx) : v4l2_m2m_get_src_vq(ctx);
		struct av1e_buf *buf, *tmp;
		LIST_HEAD(done);

		/* Frames of the other queue the FW had, they stay with the driver */
		spin_lock_irqsave(&inst->buf_lock, flags);
		if (V4L2_TYPE_IS_OUTPUT(other->type)) {
			list_splice_init(&inst->src_inflight, &done);
			inst->num_src_inflight = 0;
		} else {
			list_splice_init(&inst->dst_inflight, &done);
			inst->num_dst_inflight = 0;
		}
		spin_unlock_irqrestore(&inst->buf_lock, flags);

		list_for_each_entry_safe(buf, tmp, &done, list) {
			list_del_init(&buf->list);
			vb2_buffer_done(&buf->m2m.vb.vb2_buf, VB2_BUF_STATE_ERROR);
		}
	}

	spin_lock_irqsave(&inst->buf_lock, flags);
	inst->error = false;
	spin_unlock_irqrestore(&inst->buf_lock, flags);
}

static const struct vb2_ops av1e_vb2_ops = {
	.queue_setup = av1e_queue_setup,
	.buf_init = av1e_buf_init,
	.buf_prepare = av1e_buf_prepare,
	.buf_queue = av1e_buf_queue,
	.start_streaming = av1e_start_streaming,
	.stop_streaming = av1e_stop_streaming,
};

static int av1e_queue_init(void *priv, struct vb2_queue *src_vq, struct vb2_queue *dst_vq)
{
	struct av1e_inst *inst = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = inst;
	src_vq->buf_struct_size = sizeof(struct av1e_buf);
	src_vq->ops = &av1e_vb2_ops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &inst->lock;
	src_vq->dev = inst->core->dev;
	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = inst;
	dst_vq->buf_struct_size = sizeof(struct av1e_buf);
	dst_vq->ops = &av1e_vb2_ops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &inst->lock;
	dst_vq->dev = inst->core->dev;

	return vb2_queue_init(dst_vq);
}

static int av1e_querycap(struct file *filp, void *fh, struct v4l2_capability *cap)
{
	strscpy(cap->driver, AV1E_DRV_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Qualcomm AV1 encoder", sizeof(cap->card));

	return 0;
}

static int av1e_enum_fmt_vid_out(struct file *filp, void *fh, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_NV12;

	return 0;
}

static int av1e_enum_fmt_vid_cap(struct file *filp, void *fh, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_AV1;
	f->flags = V4L2_FMT_FLAG_COMPRESSED;

	return 0;
}

static int av1e_g_fmt(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	mutex_lock(&inst->lock);
	f->fmt.pix_mp = V4L2_TYPE_IS_OUTPUT(f->type) ? inst->fmt_src : inst->fmt_dst;
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_try_fmt_out(struct av1e_inst *inst, struct v4l2_format *f, u32 *width,
			    u32 *height)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	u32 min_w, max_w, min_h, max_h;
	int ret;

	av1e_dim_limits(inst->core, &min_w, &max_w, &min_h, &max_h);
	/* Clamp first, ALIGN() of a huge size wraps */
	*width = ALIGN(clamp(pix->width, min_w, max_w), 2);
	*height = ALIGN(clamp(pix->height, min_h, max_h), 2);

	ret = av1e_calc_fmt(inst, *width, *height, pix, NULL);
	if (ret)
		return ret;

	if (pix->colorspace == V4L2_COLORSPACE_DEFAULT)
		pix->colorspace = V4L2_COLORSPACE_REC709;
	pix->flags = 0;
	memset(pix->reserved, 0, sizeof(pix->reserved));

	return 0;
}

static void av1e_try_fmt_cap(struct av1e_inst *inst, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	u32 sizeimage = min_t(u32, pix->plane_fmt[0].sizeimage, AV1E_MAX_BITS_SIZE);

	*pix = inst->fmt_dst;
	/* Bigger than the FW minimum is fine, never smaller */
	pix->plane_fmt[0].sizeimage = max(sizeimage, inst->dst_min_size);
}

static int av1e_try_fmt_vid_out(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	u32 width, height;
	int ret;

	mutex_lock(&inst->lock);
	ret = av1e_try_fmt_out(inst, f, &width, &height);
	mutex_unlock(&inst->lock);

	return ret;
}

static int av1e_try_fmt_vid_cap(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	mutex_lock(&inst->lock);
	av1e_try_fmt_cap(inst, f);
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_s_fmt_vid_out(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	u32 width, height;
	int ret;

	mutex_lock(&inst->lock);
	if (vb2_is_busy(v4l2_m2m_get_src_vq(inst->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(inst->fh.m2m_ctx))) {
		ret = -EBUSY;
		goto unlock;
	}

	ret = av1e_try_fmt_out(inst, f, &width, &height);
	if (ret)
		goto unlock;

	inst->fmt_src.colorspace = pix->colorspace;
	inst->fmt_src.xfer_func = pix->xfer_func;
	inst->fmt_src.ycbcr_enc = pix->ycbcr_enc;
	inst->fmt_src.quantization = pix->quantization;
	ret = av1e_set_src_fmt(inst, width, height);
	if (!ret)
		*pix = inst->fmt_src;
unlock:
	mutex_unlock(&inst->lock);

	return ret;
}

static int av1e_s_fmt_vid_cap(struct file *filp, void *fh, struct v4l2_format *f)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	int ret = 0;

	mutex_lock(&inst->lock);
	if (vb2_is_busy(v4l2_m2m_get_dst_vq(inst->fh.m2m_ctx))) {
		ret = -EBUSY;
		goto unlock;
	}

	av1e_try_fmt_cap(inst, f);
	inst->fmt_dst = f->fmt.pix_mp;
unlock:
	mutex_unlock(&inst->lock);

	return ret;
}

static int av1e_enum_framesizes(struct file *filp, void *fh, struct v4l2_frmsizeenum *fsize)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	u32 min_w, max_w, min_h, max_h;

	if (fsize->index)
		return -EINVAL;

	if (fsize->pixel_format != V4L2_PIX_FMT_NV12 && fsize->pixel_format != V4L2_PIX_FMT_AV1)
		return -EINVAL;

	av1e_dim_limits(inst->core, &min_w, &max_w, &min_h, &max_h);
	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = min_w;
	fsize->stepwise.max_width = max_w;
	fsize->stepwise.step_width = 2;
	fsize->stepwise.min_height = min_h;
	fsize->stepwise.max_height = max_h;
	fsize->stepwise.step_height = 2;

	return 0;
}

static int av1e_open(struct file *filp)
{
	struct av1e_core *core = video_drvdata(filp);
	u32 min_w, max_w, min_h, max_h;
	struct av1e_inst *inst;
	int ret;

	ret = av1e_core_init(core);
	if (ret) {
		dev_err(core->dev, "core init failed %d\n", ret);
		return ret;
	}

	inst = kzalloc_obj(*inst);
	if (!inst)
		return -ENOMEM;

	inst->core = core;
	mutex_init(&inst->lock);
	spin_lock_init(&inst->buf_lock);
	INIT_LIST_HEAD(&inst->src_inflight);
	INIT_LIST_HEAD(&inst->dst_inflight);
	inst->timeperframe.numerator = 1;
	inst->timeperframe.denominator = AV1E_DEF_FPS;

	v4l2_fh_init(&inst->fh, video_devdata(filp));

	av1e_dim_limits(core, &min_w, &max_w, &min_h, &max_h);
	ret = av1e_set_src_fmt(inst, clamp(AV1E_DEF_WIDTH, min_w, max_w),
			       clamp(AV1E_DEF_HEIGHT, min_h, max_h));
	if (ret)
		goto err_fh_exit;

	inst->fh.m2m_ctx = v4l2_m2m_ctx_init(core->m2m_dev, inst, av1e_queue_init);
	if (IS_ERR(inst->fh.m2m_ctx)) {
		ret = PTR_ERR(inst->fh.m2m_ctx);
		goto err_fh_exit;
	}
	inst->fh.m2m_ctx->q_lock = &inst->lock;

	/* Last, the session callbacks use the m2m context */
	av1e_session_init(core, &inst->sess, &av1e_session_ops, inst);

	v4l2_fh_add(&inst->fh, filp);

	return 0;

err_fh_exit:
	v4l2_fh_exit(&inst->fh);
	mutex_destroy(&inst->lock);
	kfree(inst);

	return ret;
}

static int av1e_close(struct file *filp)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
	unsigned long flags;

	spin_lock_irqsave(&inst->buf_lock, flags);
	inst->closing = true;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	/* Waits for a running job and stops the session */
	mutex_lock(&inst->lock);
	v4l2_m2m_streamoff(filp, ctx, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	v4l2_m2m_streamoff(filp, ctx, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	mutex_unlock(&inst->lock);

	/* No session callback after this, the context can go */
	av1e_session_destroy(&inst->sess);

	mutex_lock(&inst->lock);
	v4l2_m2m_ctx_release(ctx);
	mutex_unlock(&inst->lock);

	v4l2_fh_del(&inst->fh, filp);
	v4l2_fh_exit(&inst->fh);
	mutex_destroy(&inst->lock);
	kfree(inst);

	return 0;
}

const struct v4l2_file_operations av1e_v4l2_file_ops = {
	.owner = THIS_MODULE,
	.open = av1e_open,
	.release = av1e_close,
	.unlocked_ioctl = video_ioctl2,
	.poll = v4l2_m2m_fop_poll,
	.mmap = v4l2_m2m_fop_mmap,
};

const struct v4l2_ioctl_ops av1e_v4l2_ioctl_ops_enc = {
	.vidioc_querycap = av1e_querycap,
	.vidioc_enum_fmt_vid_out = av1e_enum_fmt_vid_out,
	.vidioc_enum_fmt_vid_cap = av1e_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_out_mplane = av1e_g_fmt,
	.vidioc_g_fmt_vid_cap_mplane = av1e_g_fmt,
	.vidioc_try_fmt_vid_out_mplane = av1e_try_fmt_vid_out,
	.vidioc_try_fmt_vid_cap_mplane = av1e_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_out_mplane = av1e_s_fmt_vid_out,
	.vidioc_s_fmt_vid_cap_mplane = av1e_s_fmt_vid_cap,
	.vidioc_enum_framesizes = av1e_enum_framesizes,
	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
};
