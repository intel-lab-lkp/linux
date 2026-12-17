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
 *   V4L2_ENC_CMD_STOP		HFI_CMD_DRAIN
 *   STREAMOFF			HFI_CMD_STOP, HFI_CMD_CLOSE
 *
 * The OUTPUT queue takes linear NV12: Y plane of bytesperline x height
 * followed by the UV plane, both aligned as the firmware requires. The
 * CAPTURE queue returns one AV1 temporal unit (OBU stream, "Section 5" low
 * overhead format) per buffer.
 */

#include <linux/dma-buf.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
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

/* Used when the FW reports no bitrate limit in HFI_PROP_CODEC_CAPS */
#define AV1E_DEF_MAX_BITRATE		160000000

/* Room for the temporal delimiter and sequence header added by the driver */
#define AV1E_BITS_HEADROOM		4096

/* Upper bound for a user supplied CAPTURE sizeimage */
#define AV1E_MAX_BITS_SIZE		SZ_32M

/* OUTPUT buffer flags handed to the CAPTURE buffer with the same timestamp */
#define AV1E_TS_META_FLAGS		(V4L2_BUF_FLAG_TIMECODE | V4L2_BUF_FLAG_TSTAMP_SRC_MASK)

/* Frames queued to the FW per session */
#define AV1E_MAX_INFLIGHT		8

/* HFI_INPUT_NOT_RELEASED: the FW has not released the input buffer */
#define AV1E_INPUT_NOT_RELEASED		0xffffffff

/* AV1 spec 6.2.2 obu_type */
#define AV1_OBU_SEQUENCE_HEADER		1
#define AV1_OBU_TEMPORAL_DELIMITER	2

struct av1e_buf {
	struct v4l2_m2m_buffer m2m;
	struct list_head list;
	u32 daddr;
	u32 tag;
};

/*
 * OUTPUT buffer metadata the FW does not carry, matched on the timestamp.
 * @tag is the frame tag, 0 once the slot is used.
 */
struct av1e_ts_meta {
	u64 ts;
	u32 tag;
	u32 flags;
	struct v4l2_timecode tc;
};

/*
 * struct av1e_inst - one open file
 *
 * @lock: serialises the ioctls.
 *	It is the vb2 queue lock as well.
 * @buf_lock: protects the in-flight lists and the state flags, which are
 *	touched from device_run, the IRQ thread and the ioctls.
 * @rate_ctrls: BITRATE and BITRATE_PEAK, a cluster so that the peak is
 *	never below the bitrate.
 * @in_width/@in_height: OUTPUT format size, the height is the aligned Y
 *	scanline count.
 *	It is the crop bounds, @crop is what gets encoded.
 * @dst_min_size: CAPTURE sizeimage the FW needs for the OUTPUT format.
 * @submitting: device_run calls between taking buffers and queuing them.
 * @drain_pending: V4L2_ENC_CMD_STOP seen, DRAIN not sent yet.
 * @drain_left: OUTPUT buffers queued before V4L2_ENC_CMD_STOP and not run
 *	yet. Later ones wait until the encoder resumes.
 * @drain_sent: DRAIN sent, waiting for its response.
 * @stopped: drain completed, nothing is run until V4L2_ENC_CMD_START.
 * @last_pending: drain completed with no CAPTURE buffer for FLAG_LAST.
 * @closing: release in progress, no new job is started.
 *	The IRQ thread must not queue @work either.
 * @ts_meta: flags and timecode of the last submitted OUTPUT buffers,
 *	@ts_meta_idx is the next slot.
 */
struct av1e_inst {
	struct v4l2_fh fh;
	struct av1e_core *core;
	struct mutex lock;		/* see @lock */
	spinlock_t buf_lock;		/* see @buf_lock */
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *rate_ctrls[2];
	struct av1e_session sess;
	struct work_struct work;

	struct v4l2_pix_format_mplane fmt_src;
	struct v4l2_pix_format_mplane fmt_dst;
	u32 dst_min_size;
	u32 in_width;
	u32 in_height;
	struct v4l2_rect crop;
	struct v4l2_fract timeperframe;

	enum av1e_rc_mode rc_mode;
	u32 bitrate;
	u32 peak_bitrate;
	u32 gop_size;
	u32 b_frames;
	u32 level;

	struct av1e_dyn_props dyn;
	struct list_head src_inflight;
	struct list_head dst_inflight;
	u32 num_src_inflight;
	u32 num_dst_inflight;
	u32 submitting;
	u32 tag;
	u32 sequence_out;
	u32 sequence_cap;
	bool started;
	bool drain_pending;
	u32 drain_left;
	bool drain_sent;
	bool stopped;
	bool last_pending;
	bool error;
	bool closing;
	struct av1e_ts_meta ts_meta[VIDEO_MAX_FRAME];
	u32 ts_meta_idx;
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
		.gop_size = inst->gop_size,
		.max_b_frames = inst->b_frames,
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

static void av1e_queue_work(struct av1e_inst *inst)
{
	unsigned long flags;

	spin_lock_irqsave(&inst->buf_lock, flags);
	/* Freezable, a drain is not sent while the system suspends */
	if (!inst->closing)
		queue_work(system_freezable_wq, &inst->work);
	spin_unlock_irqrestore(&inst->buf_lock, flags);
}

static struct av1e_buf *av1e_find_buf(struct list_head *head, u32 daddr, u32 tag, bool by_tag)
{
	struct av1e_buf *buf;

	list_for_each_entry(buf, head, list) {
		if (by_tag ? buf->tag == tag : buf->daddr == daddr)
			return buf;
	}

	return NULL;
}

/* The OUTPUT buffer by its Y address, as av1e_device_run() sent it */
static struct av1e_buf *av1e_find_src(struct av1e_inst *inst, u32 y_addr)
{
	struct av1e_buf *buf;

	list_for_each_entry(buf, &inst->src_inflight, list) {
		if (buf->daddr + buf->m2m.vb.vb2_buf.planes[0].data_offset == y_addr)
			return buf;
	}

	return NULL;
}

/* Total length of the OBU at @p including header and size, 0 if unknown */
static u32 av1e_obu_len(const u8 *p, u32 len)
{
	u32 hdr = 1, i;
	u64 size = 0;

	if (!len || !(p[0] & 0x02))
		return 0;

	if (p[0] & 0x04)
		hdr++;

	for (i = 0; i < 8; i++) {
		if (hdr + i >= len)
			return 0;
		size |= (u64)(p[hdr + i] & 0x7f) << (7 * i);
		if (!(p[hdr + i] & 0x80))
			break;
	}

	if (i == 8 || hdr + i + 1 + size > len)
		return 0;

	return hdr + i + 1 + size;
}

static u8 av1e_obu_type(const u8 *p)
{
	return (p[0] >> 3) & 0xf;
}

static const u8 av1e_td_obu[] = { 0x12, 0x00 };

/*
 * CPU access to a CAPTURE buffer. An imported DMABUF is bracketed so the
 * exporter can sync caches. Returns the mapping, NULL if there is none.
 */
static u8 *av1e_cap_begin_cpu(struct av1e_inst *inst, struct vb2_buffer *vb,
			      enum dma_data_direction dir)
{
	struct dma_buf *dbuf = NULL;
	u8 *vaddr;
	int ret;

	if (vb->memory == VB2_MEMORY_DMABUF)
		dbuf = vb->planes[0].dbuf;

	if (dbuf) {
		ret = dma_buf_begin_cpu_access(dbuf, dir);
		if (ret) {
			dev_err_ratelimited(inst->core->dev,
					    "session %u: CAPTURE %u CPU access failed %d\n",
					    inst->sess.id, vb->index, ret);
			return NULL;
		}
	}

	vaddr = vb2_plane_vaddr(vb, 0);
	if (!vaddr) {
		dev_err_ratelimited(inst->core->dev, "session %u: CAPTURE %u has no mapping\n",
				    inst->sess.id, vb->index);
		if (dbuf)
			dma_buf_end_cpu_access(dbuf, dir);
	}

	return vaddr;
}

static void av1e_cap_end_cpu(struct vb2_buffer *vb, enum dma_data_direction dir)
{
	if (vb->memory == VB2_MEMORY_DMABUF)
		dma_buf_end_cpu_access(vb->planes[0].dbuf, dir);
}

/*
 * Build the AV1 stream from the FW output: every temporal unit starts with a
 * temporal delimiter and a key frame carries the sequence header returned by
 * HFI_CMD_SESSION_GET_SEQ_HEADER, unless the FW already put them in. The
 * result is moved to the start of the buffer. Returns the new length, 0 if
 * the headers don't fit.
 *
 * The headers can't be written in front of the frame at submit: the FW
 * starts its output at the output offset with a temporal delimiter of its
 * own, which would split the frame from them into a second temporal unit.
 */
static u32 av1e_fixup_bitstream(struct av1e_inst *inst, u8 *base, u32 cap, u32 offset,
				u32 len, bool key)
{
	struct av1e_seq_hdr *seq = &inst->sess.seq_hdr;
	u32 td_len = 0, seq_len = 0, seq_skip = 0, hdr_len, payload, total;
	const u8 *seq_data = seq->buff.kva;
	u8 *data = base + offset;
	bool has_seq = false;

	if (!len)
		return 0;

	dev_dbg(inst->core->dev, "session %u: fw output %u bytes at %u: %*ph\n",
		inst->sess.id, len, offset, (int)min_t(u32, len, 16), data);

	/* Keep a FW temporal delimiter of any length, the size can be padded */
	if (av1e_obu_type(data) == AV1_OBU_TEMPORAL_DELIMITER)
		td_len = av1e_obu_len(data, len);

	if (len > td_len)
		has_seq = av1e_obu_type(data + td_len) == AV1_OBU_SEQUENCE_HEADER;

	if (key && !has_seq && seq_data) {
		seq_len = READ_ONCE(seq->len);
		if (seq_len && av1e_obu_type(seq_data) == AV1_OBU_TEMPORAL_DELIMITER)
			seq_skip = av1e_obu_len(seq_data, seq_len);
		seq_len = seq_len > seq_skip ? seq_len - seq_skip : 0;
	}

	payload = len - td_len;
	hdr_len = td_len ?: sizeof(av1e_td_obu);
	total = hdr_len + seq_len + payload;
	if (total > cap) {
		dev_warn_ratelimited(inst->core->dev,
				     "session %u: no room for OBU headers (%u > %u)\n",
				     inst->sess.id, total, cap);
		return 0;
	}

	/* The FW TD lands below its payload, so it moves first */
	if (td_len)
		memmove(base, data, td_len);
	memmove(base + total - payload, data + td_len, payload);
	if (!td_len)
		memcpy(base, av1e_td_obu, sizeof(av1e_td_obu));
	if (seq_len)
		memcpy(base + hdr_len, seq_data + seq_skip, seq_len);

	return total;
}

/*
 * Run av1e_fixup_bitstream() on the CAPTURE buffer. Returns the payload, 0 if
 * the buffer can't be accessed by the CPU.
 */
static u32 av1e_finish_bitstream(struct av1e_inst *inst, struct vb2_v4l2_buffer *vbuf, u32 cap,
				 u32 offset, u32 len, bool key)
{
	struct vb2_buffer *vb = &vbuf->vb2_buf;
	u8 *vaddr;

	vaddr = av1e_cap_begin_cpu(inst, vb, DMA_BIDIRECTIONAL);
	if (!vaddr)
		return 0;

	len = av1e_fixup_bitstream(inst, vaddr, cap, offset, len, key);
	av1e_cap_end_cpu(vb, DMA_BIDIRECTIONAL);

	return len;
}

/*
 * The FW may reorder frames, so look the OUTPUT buffer up by its timestamp.
 * Timestamps need not be unique: the slot with the frame tag as well wins,
 * else the oldest unused one with the timestamp. Called with buf_lock held.
 */
static void av1e_copy_ts_meta(struct av1e_inst *inst, struct vb2_v4l2_buffer *vbuf, u64 ts,
			      u32 tag)
{
	struct av1e_ts_meta *meta, *best = NULL;
	u32 i;

	vbuf->flags &= ~AV1E_TS_META_FLAGS;
	memset(&vbuf->timecode, 0, sizeof(vbuf->timecode));

	for (i = 0; i < ARRAY_SIZE(inst->ts_meta); i++) {
		meta = &inst->ts_meta[i];
		if (!meta->tag || meta->ts != ts)
			continue;
		if (meta->tag == tag) {
			best = meta;
			break;
		}
		if (!best || (s32)(meta->tag - best->tag) < 0)
			best = meta;
	}

	if (best) {
		vbuf->flags |= best->flags;
		vbuf->timecode = best->tc;
		best->tag = 0;
	}
}

static void av1e_frame_done(struct av1e_session *sess,
			    const struct av1e_hfi_cmd_encode_frame_done *done, bool error)
{
	struct av1e_inst *inst = sess->priv;
	struct av1e_buf *src = NULL, *dst = NULL;
	enum vb2_buffer_state state;
	u32 released, len;
	unsigned long flags;
	bool key, miss = false;

	/* Slot 1 is Y and slot 3 UV, slot 0 (metadata) is not sent */
	if (done->input_released[1] != AV1E_INPUT_NOT_RELEASED)
		released = done->input_released[1];
	else if (done->input_released[3] != AV1E_INPUT_NOT_RELEASED)
		released = done->input_released[3] - sess->yuv_req.size[1];
	else
		released = AV1E_INPUT_NOT_RELEASED;

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (done->output_buffer) {
		dst = av1e_find_buf(&inst->dst_inflight, done->output_buffer, 0, false);
		if (dst) {
			list_del_init(&dst->list);
			inst->num_dst_inflight--;
			av1e_copy_ts_meta(inst, &dst->m2m.vb,
					  ((u64)done->pts_hi << 32) | done->pts_lo, done->tag);
		}
	}

	if (released != AV1E_INPUT_NOT_RELEASED) {
		src = av1e_find_src(inst, released);
		if (!src) {
			miss = true;
			src = av1e_find_buf(&inst->src_inflight, 0, done->tag, true);
		}
		if (src) {
			list_del_init(&src->list);
			inst->num_src_inflight--;
		}
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	dev_dbg(inst->core->dev,
		"session %u: done tag %u pic 0x%x out 0x%x+%u len %u in 0x%x skip %u err %d\n",
		sess->id, done->tag, done->picture_type, done->output_buffer, done->start_offset,
		done->output_len, released, done->skip_frame, error);

	if (done->output_buffer && !dst)
		dev_warn_ratelimited(inst->core->dev, "session %u: unknown output 0x%x\n",
				     sess->id, done->output_buffer);
	if (miss)
		dev_warn_ratelimited(inst->core->dev, "session %u: unknown input 0x%x, tag %u\n",
				     sess->id, released, done->tag);

	state = error ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE;

	if (src) {
		src->m2m.vb.sequence = inst->sequence_out++;
		vb2_buffer_done(&src->m2m.vb.vb2_buf, state);
	}

	if (dst) {
		struct vb2_v4l2_buffer *vbuf = &dst->m2m.vb;
		u32 cap = vb2_plane_size(&vbuf->vb2_buf, 0);

		key = done->picture_type & (HFI_PICTURE_TYPE_IDR | HFI_PICTURE_TYPE_I);
		len = done->output_len;
		if (error) {
			len = 0;
		} else if ((u64)done->start_offset + len > cap) {
			dev_warn_ratelimited(inst->core->dev,
					     "session %u: output %u+%u past the %u byte buffer\n",
					     sess->id, done->start_offset, len, cap);
			len = 0;
			state = VB2_BUF_STATE_ERROR;
		}

		vbuf->vb2_buf.planes[0].data_offset = 0;
		if (len) {
			len = av1e_finish_bitstream(inst, vbuf, cap, done->start_offset, len, key);
			if (!len)
				state = VB2_BUF_STATE_ERROR;
		}

		vb2_set_plane_payload(&vbuf->vb2_buf, 0, len);
		vbuf->flags &= ~(V4L2_BUF_FLAG_KEYFRAME | V4L2_BUF_FLAG_PFRAME |
				 V4L2_BUF_FLAG_BFRAME);
		/* A skipped frame (no output) is neither */
		if (len && key)
			vbuf->flags |= V4L2_BUF_FLAG_KEYFRAME;
		else if (len && (done->picture_type & HFI_PICTURE_TYPE_B))
			vbuf->flags |= V4L2_BUF_FLAG_BFRAME;
		else if (len)
			vbuf->flags |= V4L2_BUF_FLAG_PFRAME;
		vbuf->vb2_buf.timestamp = ((u64)done->pts_hi << 32) | done->pts_lo;
		vbuf->field = V4L2_FIELD_NONE;
		vbuf->sequence = inst->sequence_cap++;
		vb2_buffer_done(&vbuf->vb2_buf, state);
	}

	av1e_queue_work(inst);
}

static void av1e_signal_last(struct av1e_inst *inst, struct vb2_v4l2_buffer *vbuf)
{
	static const struct v4l2_event eos = { .type = V4L2_EVENT_EOS };

	vb2_set_plane_payload(&vbuf->vb2_buf, 0, 0);
	vbuf->field = V4L2_FIELD_NONE;
	vbuf->sequence = inst->sequence_cap++;
	vbuf->flags |= V4L2_BUF_FLAG_LAST;

	/* Queued first, so the event is there when the LAST buffer can be dequeued */
	v4l2_event_queue_fh(&inst->fh, &eos);
	vb2_buffer_done(&vbuf->vb2_buf, VB2_BUF_STATE_DONE);
}

static void av1e_drain_done(struct av1e_session *sess)
{
	struct av1e_inst *inst = sess->priv;
	struct vb2_v4l2_buffer *vbuf;
	unsigned long flags;

	spin_lock_irqsave(&inst->buf_lock, flags);
	/* Late, a STREAMOFF since then has ended the drain */
	if (!inst->drain_sent) {
		spin_unlock_irqrestore(&inst->buf_lock, flags);
		return;
	}
	inst->drain_sent = false;
	inst->stopped = true;
	vbuf = v4l2_m2m_dst_buf_remove(inst->fh.m2m_ctx);
	if (!vbuf)
		inst->last_pending = true;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	dev_dbg(inst->core->dev, "session %u: drained\n", sess->id);

	if (vbuf)
		av1e_signal_last(inst, vbuf);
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
	.frame_done = av1e_frame_done,
	.drain_done = av1e_drain_done,
	.error = av1e_session_err,
};

/* Every frame before V4L2_ENC_CMD_STOP is queued, the DRAIN goes next */
static bool av1e_at_drain(struct av1e_inst *inst)
{
	return inst->drain_pending && !inst->drain_left;
}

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
		!inst->drain_sent && !inst->stopped && !av1e_at_drain(inst) &&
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
	struct av1e_ts_meta *meta;
	unsigned long flags;
	bool queue_work;
	int ret;

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (!inst->started || inst->drain_sent || inst->stopped || inst->error ||
	    av1e_at_drain(inst)) {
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
	inst->submitting++;
	if (inst->drain_pending)
		inst->drain_left--;
	dyn = inst->dyn;
	memset(&inst->dyn, 0, sizeof(inst->dyn));
	meta = &inst->ts_meta[inst->ts_meta_idx++ % ARRAY_SIZE(inst->ts_meta)];
	meta->ts = src_vb->vb2_buf.timestamp;
	meta->tag = src->tag;
	meta->flags = src_vb->flags & AV1E_TS_META_FLAGS;
	meta->tc = src_vb->timecode;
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
	inst->submitting--;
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
	queue_work = inst->drain_pending;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	if (queue_work)
		av1e_queue_work(inst);
finish:
	v4l2_m2m_job_finish(inst->core->m2m_dev, ctx);
}

/*
 * Re-scheduling. Runs from a work item so that neither the IRQ thread nor the
 * device_run path sends commands with each other's locks.
 *
 * Starts the drain too, once every frame before it is queued.
 */
static void av1e_work(struct work_struct *work)
{
	struct av1e_inst *inst = container_of(work, struct av1e_inst, work);
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
	unsigned long flags;
	bool drain = false;
	int ret;

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (inst->started && av1e_at_drain(inst) && !inst->submitting) {
		inst->drain_pending = false;
		inst->drain_sent = true;
		drain = true;
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	if (drain) {
		ret = av1e_session_drain(&inst->sess);
		if (ret) {
			dev_err(inst->core->dev, "session %u: drain failed %d\n", inst->sess.id,
				ret);
			spin_lock_irqsave(&inst->buf_lock, flags);
			inst->drain_sent = false;
			spin_unlock_irqrestore(&inst->buf_lock, flags);
			WRITE_ONCE(inst->error, true);
			vb2_queue_error(v4l2_m2m_get_src_vq(ctx));
			vb2_queue_error(v4l2_m2m_get_dst_vq(ctx));
		}
	}

	v4l2_m2m_try_schedule(ctx);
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
	unsigned long flags;
	bool last = false;

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (!V4L2_TYPE_IS_OUTPUT(vb->type) && inst->last_pending) {
		inst->last_pending = false;
		last = true;
	} else {
		/* Under buf_lock: av1e_drain_done() takes it or sets last_pending */
		v4l2_m2m_buf_queue(inst->fh.m2m_ctx, vbuf);
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	if (last)
		av1e_signal_last(inst, vbuf);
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
	p->level = inst->level;
	p->tier = HFI_AV1_TIER_MAIN;
	p->frame_rate = av1e_fps_q16(&inst->timeperframe);
	if (caps->max_frame_rate)
		p->frame_rate = min(p->frame_rate, caps->max_frame_rate);
	p->quality_vs_speed = 50;
	p->low_power = false;
	p->max_b_frames = inst->b_frames;
	p->gop_size = inst->gop_size;
	p->secure = false;
	p->rc_mode = inst->rc_mode;
	p->bitrate = inst->bitrate;
	p->peak_bitrate = inst->peak_bitrate;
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

/* Controls that go into the FW session at start, -EBUSY while it runs */
static const u32 av1e_static_ctrls[] = {
	V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
	V4L2_CID_MPEG_VIDEO_BITRATE_PEAK,
	V4L2_CID_MPEG_VIDEO_GOP_SIZE,
	V4L2_CID_MPEG_VIDEO_B_FRAMES,
	V4L2_CID_MPEG_VIDEO_AV1_PROFILE,
	V4L2_CID_MPEG_VIDEO_AV1_LEVEL,
};

/* Under inst->lock, the handler lock, so no v4l2_ctrl_find() */
static void av1e_grab_ctrls(struct av1e_inst *inst, bool grab)
{
	struct v4l2_ctrl *ctrl;
	int i;

	list_for_each_entry(ctrl, &inst->ctrl_handler.ctrls, node) {
		for (i = 0; i < ARRAY_SIZE(av1e_static_ctrls); i++) {
			if (ctrl->id == av1e_static_ctrls[i])
				__v4l2_ctrl_grab(ctrl, grab);
		}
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
		/* Encoding resumes after a drain, CAPTURE dequeues past the LAST buffer */
		vb2_clear_last_buffer_dequeued(other);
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
	inst->drain_pending = false;
	inst->drain_sent = false;
	inst->stopped = false;
	inst->last_pending = false;
	inst->tag = 0;
	memset(&inst->dyn, 0, sizeof(inst->dyn));
	memset(inst->ts_meta, 0, sizeof(inst->ts_meta));
	inst->ts_meta_idx = 0;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	av1e_grab_ctrls(inst, true);

	return 0;
}

static void av1e_stop_streaming(struct vb2_queue *q)
{
	struct av1e_inst *inst = vb2_get_drv_priv(q);
	struct vb2_v4l2_buffer *vbuf = NULL;
	unsigned long flags;
	bool started, draining;

	spin_lock_irqsave(&inst->buf_lock, flags);
	started = inst->started;
	draining = inst->drain_pending || inst->drain_sent;
	inst->started = false;
	inst->drain_pending = false;
	inst->drain_sent = false;
	inst->last_pending = false;
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	/* The FW is done with every buffer afterwards */
	if (started) {
		av1e_session_stop(&inst->sess);
		av1e_grab_ctrls(inst, false);
	}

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
	inst->stopped = false;
	inst->error = false;
	/* STREAMOFF(OUTPUT) ends a drain at once, the next CAPTURE buffer is LAST */
	if (draining && V4L2_TYPE_IS_OUTPUT(q->type)) {
		vbuf = v4l2_m2m_dst_buf_remove(inst->fh.m2m_ctx);
		if (!vbuf)
			inst->last_pending = true;
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);

	if (vbuf)
		av1e_signal_last(inst, vbuf);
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

/*
 * Called for the BITRATE cluster whichever of the two was set, with both
 * new values. A peak raised here is committed with the bitrate.
 */
static int av1e_try_ctrl(struct v4l2_ctrl *ctrl)
{
	struct av1e_inst *inst = container_of(ctrl->handler, struct av1e_inst, ctrl_handler);
	struct v4l2_ctrl *peak = inst->rate_ctrls[1];

	if (ctrl->id == V4L2_CID_MPEG_VIDEO_BITRATE && peak->val < ctrl->val)
		peak->val = ctrl->val;

	return 0;
}

static int av1e_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct av1e_inst *inst = container_of(ctrl->handler, struct av1e_inst, ctrl_handler);
	unsigned long flags;

	switch (ctrl->id) {
	case V4L2_CID_MPEG_VIDEO_BITRATE_MODE:
		inst->rc_mode = ctrl->val == V4L2_MPEG_VIDEO_BITRATE_MODE_CBR ?
				AV1E_RC_CBR : AV1E_RC_PEAK_CONSTRAINED_VBR;
		break;
	case V4L2_CID_MPEG_VIDEO_BITRATE:
		/* The cluster master, BITRATE_PEAK is set with it */
		inst->bitrate = ctrl->val;
		inst->peak_bitrate = inst->rate_ctrls[1]->val;
		spin_lock_irqsave(&inst->buf_lock, flags);
		if (inst->started) {
			inst->dyn.bitrate = ctrl->val;
			inst->dyn.bitrate_chng = true;
		}
		spin_unlock_irqrestore(&inst->buf_lock, flags);
		break;
	case V4L2_CID_MPEG_VIDEO_GOP_SIZE:
		inst->gop_size = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_B_FRAMES:
		inst->b_frames = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_AV1_PROFILE:
		break;
	case V4L2_CID_MPEG_VIDEO_AV1_LEVEL:
		/* V4L2 and HFI number the AV1 levels the same, 2.0 = 0 */
		inst->level = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME:
		spin_lock_irqsave(&inst->buf_lock, flags);
		inst->dyn.inject_key_frame = true;
		spin_unlock_irqrestore(&inst->buf_lock, flags);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct v4l2_ctrl_ops av1e_ctrl_ops = {
	.try_ctrl = av1e_try_ctrl,
	.s_ctrl = av1e_s_ctrl,
};

static int av1e_init_ctrls(struct av1e_inst *inst)
{
	const struct av1e_codec_caps *caps = &inst->core->caps;
	struct v4l2_ctrl_handler *hdl = &inst->ctrl_handler;
	u32 max_bitrate = caps->max_bit_rate ?: AV1E_DEF_MAX_BITRATE;
	u32 max_peak = caps->max_peak_bit_rate ?: max_bitrate;
	u8 max_level = V4L2_MPEG_VIDEO_AV1_LEVEL_7_3;
	u8 def_level = V4L2_MPEG_VIDEO_AV1_LEVEL_5_1;

	/* The peak sent is at least the bitrate, so it bounds the bitrate too */
	max_bitrate = min(max_bitrate, max_peak);
	if (caps->max_level && caps->max_level < max_level)
		max_level = caps->max_level;
	def_level = min(def_level, max_level);

	v4l2_ctrl_handler_init(hdl, 9);
	/* S_CTRL waits for STREAMON, which sends the controls and grabs them */
	hdl->lock = &inst->lock;

	v4l2_ctrl_new_std_menu(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
			       V4L2_MPEG_VIDEO_BITRATE_MODE_CBR,
			       ~(BIT(V4L2_MPEG_VIDEO_BITRATE_MODE_VBR) |
				 BIT(V4L2_MPEG_VIDEO_BITRATE_MODE_CBR)),
			       V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
	inst->rate_ctrls[0] = v4l2_ctrl_new_std(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_BITRATE,
						1, max_bitrate, 1,
						min_t(u32, AV1E_DEF_BITRATE, max_bitrate));
	inst->rate_ctrls[1] = v4l2_ctrl_new_std(hdl, &av1e_ctrl_ops,
						V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, 1, max_peak, 1,
						min_t(u32, 2 * AV1E_DEF_BITRATE, max_peak));
	v4l2_ctrl_new_std(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_GOP_SIZE, 1, S32_MAX, 1,
			  AV1E_DEF_GOP);
	/* B-frames are not supported, the FW is kept at P frames only */
	v4l2_ctrl_new_std(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_B_FRAMES, 0, 0, 1, 0);
	v4l2_ctrl_new_std_menu(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_AV1_PROFILE,
			       V4L2_MPEG_VIDEO_AV1_PROFILE_MAIN,
			       ~BIT(V4L2_MPEG_VIDEO_AV1_PROFILE_MAIN),
			       V4L2_MPEG_VIDEO_AV1_PROFILE_MAIN);
	v4l2_ctrl_new_std_menu(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_AV1_LEVEL, max_level, 0,
			       def_level);
	v4l2_ctrl_new_std(hdl, &av1e_ctrl_ops, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0, 0, 0, 0);
	/* Read only, one OUTPUT buffer is enough to encode */
	v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, 1, 1, 1, 1);

	if (hdl->error) {
		int ret = hdl->error;

		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	v4l2_ctrl_cluster(ARRAY_SIZE(inst->rate_ctrls), inst->rate_ctrls);

	/* Takes the defaults into inst */
	return v4l2_ctrl_handler_setup(hdl);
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

static int av1e_g_selection(struct file *filp, void *fh, struct v4l2_selection *s)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	if (s->type != V4L2_BUF_TYPE_VIDEO_OUTPUT)
		return -EINVAL;

	mutex_lock(&inst->lock);
	switch (s->target) {
	case V4L2_SEL_TGT_CROP:
		s->r = inst->crop;
		break;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		s->r.left = 0;
		s->r.top = 0;
		s->r.width = inst->in_width;
		s->r.height = inst->in_height;
		break;
	default:
		mutex_unlock(&inst->lock);
		return -EINVAL;
	}
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_s_selection(struct file *filp, void *fh, struct v4l2_selection *s)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	u32 min_w, max_w, min_h, max_h;
	int ret = 0;

	if (s->type != V4L2_BUF_TYPE_VIDEO_OUTPUT || s->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;

	av1e_dim_limits(inst->core, &min_w, &max_w, &min_h, &max_h);

	mutex_lock(&inst->lock);
	/* The crop sets the CAPTURE size, as S_FMT it waits for the CAPTURE buffers to go */
	if (vb2_is_streaming(v4l2_m2m_get_src_vq(inst->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(inst->fh.m2m_ctx))) {
		ret = -EBUSY;
		goto unlock;
	}

	/* The FW encodes from the top left corner of the input */
	s->r.left = 0;
	s->r.top = 0;
	/* Clamp first, ALIGN() of a huge size wraps. The input size is even */
	s->r.width = ALIGN(clamp(s->r.width, min(min_w, inst->in_width), inst->in_width), 2);
	s->r.height = ALIGN(clamp(s->r.height, min(min_h, inst->in_height), inst->in_height), 2);
	inst->crop = s->r;
	inst->fmt_dst.width = s->r.width;
	inst->fmt_dst.height = s->r.height;
unlock:
	mutex_unlock(&inst->lock);

	return ret;
}

static int av1e_g_parm(struct file *filp, void *fh, struct v4l2_streamparm *a)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);

	if (a->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return -EINVAL;

	mutex_lock(&inst->lock);
	a->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
	a->parm.output.timeperframe = inst->timeperframe;
	mutex_unlock(&inst->lock);

	return 0;
}

static int av1e_s_parm(struct file *filp, void *fh, struct v4l2_streamparm *a)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	struct v4l2_fract *tpf = &a->parm.output.timeperframe;
	u32 max_q16 = inst->core->caps.max_frame_rate;
	unsigned long flags;
	u32 q16;

	if (a->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return -EINVAL;

	if (!tpf->numerator || !tpf->denominator) {
		tpf->numerator = 1;
		tpf->denominator = AV1E_DEF_FPS;
	}

	/* Report back the rate the FW gets, 1 fps up to the FW limit */
	q16 = av1e_fps_q16(tpf);
	if (q16 < 1 << 16) {
		tpf->numerator = 1;
		tpf->denominator = 1;
		q16 = 1 << 16;
	} else if (max_q16 && q16 > max_q16) {
		tpf->numerator = 1 << 16;
		tpf->denominator = max_q16;
		q16 = max_q16;
	}

	mutex_lock(&inst->lock);
	inst->timeperframe = *tpf;
	a->parm.output.capability = V4L2_CAP_TIMEPERFRAME;

	spin_lock_irqsave(&inst->buf_lock, flags);
	if (inst->started) {
		inst->dyn.frame_rate = q16;
		inst->dyn.frame_rate_chng = true;
	}
	spin_unlock_irqrestore(&inst->buf_lock, flags);
	mutex_unlock(&inst->lock);

	return 0;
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

/* HFI_CMD_DRAIN for STOP, resume after a drain for START */
static int av1e_encoder_cmd(struct file *filp, void *fh, struct v4l2_encoder_cmd *ec)
{
	struct av1e_inst *inst = av1e_file_to_inst(filp);
	struct v4l2_m2m_ctx *ctx = inst->fh.m2m_ctx;
	unsigned long flags;
	bool schedule = false;
	int ret;

	ret = v4l2_m2m_ioctl_try_encoder_cmd(filp, fh, ec);
	if (ret)
		return ret;

	mutex_lock(&inst->lock);
	spin_lock_irqsave(&inst->buf_lock, flags);
	/* A failed DRAIN leaves drain_sent set, STREAMOFF resets the session */
	if (inst->started && READ_ONCE(inst->error))
		ret = -EIO;
	else if (inst->drain_pending || inst->drain_sent)
		ret = -EBUSY;
	if (ret)
		goto unlock;

	switch (ec->cmd) {
	case V4L2_ENC_CMD_STOP:
		if (inst->started && !inst->stopped) {
			inst->drain_pending = true;
			inst->drain_left = v4l2_m2m_num_src_bufs_ready(ctx);
			schedule = true;
		}
		break;
	case V4L2_ENC_CMD_START:
		if (inst->stopped) {
			inst->stopped = false;
			inst->last_pending = false;
			vb2_clear_last_buffer_dequeued(v4l2_m2m_get_dst_vq(ctx));
			schedule = true;
		}
		break;
	}
unlock:
	spin_unlock_irqrestore(&inst->buf_lock, flags);
	mutex_unlock(&inst->lock);

	if (schedule)
		av1e_queue_work(inst);

	return ret;
}

static int av1e_subscribe_event(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_EOS:
		return v4l2_event_subscribe(fh, sub, 2, NULL);
	case V4L2_EVENT_CTRL:
		return v4l2_ctrl_subscribe_event(fh, sub);
	default:
		return -EINVAL;
	}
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
	INIT_WORK(&inst->work, av1e_work);
	inst->timeperframe.numerator = 1;
	inst->timeperframe.denominator = AV1E_DEF_FPS;

	v4l2_fh_init(&inst->fh, video_devdata(filp));

	ret = av1e_init_ctrls(inst);
	if (ret)
		goto err_fh_exit;
	inst->fh.ctrl_handler = &inst->ctrl_handler;

	av1e_dim_limits(core, &min_w, &max_w, &min_h, &max_h);
	ret = av1e_set_src_fmt(inst, clamp(AV1E_DEF_WIDTH, min_w, max_w),
			       clamp(AV1E_DEF_HEIGHT, min_h, max_h));
	if (ret)
		goto err_ctrls;

	inst->fh.m2m_ctx = v4l2_m2m_ctx_init(core->m2m_dev, inst, av1e_queue_init);
	if (IS_ERR(inst->fh.m2m_ctx)) {
		ret = PTR_ERR(inst->fh.m2m_ctx);
		goto err_ctrls;
	}
	inst->fh.m2m_ctx->q_lock = &inst->lock;

	/* Last, the session callbacks use the m2m context */
	av1e_session_init(core, &inst->sess, &av1e_session_ops, inst);

	v4l2_fh_add(&inst->fh, filp);

	return 0;

err_ctrls:
	v4l2_ctrl_handler_free(&inst->ctrl_handler);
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
	cancel_work_sync(&inst->work);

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
	v4l2_ctrl_handler_free(&inst->ctrl_handler);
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
	.vidioc_g_selection = av1e_g_selection,
	.vidioc_s_selection = av1e_s_selection,
	.vidioc_g_parm = av1e_g_parm,
	.vidioc_s_parm = av1e_s_parm,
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
	.vidioc_try_encoder_cmd = v4l2_m2m_ioctl_try_encoder_cmd,
	.vidioc_encoder_cmd = av1e_encoder_cmd,
	.vidioc_subscribe_event = av1e_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};
