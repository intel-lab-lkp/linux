// SPDX-License-Identifier: GPL-2.0-only

#include <linux/kfifo.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mtk-vcp.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "mtk-vcp-vdec-h264.h"

#define VDEC_MIN_DIMENSION	64
#define VDEC_MAX_DIMENSION	4096
#define VDEC_MAX_BUFFERS	MTK_VCP_VDEC_MAX_BUFFERS
#define VDEC_MAX_INFLIGHT	4
#define VDEC_HEADER_TOKEN	U64_MAX
#define VDEC_H264_PARAMETER_SET	BIT(0)
#define VDEC_H264_END_STREAM	BIT(1)
#define VP9_FRAME_MARKER	0x80
#define VP9_PROFILE_MASK	GENMASK(5, 4)
#define VP9_SHOW_EXISTING	BIT(3)
#define VP9_INTER_FRAME		BIT(2)
#define VP9_SUPERFRAME_MARKER	0xc0

static const u32 mtk_vcp_video_codecs[] = {
	V4L2_PIX_FMT_H264,
	V4L2_PIX_FMT_VP9,
};

struct mtk_vcp_video {
	struct video_device video;
	struct v4l2_device v4l2;
	struct v4l2_m2m_dev *m2m;
	struct device *vcp;
	struct device *core;
	struct workqueue_struct *workqueue;
	struct mutex lock;	/* video device and queue lock, also protects contexts */
	struct list_head contexts;
	struct mtk_vcp_video_ctx *active;
	bool disconnected;
};

struct mtk_vcp_capture {
	struct vb2_v4l2_buffer *queued;
	unsigned int displays;
	bool held;
};

struct mtk_vcp_display {
	u64 timestamp;
	u32 index;
};

enum mtk_vcp_video_change {
	VDEC_CHANGE_NONE,
	VDEC_CHANGE_DRAIN,
	VDEC_CHANGE_WAIT,
};

struct mtk_vcp_video_ctx {
	struct mtk_vcp_video *dev;
	struct list_head node;
	struct v4l2_fh fh;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_m2m_ctx *m2m;
	struct mtk_vcp_vdec_session *session;
	struct mutex lock; /* Firmware transactions and buffer ownership. */
	struct work_struct decode;
	struct work_struct messages;
	struct v4l2_pix_format_mplane coded;
	struct mtk_vcp_vdec_picture picture;
	struct mtk_vcp_vdec_picture next_picture;
	struct mtk_vcp_h264 h264;
	struct vb2_v4l2_buffer *source[VDEC_MAX_BUFFERS];
	u32 source_errors;
	struct mtk_vcp_capture capture[VDEC_MAX_BUFFERS];
	DECLARE_KFIFO(displays, struct mtk_vcp_display, 2 * VDEC_MAX_BUFFERS);
	struct vb2_v4l2_buffer *retry;
	struct vb2_v4l2_buffer *submitting;
	struct vb2_v4l2_buffer *drain_after;
	unsigned int inflight;
	unsigned int pending_pictures;
	unsigned int offered;
	unsigned int available;
	unsigned int sequence;
	enum mtk_vcp_video_change change;
	bool submitting_released;
	bool capture_streaming;
	bool capture_configured;
	bool display_blocked;
	bool need_capture;
	bool wait_keyframe;
	bool draining;
	bool end_of_stream;
	bool end_needs_buffer;
	bool firmware_eos;
	bool discard;
	bool failed;
	bool closing;
};

static struct mtk_vcp_video_ctx *mtk_vcp_video_ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct mtk_vcp_video_ctx, fh);
}

static void mtk_vcp_video_fail(struct mtk_vcp_video_ctx *ctx, int ret)
{
	if (ctx->failed)
		return;
	ctx->failed = true;
	dev_err(ctx->dev->vcp, "VDEC stream failed: %d\n", ret);
	vb2_queue_error(v4l2_m2m_get_src_vq(ctx->m2m));
	vb2_queue_error(v4l2_m2m_get_dst_vq(ctx->m2m));
}

static void mtk_vcp_video_src_done(struct mtk_vcp_video_ctx *ctx, u32 index)
{
	struct vb2_v4l2_buffer *buf = ctx->source[index];
	bool error = ctx->discard || (ctx->source_errors & BIT(index));

	if (!buf)
		return;
	ctx->source[index] = NULL;
	ctx->source_errors &= ~BIT(index);
	ctx->inflight--;
	v4l2_m2m_buf_done(buf, error ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
}

static void mtk_vcp_video_last(struct mtk_vcp_video_ctx *ctx, struct vb2_v4l2_buffer *buf)
{
	static const struct v4l2_event eos = { .type = V4L2_EVENT_EOS };

	vb2_set_plane_payload(&buf->vb2_buf, 0, 0);
	buf->sequence = ctx->sequence;
	buf->field = V4L2_FIELD_NONE;
	ctx->end_needs_buffer = false;
	v4l2_m2m_last_buffer_done(ctx->m2m, buf);
	if (ctx->end_of_stream)
		v4l2_event_queue_fh(&ctx->fh, &eos);
}

static void mtk_vcp_video_queue_last(struct mtk_vcp_video_ctx *ctx)
{
	struct vb2_v4l2_buffer *buf;

	ctx->end_needs_buffer = true;
	if (!kfifo_is_empty(&ctx->displays))
		return;
	buf = v4l2_m2m_dst_buf_remove(ctx->m2m);
	if (buf)
		mtk_vcp_video_last(ctx, buf);
}

static void mtk_vcp_video_display(struct mtk_vcp_video_ctx *ctx)
{
	struct mtk_vcp_display display;

	while (kfifo_peek(&ctx->displays, &display)) {
		struct mtk_vcp_capture *slot = &ctx->capture[display.index];
		struct vb2_v4l2_buffer *buf = slot->queued;

		/* A reference can be displayed again before userspace requeues it. */
		if (!buf)
			break;
		kfifo_skip(&ctx->displays);
		slot->displays--;
		slot->queued = NULL;
		buf->sequence = ctx->sequence++;
		buf->field = V4L2_FIELD_NONE;
		buf->vb2_buf.timestamp = display.timestamp;
		buf->flags &= ~V4L2_BUF_FLAG_LAST;
		vb2_set_plane_payload(&buf->vb2_buf, 0, ctx->picture.size);
		v4l2_m2m_buf_done(buf, VB2_BUF_STATE_DONE);
	}
	WRITE_ONCE(ctx->display_blocked, kfifo_len(&ctx->displays) >= VDEC_MAX_BUFFERS);
}

static void mtk_vcp_video_buffers(void *data, enum mtk_vcp_vdec_event_type type,
				  u64 token, u64 timestamp, u32 flags)
{
	struct mtk_vcp_video_ctx *ctx = data;
	struct mtk_vcp_capture *slot;
	struct vb2_v4l2_buffer *buf;
	struct mtk_vcp_display display;
	u32 index;

	if (!token || token == VDEC_HEADER_TOKEN)
		return;
	if (token > VDEC_MAX_BUFFERS) {
		mtk_vcp_video_fail(ctx, -EPROTO);
		return;
	}
	index = token - 1;

	if (type == MTK_VCP_VDEC_STREAM_FREE) {
		if (ctx->submitting && ctx->submitting->vb2_buf.index == index)
			ctx->submitting_released = true;
		else
			mtk_vcp_video_src_done(ctx, index);
		return;
	}

	slot = &ctx->capture[index];
	buf = slot->queued;
	if (!slot->held)
		return;
	if (type == MTK_VCP_VDEC_FRAME_FREE) {
		if (flags && !ctx->discard && !ctx->end_of_stream &&
		    ctx->change == VDEC_CHANGE_NONE) {
			ctx->firmware_eos = true;
			ctx->draining = true;
			ctx->drain_after = NULL;
		}
		slot->held = false;
		ctx->offered--;
		ctx->available = min(ctx->available, ctx->offered);
		if (buf && !slot->displays) {
			slot->queued = NULL;
			v4l2_m2m_buf_queue(ctx->m2m, buf);
			if (ctx->end_needs_buffer && !ctx->discard)
				mtk_vcp_video_queue_last(ctx);
		}
		return;
	}
	/* A display-ring entry with this flag has no picture payload. */
	if (ctx->discard || flags)
		return;

	display = (struct mtk_vcp_display) { .index = index, .timestamp = timestamp };
	if (!kfifo_put(&ctx->displays, display)) {
		mtk_vcp_video_fail(ctx, -EOVERFLOW);
		return;
	}
	slot->displays++;
	mtk_vcp_video_display(ctx);
}

static void mtk_vcp_video_wake(void *data)
{
	struct mtk_vcp_video_ctx *ctx = data;

	queue_work(ctx->dev->workqueue, &ctx->messages);
}

static void mtk_vcp_video_picture_done(void *data)
{
	struct mtk_vcp_video_ctx *ctx = data;

	if (ctx->pending_pictures)
		ctx->pending_pictures--;
}

static struct dma_buf *mtk_vcp_video_pin_buffer(void *data, bool capture, u32 index)
{
	struct mtk_vcp_video_ctx *ctx = data;
	struct vb2_queue *queue = capture ? v4l2_m2m_get_dst_vq(ctx->m2m) :
					    v4l2_m2m_get_src_vq(ctx->m2m);
	struct vb2_buffer *buf = vb2_get_buffer(queue, index);

	if (!buf)
		return ERR_PTR(-EINVAL);

	return queue->mem_ops->get_dmabuf(buf, buf->planes[0].mem_priv, O_RDWR);
}

static const struct mtk_vcp_vdec_ops mtk_vcp_video_fw_ops = {
	.wake = mtk_vcp_video_wake,
	.picture_done = mtk_vcp_video_picture_done,
	.pin_buffer = mtk_vcp_video_pin_buffer,
	.buffer = mtk_vcp_video_buffers,
};

static void mtk_vcp_video_messages(struct work_struct *work)
{
	struct mtk_vcp_video_ctx *ctx = container_of(work, struct mtk_vcp_video_ctx, messages);
	bool schedule = false;
	int ret;

	mutex_lock(&ctx->lock);
	if (ctx->session && !ctx->failed && !ctx->closing) {
		ret = mtk_vcp_vdec_process(ctx->session);
		if (ret)
			mtk_vcp_video_fail(ctx, ret);
		else
			schedule = true;
	}
	mutex_unlock(&ctx->lock);
	if (schedule)
		v4l2_m2m_try_schedule(ctx->m2m);
}

static size_t mtk_vcp_video_header(struct mtk_vcp_h264 *h264, const u8 *data,
				   size_t size, u32 *flags, const struct mtk_vcp_h264_sps **sps)
{
	const u8 *nal = NULL, *slice = NULL;
	size_t header = size;
	size_t i;

	/* Give the firmware the Annex B headers without submitting a slice. */
	*flags = 0;
	*sps = NULL;
	for (i = 0; i + 3 < size; i++) {
		unsigned int prefix, type;

		if (data[i] || data[i + 1])
			continue;
		if (data[i + 2] == 1)
			prefix = 3;
		else if (i + 4 < size && !data[i + 2] && data[i + 3] == 1)
			prefix = 4;
		else
			continue;
		if (nal && nal == slice) {
			*sps = mtk_vcp_h264_slice_sps(h264, slice + 1, data + i);
			slice = NULL;
		} else if (nal && header == size) {
			const struct mtk_vcp_h264_sps *parsed;

			parsed = mtk_vcp_h264_parameter_set(h264, nal, data + i);
			if (parsed)
				*sps = parsed;
		}
		nal = data + i + prefix;
		type = *nal & 0x1f;
		if (type >= 1 && type <= 5 && header == size) {
			header = i;
			*sps = NULL;
			if (type != 3 && type != 4)
				slice = nal;
		}
		if ((type == 7 || type == 8) && i < header)
			*flags |= VDEC_H264_PARAMETER_SET;
		if (type == 11)
			*flags |= VDEC_H264_END_STREAM;
		i += prefix - 1;
	}
	if (slice) {
		*sps = mtk_vcp_h264_slice_sps(h264, slice + 1, data + size);
	} else if (nal && header == size) {
		const struct mtk_vcp_h264_sps *parsed;

		parsed = mtk_vcp_h264_parameter_set(h264, nal, data + size);
		if (parsed)
			*sps = parsed;
	}
	return header;
}

static bool mtk_vcp_video_keyframe(u32 fourcc, const u8 *data)
{
	if (fourcc == V4L2_PIX_FMT_VP9)
		return !(data[0] & (VP9_SHOW_EXISTING | VP9_INTER_FRAME));

	return (data[data[2] == 1 ? 3 : 4] & 0x1f) == 5;
}

static int mtk_vcp_video_vp9_picture(u8 header)
{
	if ((header & GENMASK(7, 6)) != VP9_FRAME_MARKER)
		return -EINVAL;
	if (header & VP9_PROFILE_MASK)
		return -EOPNOTSUPP;
	return !(header & VP9_SHOW_EXISTING);
}

static int mtk_vcp_video_vp9_pictures(const u8 *data, size_t length)
{
	u8 marker = data[length - 1];
	unsigned int count = (marker & 7) + 1;
	unsigned int size_bytes = ((marker >> 3) & 3) + 1;
	unsigned int index_size = 2 + count * size_bytes;
	unsigned int i, j;
	const u8 *index;
	size_t payload, offset = 0;
	int pictures = 0;

	if ((marker & GENMASK(7, 5)) != VP9_SUPERFRAME_MARKER ||
	    length <= index_size || data[length - index_size] != marker)
		return mtk_vcp_video_vp9_picture(data[0]);

	payload = length - index_size;
	index = data + payload + 1;
	for (i = 0; i < count; i++) {
		u32 size = 0;
		int ret;

		for (j = 0; j < size_bytes; j++)
			size |= (u32)*index++ << (j * 8);
		if (!size || size > payload - offset)
			return -EINVAL;
		ret = mtk_vcp_video_vp9_picture(data[offset]);
		if (ret < 0)
			return ret;
		pictures += ret;
		offset += size;
	}
	return offset == payload ? pictures : -EINVAL;
}

static const struct mtk_vcp_vdec_picture *
mtk_vcp_video_reported_picture(const struct mtk_vcp_video_ctx *ctx)
{
	return ctx->change == VDEC_CHANGE_NONE ? &ctx->picture : &ctx->next_picture;
}

static bool mtk_vcp_video_capture_fits(struct mtk_vcp_video_ctx *ctx,
				       const struct mtk_vcp_vdec_picture *picture)
{
	struct vb2_queue *queue = v4l2_m2m_get_dst_vq(ctx->m2m);
	unsigned int i;

	if (vb2_get_num_buffers(queue) < picture->min_buffers)
		return false;

	for (i = 0; i < queue->max_num_buffers; i++) {
		struct vb2_buffer *buf = vb2_get_buffer(queue, i);

		if (buf && vb2_plane_size(buf, 0) < picture->size)
			return false;
	}
	return true;
}

static void mtk_vcp_video_apply_picture(struct mtk_vcp_video_ctx *ctx)
{
	if (ctx->change != VDEC_CHANGE_NONE) {
		ctx->picture = ctx->next_picture;
		ctx->change = VDEC_CHANGE_NONE;
	}
}

static bool mtk_vcp_video_apply_h264(struct mtk_vcp_vdec_picture *picture,
				     const struct mtk_vcp_h264_sps *sps)
{
	if (!sps || !sps->width || sps->width != ALIGN(picture->width, 16) ||
	    sps->height != ALIGN(picture->height, 16) || sps->width > picture->stride ||
	    sps->height > picture->buffer_height)
		return false;

	/* VCP can omit crop offsets and leave metadata unchanged on a new SPS. */
	picture->crop = sps->crop;
	mtk_vcp_vdec_color(picture, sps->primaries, sps->transfer, sps->matrix, sps->full_range);
	return true;
}

static int mtk_vcp_video_notify_picture(struct mtk_vcp_video_ctx *ctx,
					struct mtk_vcp_vdec_picture *picture, bool force_change)
{
	static const struct v4l2_event event = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};

	if (!picture->size || picture->width > picture->stride ||
	    picture->height > picture->buffer_height || picture->stride > VDEC_MAX_DIMENSION ||
	    picture->buffer_height > VDEC_MAX_DIMENSION || !IS_ALIGNED(picture->stride, 16) ||
	    !IS_ALIGNED(picture->buffer_height, 32) ||
	    picture->size != picture->stride * picture->buffer_height * 3 / 2 ||
	    picture->min_buffers > VDEC_MAX_BUFFERS)
		return -ERANGE;
	if (!picture->crop.width || !picture->crop.height)
		picture->crop = (struct v4l2_rect) { 0, 0, picture->width, picture->height };
	if (picture->crop.left < 0 || picture->crop.top < 0 ||
	    picture->crop.width > picture->stride ||
	    picture->crop.height > picture->buffer_height ||
	    picture->crop.left > picture->stride - picture->crop.width ||
	    picture->crop.top > picture->buffer_height - picture->crop.height)
		return -ERANGE;
	if (!force_change && !memcmp(&ctx->picture, picture, sizeof(*picture)))
		return 0;
	if (ctx->capture_streaming &&
	    (ctx->picture.size || !mtk_vcp_video_capture_fits(ctx, picture))) {
		ctx->next_picture = *picture;
		ctx->change = ctx->picture.size ? VDEC_CHANGE_DRAIN : VDEC_CHANGE_WAIT;
	} else {
		ctx->picture = *picture;
	}
	v4l2_event_queue_fh(&ctx->fh, &event);
	if (ctx->change == VDEC_CHANGE_WAIT)
		mtk_vcp_video_queue_last(ctx);
	dev_dbg(ctx->dev->vcp, "VDEC stream %ux%u, capture %ux%u, size %u, DPB %u\n",
		picture->width, picture->height, picture->stride, picture->buffer_height,
		picture->size, picture->min_buffers);
	return 0;
}

static int mtk_vcp_video_picture(struct mtk_vcp_video_ctx *ctx,
				 const struct mtk_vcp_h264_sps *sps, bool force_change)
{
	struct mtk_vcp_vdec_picture picture;
	int ret;

	ret = mtk_vcp_vdec_picture(ctx->session, &picture);
	if (ret)
		return ret;
	mtk_vcp_video_apply_h264(&picture, sps);
	return mtk_vcp_video_notify_picture(ctx, &picture, force_change);
}

static void mtk_vcp_video_parse_done(struct mtk_vcp_video_ctx *ctx,
				     struct vb2_v4l2_buffer *buf, bool error)
{
	v4l2_m2m_src_buf_remove(ctx->m2m);
	if (ctx->drain_after == buf)
		ctx->drain_after = NULL;
	v4l2_m2m_buf_done(buf, error ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
}

static void mtk_vcp_video_packet(struct vb2_v4l2_buffer *buf,
				 struct mtk_vcp_vdec_packet_info *packet)
{
	struct vb2_buffer *vb = &buf->vb2_buf;
	u32 offset = vb->planes[0].data_offset;

	*packet = (struct mtk_vcp_vdec_packet_info) {
		.dma = vb2_dma_contig_plane_dma_addr(vb, 0) + offset,
		.capacity = vb2_plane_size(vb, 0) - offset,
		.length = vb2_get_plane_payload(vb, 0) - offset,
		.flags = buf->flags & (V4L2_BUF_FLAG_KEYFRAME | V4L2_BUF_FLAG_PFRAME |
				       V4L2_BUF_FLAG_BFRAME),
		.index = vb->index,
		.timestamp = vb->timestamp,
	};
}

static int mtk_vcp_video_parse(struct mtk_vcp_video_ctx *ctx)
{
	struct vb2_v4l2_buffer *buf = v4l2_m2m_next_src_buf(ctx->m2m);
	struct mtk_vcp_vdec_packet_info packet;
	struct mtk_vcp_vdec_result result;
	const struct mtk_vcp_h264_sps *sps = NULL;
	const u8 *data;
	u32 h264_flags;
	size_t header = 0;
	bool header_only = false;
	int ret;

	if (!buf)
		return 0;
	mtk_vcp_video_packet(buf, &packet);
	data = vb2_plane_vaddr(&buf->vb2_buf, 0);
	if (!data)
		return -EFAULT;
	data += buf->vb2_buf.planes[0].data_offset;
	if (ctx->coded.pixelformat == V4L2_PIX_FMT_H264) {
		header = mtk_vcp_video_header(&ctx->h264, data, packet.length, &h264_flags, &sps);
		if (!(h264_flags & VDEC_H264_PARAMETER_SET)) {
			if (h264_flags & VDEC_H264_END_STREAM) {
				ctx->draining = true;
				ctx->drain_after = NULL;
			}
			mtk_vcp_video_parse_done(ctx, buf, false);
			return 0;
		}
		header_only = header == packet.length;
	} else {
		ret = mtk_vcp_video_vp9_pictures(data, packet.length);
		if (ret == -EINVAL) {
			mtk_vcp_video_parse_done(ctx, buf, true);
			return 0;
		}
		if (ret < 0)
			return ret;
		if (!mtk_vcp_video_keyframe(ctx->coded.pixelformat, data)) {
			mtk_vcp_video_parse_done(ctx, buf, false);
			return 0;
		}
		header = packet.length;
	}
	if (!header) {
		mtk_vcp_video_parse_done(ctx, buf, false);
		return 0;
	}

	packet.header = ctx->coded.pixelformat == V4L2_PIX_FMT_H264;
	packet.token = VDEC_HEADER_TOKEN;
	packet.length = header;
	ret = mtk_vcp_vdec_push_stream(ctx->session, &packet, &result);
	if (ret)
		return ret;
	if (!(result.changes & MTK_VCP_VDEC_NEED_HEADER))
		ret = mtk_vcp_video_picture(ctx, sps, true);
	if (header_only || ret == -EAGAIN || result.changes & MTK_VCP_VDEC_NEED_HEADER)
		mtk_vcp_video_parse_done(ctx, buf, result.error_map);
	return ret == -EAGAIN ? 0 : ret;
}

static int mtk_vcp_video_offer_frames(struct mtk_vcp_video_ctx *ctx)
{
	struct vb2_queue *queue = v4l2_m2m_get_dst_vq(ctx->m2m);
	unsigned int ready = v4l2_m2m_num_dst_bufs_ready(ctx->m2m);
	struct vb2_v4l2_buffer *buf;
	int ret;

	if (!ctx->capture_configured) {
		ret = mtk_vcp_vdec_frame_count(ctx->session, vb2_get_num_buffers(queue));
		if (ret)
			return ret;
		ctx->capture_configured = true;
	}
	while (ready-- && (buf = v4l2_m2m_dst_buf_remove(ctx->m2m))) {
		u32 index = buf->vb2_buf.index;
		dma_addr_t dma = vb2_dma_contig_plane_dma_addr(&buf->vb2_buf, 0);
		struct mtk_vcp_capture *slot = &ctx->capture[index];

		slot->held = true;
		slot->queued = buf;
		ctx->offered++;
		ret = mtk_vcp_vdec_push_frame(ctx->session, dma, index + 1, index);
		if (ret)
			return ret;
		if (slot->held)
			ctx->available++;
		ctx->need_capture = false;
	}
	return 0;
}

static int mtk_vcp_video_submit(struct mtk_vcp_video_ctx *ctx)
{
	struct vb2_v4l2_buffer *buf;
	struct mtk_vcp_vdec_packet_info packet;
	struct mtk_vcp_vdec_result result;
	const struct mtk_vcp_h264_sps *sps = NULL;
	const u8 *data;
	u32 index, changes;
	size_t header;
	int pictures;
	u32 h264_flags = 0;
	bool eos;
	int ret;

	if (ctx->retry) {
		buf = ctx->retry;
		ctx->retry = NULL;
	} else {
		buf = v4l2_m2m_src_buf_remove(ctx->m2m);
	}
	if (!buf)
		return 0;

	index = buf->vb2_buf.index;
	mtk_vcp_video_packet(buf, &packet);
	data = vb2_plane_vaddr(&buf->vb2_buf, 0) + buf->vb2_buf.planes[0].data_offset;
	if (ctx->coded.pixelformat == V4L2_PIX_FMT_VP9) {
		header = 0;
		pictures = mtk_vcp_video_vp9_pictures(data, packet.length);
		if (pictures < 0) {
			if (ctx->drain_after == buf)
				ctx->drain_after = NULL;
			v4l2_m2m_buf_done(buf, VB2_BUF_STATE_ERROR);
			return pictures == -EOPNOTSUPP ? pictures : 0;
		}
	} else {
		header = mtk_vcp_video_header(&ctx->h264, data, packet.length, &h264_flags, &sps);
		pictures = header < packet.length;
	}
	eos = h264_flags & VDEC_H264_END_STREAM;
	if (eos && !pictures) {
		ctx->draining = true;
		ctx->drain_after = NULL;
		v4l2_m2m_buf_done(buf, VB2_BUF_STATE_DONE);
		return 0;
	}
	if (ctx->wait_keyframe && header < packet.length) {
		if (!mtk_vcp_video_keyframe(ctx->coded.pixelformat, data + header)) {
			if (ctx->drain_after == buf)
				ctx->drain_after = NULL;
			v4l2_m2m_buf_done(buf, VB2_BUF_STATE_DONE);
			return 0;
		}
		ctx->wait_keyframe = false;
	}
	if (pictures && sps) {
		struct mtk_vcp_vdec_picture picture = ctx->picture;

		if (mtk_vcp_video_apply_h264(&picture, sps)) {
			/* Finish the old format before this packet reaches the decoder. */
			ctx->retry = buf;
			ret = mtk_vcp_video_notify_picture(ctx, &picture, false);
			if (ret || ctx->change != VDEC_CHANGE_NONE)
				return ret;
			ctx->retry = NULL;
		}
	}
	if (pictures && !ctx->available) {
		ctx->retry = buf;
		ctx->need_capture = true;
		return 0;
	}
	packet.token = index + 1;
	packet.queued_frames = ctx->offered;
	ctx->source[index] = buf;
	ctx->inflight++;
	ctx->pending_pictures += pictures;
	ctx->available -= !!pictures;
	ctx->submitting = buf;
	ctx->submitting_released = false;
	ret = mtk_vcp_vdec_push_stream(ctx->session, &packet, &result);
	ctx->submitting = NULL;
	if (ret == -ETIMEDOUT)
		dev_warn(ctx->dev->vcp,
			 "VDEC pending after START timeout: %u coded, %u pictures, %u/%u CAPTURE available, %u displays, %u done\n",
			 ctx->inflight, ctx->pending_pictures, ctx->available, ctx->offered,
			 kfifo_len(&ctx->displays), ctx->sequence);
	if (ret)
		return ret;
	changes = result.changes;
	if (changes & (MTK_VCP_VDEC_NEED_BUFFER | MTK_VCP_VDEC_RES_CHANGE)) {
		ctx->pending_pictures -= min_t(unsigned int, ctx->pending_pictures, pictures);
		ctx->available += !!pictures;
		ctx->source[index] = NULL;
		ctx->inflight--;
		ctx->retry = buf;
		if (changes & MTK_VCP_VDEC_RES_CHANGE)
			return mtk_vcp_video_picture(ctx, sps, true);
		ctx->need_capture = true;
		return 0;
	}
	if (ctx->drain_after == buf)
		ctx->drain_after = NULL;
	if (eos) {
		ctx->draining = true;
		ctx->drain_after = NULL;
	}
	if (result.error_map)
		ctx->source_errors |= BIT(index);
	if (pictures && ((changes & MTK_VCP_VDEC_NEED_HEADER) ||
			 ((changes & MTK_VCP_VDEC_NO_OUTPUT) && !result.latency_started))) {
		ctx->pending_pictures -= min_t(unsigned int, ctx->pending_pictures, pictures);
		ctx->available++;
	}
	if (ctx->submitting_released || changes & MTK_VCP_VDEC_NEED_HEADER)
		mtk_vcp_video_src_done(ctx, index);
	if (changes & MTK_VCP_VDEC_CROP_CHANGE)
		return mtk_vcp_video_picture(ctx, sps, false);
	return 0;
}

static int mtk_vcp_video_drain(struct mtk_vcp_video_ctx *ctx)
{
	unsigned int i;
	int ret;

	if (ctx->picture.size && !ctx->firmware_eos) {
		ret = mtk_vcp_vdec_flush(ctx->session, true);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(ctx->source); i++)
		mtk_vcp_video_src_done(ctx, i);
	ctx->pending_pictures = 0;
	if (ctx->change == VDEC_CHANGE_DRAIN) {
		ctx->change = VDEC_CHANGE_WAIT;
	} else {
		ctx->firmware_eos = false;
		ctx->draining = false;
		ctx->end_of_stream = true;
	}
	mtk_vcp_video_queue_last(ctx);
	return 0;
}

static bool mtk_vcp_video_can_submit(struct mtk_vcp_video_ctx *ctx)
{
	unsigned int pending = READ_ONCE(ctx->pending_pictures);

	/* An outstanding job can need another frame while START waits. */
	return !READ_ONCE(ctx->need_capture) && !READ_ONCE(ctx->display_blocked) &&
	       (!READ_ONCE(ctx->draining) || READ_ONCE(ctx->drain_after)) &&
	       READ_ONCE(ctx->inflight) < VDEC_MAX_INFLIGHT &&
	       pending < VDEC_MAX_INFLIGHT &&
	       (!pending || READ_ONCE(ctx->available) > 1) &&
	       (READ_ONCE(ctx->retry) || v4l2_m2m_num_src_bufs_ready(ctx->m2m));
}

static bool mtk_vcp_video_can_drain(struct mtk_vcp_video_ctx *ctx)
{
	/*
	 * The firmware cannot finish RESET while the core is waiting for
	 * capture buffers. Keep sending recycled buffers until jobs finish.
	 */
	return (READ_ONCE(ctx->firmware_eos) || !READ_ONCE(ctx->pending_pictures)) &&
	       (READ_ONCE(ctx->change) == VDEC_CHANGE_DRAIN ||
		(READ_ONCE(ctx->draining) && !READ_ONCE(ctx->drain_after)));
}

static int mtk_vcp_video_job_ready(void *priv)
{
	struct mtk_vcp_video_ctx *ctx = priv;

	if (!READ_ONCE(ctx->session) || READ_ONCE(ctx->failed) ||
	    READ_ONCE(ctx->closing) || READ_ONCE(ctx->end_of_stream) ||
	    READ_ONCE(ctx->change) == VDEC_CHANGE_WAIT)
		return 0;
	if (READ_ONCE(ctx->capture_streaming) && mtk_vcp_video_can_drain(ctx))
		return 1;
	if (!READ_ONCE(ctx->picture.size))
		return v4l2_m2m_num_src_bufs_ready(ctx->m2m);
	if (!READ_ONCE(ctx->capture_streaming))
		return 0;
	return v4l2_m2m_num_dst_bufs_ready(ctx->m2m) ||
	       (READ_ONCE(ctx->change) == VDEC_CHANGE_NONE && mtk_vcp_video_can_submit(ctx));
}

static void mtk_vcp_video_decode(struct work_struct *work)
{
	struct mtk_vcp_video_ctx *ctx = container_of(work, struct mtk_vcp_video_ctx, decode);
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (!mtk_vcp_video_job_ready(ctx))
		goto out;
	if (mtk_vcp_video_can_drain(ctx) && ctx->capture_streaming) {
		ret = mtk_vcp_video_drain(ctx);
	} else if (!ctx->picture.size) {
		ret = mtk_vcp_video_parse(ctx);
	} else {
		ret = mtk_vcp_video_offer_frames(ctx);
		if (!ret && ctx->change == VDEC_CHANGE_NONE && mtk_vcp_video_can_submit(ctx))
			ret = mtk_vcp_video_submit(ctx);
	}
	if (ret)
		mtk_vcp_video_fail(ctx, ret);
out:
	mutex_unlock(&ctx->lock);
	v4l2_m2m_job_finish(ctx->dev->m2m, ctx->m2m);
}

static void mtk_vcp_video_run(void *priv)
{
	struct mtk_vcp_video_ctx *ctx = priv;

	queue_work(ctx->dev->workqueue, &ctx->decode);
}

static const struct v4l2_m2m_ops mtk_vcp_video_m2m_ops = {
	.device_run = mtk_vcp_video_run,
	.job_ready = mtk_vcp_video_job_ready,
};

static void mtk_vcp_video_coded_format(struct v4l2_pix_format_mplane *pix)
{
	u32 size = pix->plane_fmt[0].sizeimage ?: SZ_2M;

	pix->width = clamp(pix->width, VDEC_MIN_DIMENSION, VDEC_MAX_DIMENSION);
	pix->height = clamp(pix->height, VDEC_MIN_DIMENSION, VDEC_MAX_DIMENSION);
	if (pix->pixelformat != V4L2_PIX_FMT_VP9)
		pix->pixelformat = V4L2_PIX_FMT_H264;
	pix->field = V4L2_FIELD_NONE;
	pix->num_planes = 1;
	pix->flags = 0;
	memset(pix->reserved, 0, sizeof(pix->reserved));
	memset(pix->plane_fmt, 0, sizeof(pix->plane_fmt));
	pix->plane_fmt[0].sizeimage = clamp(size, SZ_64K, SZ_4M);
}

static void mtk_vcp_video_capture_format(const struct mtk_vcp_video_ctx *ctx,
					 const struct mtk_vcp_vdec_picture *picture,
					 struct v4l2_pix_format_mplane *pix)
{
	u32 width = picture->stride ?: ALIGN(ctx->coded.width, 64);
	u32 height = picture->buffer_height ?: ALIGN(ctx->coded.height, 64);

	*pix = (struct v4l2_pix_format_mplane) {
		.width = width,
		.height = height,
		.pixelformat = V4L2_PIX_FMT_MT21S,
		.field = V4L2_FIELD_NONE,
		.colorspace = picture->colorspace ?: ctx->coded.colorspace,
		.ycbcr_enc = picture->ycbcr_enc ?: ctx->coded.ycbcr_enc,
		.quantization = picture->quantization ?: ctx->coded.quantization,
		.xfer_func = picture->xfer_func ?: ctx->coded.xfer_func,
		.num_planes = 1,
	};
	pix->plane_fmt[0].bytesperline = width;
	pix->plane_fmt[0].sizeimage = picture->size ?: width * height * 3 / 2;
}

static unsigned int mtk_vcp_video_size(struct mtk_vcp_video_ctx *ctx, bool output,
				       const struct mtk_vcp_vdec_picture *picture)
{
	struct v4l2_pix_format_mplane pix;

	if (output)
		return ctx->coded.plane_fmt[0].sizeimage;
	mtk_vcp_video_capture_format(ctx, picture, &pix);
	return pix.plane_fmt[0].sizeimage;
}

static int mtk_vcp_video_queue_setup(struct vb2_queue *q, unsigned int *buffers,
				     unsigned int *planes, unsigned int sizes[],
				     struct device *alloc_devs[])
{
	struct mtk_vcp_video_ctx *ctx = vb2_get_drv_priv(q);
	const struct mtk_vcp_vdec_picture *picture;
	unsigned int size;

	mutex_lock(&ctx->lock);
	picture = mtk_vcp_video_reported_picture(ctx);
	size = mtk_vcp_video_size(ctx, V4L2_TYPE_IS_OUTPUT(q->type), picture);
	if (V4L2_TYPE_IS_CAPTURE(q->type))
		*buffers = max(*buffers, picture->min_buffers);
	mutex_unlock(&ctx->lock);
	if (*planes)
		return *planes == 1 && sizes[0] >= size ? 0 : -EINVAL;

	*planes = 1;
	sizes[0] = size;
	return 0;
}

static int mtk_vcp_video_buf_prepare(struct vb2_buffer *vb)
{
	struct mtk_vcp_video_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	bool output = V4L2_TYPE_IS_OUTPUT(vb->type);
	unsigned int size;

	mutex_lock(&ctx->lock);
	size = mtk_vcp_video_size(ctx, output, ctx->capture_streaming ?
				  &ctx->picture : mtk_vcp_video_reported_picture(ctx));
	mutex_unlock(&ctx->lock);
	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;
	if (output && vb2_get_plane_payload(vb, 0) <= vb->planes[0].data_offset)
		return -EINVAL;
	return 0;
}

static void mtk_vcp_video_buf_queue(struct vb2_buffer *vb)
{
	struct mtk_vcp_video_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *buf = to_vb2_v4l2_buffer(vb);
	struct mtk_vcp_capture *slot = &ctx->capture[vb->index];

	mutex_lock(&ctx->lock);
	if (V4L2_TYPE_IS_OUTPUT(vb->type)) {
		v4l2_m2m_buf_queue(ctx->m2m, buf);
	} else {
		if (slot->held || slot->displays) {
			slot->queued = buf;
			mtk_vcp_video_display(ctx);
		} else {
			v4l2_m2m_buf_queue(ctx->m2m, buf);
		}
		if (ctx->end_needs_buffer)
			mtk_vcp_video_queue_last(ctx);
	}
	mutex_unlock(&ctx->lock);
}

static void mtk_vcp_video_return_ready(struct vb2_queue *q, enum vb2_buffer_state state)
{
	struct mtk_vcp_video_ctx *ctx = vb2_get_drv_priv(q);
	struct v4l2_m2m_queue_ctx *ready = V4L2_TYPE_IS_OUTPUT(q->type) ?
					  &ctx->m2m->out_q_ctx : &ctx->m2m->cap_q_ctx;
	struct vb2_v4l2_buffer *buf;

	while ((buf = v4l2_m2m_buf_remove(ready)))
		v4l2_m2m_buf_done(buf, state);
}

static int mtk_vcp_video_stop_capture(struct mtk_vcp_video_ctx *ctx)
{
	int ret;

	if (!ctx->session || !ctx->capture_configured)
		return 0;
	ctx->capture_configured = false;
	ret = mtk_vcp_vdec_push_frame(ctx->session, 0, 0, 0);
	if (!ret)
		ret = mtk_vcp_vdec_flush(ctx->session, false);
	return ret;
}

static void mtk_vcp_video_close_session(struct mtk_vcp_video_ctx *ctx)
{
	int ret;

	if (!ctx->session)
		return;
	ret = mtk_vcp_video_stop_capture(ctx);
	if (ret)
		mtk_vcp_video_fail(ctx, ret);
	mtk_vcp_vdec_close(ctx->session);
	ctx->session = NULL;
	memset(&ctx->h264, 0, sizeof(ctx->h264));
	ctx->dev->active = NULL;
	ctx->wait_keyframe = false;
}

static int mtk_vcp_video_start(struct vb2_queue *q, unsigned int count)
{
	struct mtk_vcp_video_ctx *ctx = vb2_get_drv_priv(q);
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (ctx->closing) {
		ret = -ENODEV;
		goto out;
	}
	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		if (ctx->session)
			goto out;
		/* The firmware mailbox can service one streaming context. */
		if (ctx->dev->active) {
			ret = -EBUSY;
			goto out;
		}
		ctx->session = mtk_vcp_vdec_open(ctx->dev->vcp, ctx->coded.pixelformat,
						 &mtk_vcp_video_fw_ops, ctx);
		if (IS_ERR(ctx->session)) {
			ret = PTR_ERR(ctx->session);
			ctx->session = NULL;
			goto out;
		}
		ctx->dev->active = ctx;
		ret = mtk_vcp_vdec_configure(ctx->session, ctx->coded.width, ctx->coded.height);
		if (ret)
			mtk_vcp_video_close_session(ctx);
	} else {
		if (!mtk_vcp_video_capture_fits(ctx, mtk_vcp_video_reported_picture(ctx))) {
			ret = -EINVAL;
			goto out;
		}
		ctx->capture_streaming = true;
		ctx->capture_configured = false;
		mtk_vcp_video_apply_picture(ctx);
		ctx->sequence = 0;
	}
out:
	if (ret)
		mtk_vcp_video_return_ready(q, VB2_BUF_STATE_QUEUED);
	else
		v4l2_m2m_update_start_streaming_state(ctx->m2m, q);
	mutex_unlock(&ctx->lock);
	return ret;
}

static void mtk_vcp_video_clear_capture(struct mtk_vcp_video_ctx *ctx, bool requeue)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ctx->capture); i++) {
		struct mtk_vcp_capture *slot = &ctx->capture[i];

		if (slot->queued) {
			if (requeue)
				v4l2_m2m_buf_queue(ctx->m2m, slot->queued);
			else
				v4l2_m2m_buf_done(slot->queued, VB2_BUF_STATE_ERROR);
		}
		*slot = (struct mtk_vcp_capture) {};
	}
	ctx->offered = 0;
	ctx->available = 0;
	ctx->capture_configured = false;
	ctx->need_capture = false;
	ctx->pending_pictures = 0;
	kfifo_reset(&ctx->displays);
	WRITE_ONCE(ctx->display_blocked, false);
}

static void mtk_vcp_video_stop(struct vb2_queue *q)
{
	struct mtk_vcp_video_ctx *ctx = vb2_get_drv_priv(q);
	bool output = V4L2_TYPE_IS_OUTPUT(q->type);
	bool format_change;
	unsigned int i;
	int ret;

	mutex_lock(&ctx->lock);
	format_change = !output && ctx->change != VDEC_CHANGE_NONE;
	ctx->discard = true;
	if (output) {
		ctx->wait_keyframe = false;
		if (ctx->session && ctx->picture.size && !ctx->failed && !ctx->closing &&
		    ctx->change == VDEC_CHANGE_NONE) {
			ret = mtk_vcp_video_stop_capture(ctx);
			if (ret)
				mtk_vcp_video_fail(ctx, ret);
			else
				ctx->wait_keyframe = true;
		}
		if (!ctx->wait_keyframe) {
			mtk_vcp_video_close_session(ctx);
			ctx->picture = (struct mtk_vcp_vdec_picture) {};
		}
		ctx->failed = false;
		if (ctx->retry) {
			v4l2_m2m_buf_done(ctx->retry, VB2_BUF_STATE_ERROR);
			ctx->retry = NULL;
		}
	} else {
		ctx->capture_streaming = false;
		ret = mtk_vcp_video_stop_capture(ctx);
		if (ret) {
			mtk_vcp_video_fail(ctx, ret);
			mtk_vcp_video_close_session(ctx);
		}
	}
	for (i = 0; i < ARRAY_SIZE(ctx->source); i++)
		mtk_vcp_video_src_done(ctx, i);
	mtk_vcp_video_clear_capture(ctx, output);
	mtk_vcp_video_return_ready(q, VB2_BUF_STATE_ERROR);
	if (format_change)
		mtk_vcp_video_apply_picture(ctx);
	else
		ctx->change = VDEC_CHANGE_NONE;
	ctx->end_of_stream = false;
	ctx->end_needs_buffer = false;
	ctx->firmware_eos = false;
	if (!format_change) {
		ctx->draining = false;
		ctx->drain_after = NULL;
	}
	ctx->discard = false;
	v4l2_m2m_clear_state(ctx->m2m);
	mutex_unlock(&ctx->lock);
}

static const struct vb2_ops mtk_vcp_video_queue_ops = {
	.queue_setup = mtk_vcp_video_queue_setup,
	.buf_prepare = mtk_vcp_video_buf_prepare,
	.buf_queue = mtk_vcp_video_buf_queue,
	.start_streaming = mtk_vcp_video_start,
	.stop_streaming = mtk_vcp_video_stop,
};

static int mtk_vcp_video_queue_init(void *priv, struct vb2_queue *out, struct vb2_queue *cap)
{
	struct mtk_vcp_video_ctx *ctx = priv;
	int ret;

	out->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	out->io_modes = VB2_MMAP;
	out->drv_priv = ctx;
	out->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	out->ops = &mtk_vcp_video_queue_ops;
	out->mem_ops = &vb2_dma_contig_memops;
	out->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	out->lock = &ctx->dev->lock;
	out->dev = ctx->dev->vcp;
	out->dma_dir = DMA_TO_DEVICE;
	out->max_num_buffers = VDEC_MAX_BUFFERS;
	ret = vb2_queue_init(out);
	if (ret)
		return ret;

	cap->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	cap->io_modes = VB2_MMAP;
	cap->drv_priv = ctx;
	cap->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	cap->ops = &mtk_vcp_video_queue_ops;
	cap->mem_ops = &vb2_dma_contig_memops;
	cap->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	cap->lock = &ctx->dev->lock;
	cap->dev = ctx->dev->core;
	cap->bidirectional = 1;
	cap->allow_cache_hints = 1;
	cap->max_num_buffers = VDEC_MAX_BUFFERS;
	return vb2_queue_init(cap);
}

static int mtk_vcp_video_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, MTK_VCP_VDEC_DEVICE_NAME, sizeof(cap->driver));
	strscpy(cap->card, "MediaTek VCP decoder", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" MTK_VCP_VDEC_DEVICE_NAME, sizeof(cap->bus_info));
	return 0;
}

static int mtk_vcp_video_enum_out(struct file *file, void *priv, struct v4l2_fmtdesc *fmt)
{
	if (fmt->index >= ARRAY_SIZE(mtk_vcp_video_codecs))
		return -EINVAL;
	fmt->pixelformat = mtk_vcp_video_codecs[fmt->index];
	fmt->flags = V4L2_FMT_FLAG_DYN_RESOLUTION;
	return 0;
}

static int mtk_vcp_video_enum_cap(struct file *file, void *priv, struct v4l2_fmtdesc *fmt)
{
	if (fmt->index)
		return -EINVAL;
	fmt->pixelformat = V4L2_PIX_FMT_MT21S;
	return 0;
}

static int mtk_vcp_video_try_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);

	if (V4L2_TYPE_IS_OUTPUT(fmt->type)) {
		mtk_vcp_video_coded_format(&fmt->fmt.pix_mp);
	} else {
		mutex_lock(&ctx->lock);
		mtk_vcp_video_capture_format(ctx, mtk_vcp_video_reported_picture(ctx),
					     &fmt->fmt.pix_mp);
		mutex_unlock(&ctx->lock);
	}
	return 0;
}

static int mtk_vcp_video_g_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);
	const struct mtk_vcp_vdec_picture *picture;

	mutex_lock(&ctx->lock);
	picture = mtk_vcp_video_reported_picture(ctx);
	if (V4L2_TYPE_IS_OUTPUT(fmt->type)) {
		fmt->fmt.pix_mp = ctx->coded;
		if (picture->size) {
			fmt->fmt.pix_mp.width = picture->width;
			fmt->fmt.pix_mp.height = picture->height;
			fmt->fmt.pix_mp.colorspace = picture->colorspace ?: ctx->coded.colorspace;
			fmt->fmt.pix_mp.ycbcr_enc = picture->ycbcr_enc ?: ctx->coded.ycbcr_enc;
			fmt->fmt.pix_mp.quantization = picture->quantization ?:
						       ctx->coded.quantization;
			fmt->fmt.pix_mp.xfer_func = picture->xfer_func ?: ctx->coded.xfer_func;
		}
	} else {
		mtk_vcp_video_capture_format(ctx, picture, &fmt->fmt.pix_mp);
	}
	mutex_unlock(&ctx->lock);
	return 0;
}

static int mtk_vcp_video_s_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);
	struct vb2_queue *q = v4l2_m2m_get_vq(ctx->m2m, fmt->type);
	int ret;

	if (vb2_is_busy(q) || (V4L2_TYPE_IS_OUTPUT(fmt->type) &&
			       vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->m2m))))
		return -EBUSY;
	ret = mtk_vcp_video_try_fmt(file, priv, fmt);
	if (!ret && V4L2_TYPE_IS_OUTPUT(fmt->type)) {
		mutex_lock(&ctx->lock);
		ctx->coded = fmt->fmt.pix_mp;
		mutex_unlock(&ctx->lock);
	}
	return ret;
}

static int mtk_vcp_video_reqbufs(struct file *file, void *priv,
				 struct v4l2_requestbuffers *req)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);
	int ret;

	ret = v4l2_m2m_ioctl_reqbufs(file, priv, req);
	if (ret || req->count || !V4L2_TYPE_IS_OUTPUT(req->type))
		return ret;
	mutex_lock(&ctx->lock);
	mtk_vcp_video_close_session(ctx);
	ctx->picture = (struct mtk_vcp_vdec_picture) {};
	mutex_unlock(&ctx->lock);
	return 0;
}

static int mtk_vcp_video_selection(struct file *file, void *priv, struct v4l2_selection *sel)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);
	const struct mtk_vcp_vdec_picture *picture;
	struct v4l2_pix_format_mplane pix;
	struct v4l2_rect bounds;

	if (sel->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	mutex_lock(&ctx->lock);
	picture = mtk_vcp_video_reported_picture(ctx);
	bounds = (struct v4l2_rect) {
		.width = picture->width ?: ctx->coded.width,
		.height = picture->height ?: ctx->coded.height,
	};
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r = bounds;
		break;
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
		sel->r = picture->size ? picture->crop : bounds;
		break;
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		if (!picture->size) {
			sel->r = bounds;
			break;
		}
		mtk_vcp_video_capture_format(ctx, picture, &pix);
		sel->r = (struct v4l2_rect) { 0, 0, pix.width, pix.height };
		break;
	default:
		mutex_unlock(&ctx->lock);
		return -EINVAL;
	}
	mutex_unlock(&ctx->lock);
	return 0;
}

static int mtk_vcp_video_decoder_cmd(struct file *file, void *priv, struct v4l2_decoder_cmd *cmd)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);
	struct vb2_queue *capture = v4l2_m2m_get_dst_vq(ctx->m2m);
	int ret = v4l2_m2m_ioctl_try_decoder_cmd(file, priv, cmd);

	if (ret)
		return ret;
	mutex_lock(&ctx->lock);
	if (ctx->change == VDEC_CHANGE_DRAIN ||
	    (ctx->change == VDEC_CHANGE_NONE && ctx->draining) ||
	    ((ctx->change == VDEC_CHANGE_WAIT || ctx->end_of_stream) &&
	     !capture->last_buffer_dequeued)) {
		ret = -EBUSY;
	} else if (cmd->cmd == V4L2_DEC_CMD_START) {
		if (ctx->change == VDEC_CHANGE_WAIT) {
			if (!mtk_vcp_video_capture_fits(ctx, &ctx->next_picture)) {
				ret = -ENOSPC;
				goto unlock;
			}
			ctx->discard = true;
			ret = mtk_vcp_video_stop_capture(ctx);
			ctx->discard = false;
			if (ret) {
				mtk_vcp_video_fail(ctx, ret);
				goto unlock;
			}
			mtk_vcp_video_clear_capture(ctx, true);
			mtk_vcp_video_apply_picture(ctx);
		}
		ctx->end_of_stream = false;
		ctx->end_needs_buffer = false;
		v4l2_m2m_clear_state(ctx->m2m);
		vb2_clear_last_buffer_dequeued(capture);
	} else if (ctx->session && ctx->capture_streaming && !ctx->end_of_stream &&
		   ctx->change == VDEC_CHANGE_NONE) {
		ctx->drain_after = v4l2_m2m_last_src_buf(ctx->m2m) ?: ctx->retry;
		ctx->draining = true;
	}
unlock:
	mutex_unlock(&ctx->lock);
	if (!ret)
		v4l2_m2m_try_schedule(ctx->m2m);
	return ret;
}

static int mtk_vcp_video_subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, sub);
	case V4L2_EVENT_EOS:
		return v4l2_event_subscribe(fh, sub, 0, NULL);
	default:
		return v4l2_ctrl_subscribe_event(fh, sub);
	}
}

static const struct v4l2_ioctl_ops mtk_vcp_video_ioctls = {
	.vidioc_querycap = mtk_vcp_video_querycap,
	.vidioc_enum_fmt_vid_out = mtk_vcp_video_enum_out,
	.vidioc_enum_fmt_vid_cap = mtk_vcp_video_enum_cap,
	.vidioc_try_fmt_vid_out_mplane = mtk_vcp_video_try_fmt,
	.vidioc_try_fmt_vid_cap_mplane = mtk_vcp_video_try_fmt,
	.vidioc_g_fmt_vid_out_mplane = mtk_vcp_video_g_fmt,
	.vidioc_g_fmt_vid_cap_mplane = mtk_vcp_video_g_fmt,
	.vidioc_s_fmt_vid_out_mplane = mtk_vcp_video_s_fmt,
	.vidioc_s_fmt_vid_cap_mplane = mtk_vcp_video_s_fmt,
	.vidioc_reqbufs = mtk_vcp_video_reqbufs,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
	.vidioc_g_selection = mtk_vcp_video_selection,
	.vidioc_try_decoder_cmd = v4l2_m2m_ioctl_try_decoder_cmd,
	.vidioc_decoder_cmd = mtk_vcp_video_decoder_cmd,
	.vidioc_subscribe_event = mtk_vcp_video_subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static int mtk_vcp_video_min_buffers(struct v4l2_ctrl *ctrl)
{
	struct mtk_vcp_video_ctx *ctx = container_of(ctrl->handler, struct mtk_vcp_video_ctx,
						     ctrls);

	mutex_lock(&ctx->lock);
	ctrl->val = max_t(u32, mtk_vcp_video_reported_picture(ctx)->min_buffers, 1);
	mutex_unlock(&ctx->lock);
	return 0;
}

static const struct v4l2_ctrl_ops mtk_vcp_video_ctrl_ops = {
	.g_volatile_ctrl = mtk_vcp_video_min_buffers,
};

static int mtk_vcp_video_open(struct file *file)
{
	struct mtk_vcp_video *dev = video_drvdata(file);
	struct mtk_vcp_video_ctx *ctx;
	struct v4l2_ctrl *ctrl;
	int ret;

	mutex_lock(&dev->lock);
	if (dev->disconnected) {
		ret = -ENODEV;
		goto unlock;
	}
	ctx = kzalloc_obj(*ctx);
	if (!ctx) {
		ret = -ENOMEM;
		goto unlock;
	}
	ctx->dev = dev;
	mutex_init(&ctx->lock);
	INIT_WORK(&ctx->decode, mtk_vcp_video_decode);
	INIT_WORK(&ctx->messages, mtk_vcp_video_messages);
	INIT_KFIFO(ctx->displays);
	ctx->coded.width = 1920;
	ctx->coded.height = 1080;
	ctx->coded.colorspace = V4L2_COLORSPACE_REC709;
	mtk_vcp_video_coded_format(&ctx->coded);

	v4l2_fh_init(&ctx->fh, &dev->video);
	v4l2_ctrl_handler_init(&ctx->ctrls, 2);
	ctrl = v4l2_ctrl_new_std(&ctx->ctrls, &mtk_vcp_video_ctrl_ops,
				 V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, 1, VDEC_MAX_BUFFERS, 1, 1);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE;
	ctrl = v4l2_ctrl_new_std_menu(&ctx->ctrls, NULL, V4L2_CID_MPEG_VIDEO_VP9_PROFILE,
				      V4L2_MPEG_VIDEO_VP9_PROFILE_0, 0,
				      V4L2_MPEG_VIDEO_VP9_PROFILE_0);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	if (ctx->ctrls.error) {
		ret = ctx->ctrls.error;
		goto free_ctx;
	}
	ctx->fh.ctrl_handler = &ctx->ctrls;
	ctx->m2m = v4l2_m2m_ctx_init(dev->m2m, ctx, mtk_vcp_video_queue_init);
	if (IS_ERR(ctx->m2m)) {
		ret = PTR_ERR(ctx->m2m);
		goto free_ctx;
	}
	ctx->m2m->ignore_cap_streaming = true;
	v4l2_m2m_set_src_buffered(ctx->m2m, true);
	v4l2_m2m_set_dst_buffered(ctx->m2m, true);
	ctx->fh.m2m_ctx = ctx->m2m;
	list_add(&ctx->node, &dev->contexts);
	v4l2_fh_add(&ctx->fh, file);
	mutex_unlock(&dev->lock);
	return 0;

free_ctx:
	v4l2_ctrl_handler_free(&ctx->ctrls);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
unlock:
	mutex_unlock(&dev->lock);
	return ret;
}

static void mtk_vcp_video_shutdown(struct mtk_vcp_video_ctx *ctx)
{
	mutex_lock(&ctx->lock);
	ctx->closing = true;
	ctx->discard = true;
	mtk_vcp_video_close_session(ctx);
	mutex_unlock(&ctx->lock);
	cancel_work_sync(&ctx->messages);
}

static int mtk_vcp_video_release(struct file *file)
{
	struct mtk_vcp_video_ctx *ctx = mtk_vcp_video_ctx(file);
	struct mtk_vcp_video *dev = ctx->dev;

	mutex_lock(&dev->lock);
	mtk_vcp_video_shutdown(ctx);
	v4l2_m2m_ctx_release(ctx->m2m);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	v4l2_ctrl_handler_free(&ctx->ctrls);
	list_del(&ctx->node);
	kfree(ctx);
	mutex_unlock(&dev->lock);
	return 0;
}

static const struct v4l2_file_operations mtk_vcp_video_fops = {
	.owner = THIS_MODULE,
	.open = mtk_vcp_video_open,
	.release = mtk_vcp_video_release,
	.poll = v4l2_m2m_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

static void mtk_vcp_video_device_release(struct video_device *video)
{
	struct mtk_vcp_video *dev = video_get_drvdata(video);

	v4l2_m2m_release(dev->m2m);
	destroy_workqueue(dev->workqueue);
	v4l2_device_unregister(&dev->v4l2);
	put_device(dev->core);
	put_device(dev->vcp);
	kfree(dev);
}

static int mtk_vcp_video_probe(struct platform_device *pdev)
{
	struct mtk_vcp_video *dev;
	int ret;

	dev = kzalloc_obj(*dev);
	if (!dev)
		return -ENOMEM;
	dev->vcp = get_device(pdev->dev.parent);
	dev->core = mtk_vcp_vdec_get_core(dev->vcp);
	if (IS_ERR(dev->core)) {
		ret = PTR_ERR(dev->core);
		goto put_vcp;
	}
	mutex_init(&dev->lock);
	INIT_LIST_HEAD(&dev->contexts);
	ret = v4l2_device_register(&pdev->dev, &dev->v4l2);
	if (ret)
		goto put_core;
	dev->workqueue = alloc_ordered_workqueue(MTK_VCP_VDEC_DEVICE_NAME, WQ_MEM_RECLAIM);
	if (!dev->workqueue) {
		ret = -ENOMEM;
		goto unregister_v4l2;
	}
	dev->m2m = v4l2_m2m_init(&mtk_vcp_video_m2m_ops);
	if (IS_ERR(dev->m2m)) {
		ret = PTR_ERR(dev->m2m);
		goto destroy_queue;
	}

	strscpy(dev->video.name, "MediaTek VCP decoder");
	dev->video.v4l2_dev = &dev->v4l2;
	dev->video.fops = &mtk_vcp_video_fops;
	dev->video.ioctl_ops = &mtk_vcp_video_ioctls;
	dev->video.release = mtk_vcp_video_device_release;
	dev->video.lock = &dev->lock;
	dev->video.vfl_dir = VFL_DIR_M2M;
	dev->video.device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	video_set_drvdata(&dev->video, dev);
	ret = video_register_device(&dev->video, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto release_m2m;
	platform_set_drvdata(pdev, dev);
	dev_dbg(&pdev->dev, "registered stateful VCP decoder as %s\n",
		video_device_node_name(&dev->video));
	return 0;

release_m2m:
	v4l2_m2m_release(dev->m2m);
destroy_queue:
	destroy_workqueue(dev->workqueue);
unregister_v4l2:
	v4l2_device_unregister(&dev->v4l2);
put_core:
	put_device(dev->core);
put_vcp:
	put_device(dev->vcp);
	kfree(dev);
	return ret;
}

static void mtk_vcp_video_remove(struct platform_device *pdev)
{
	struct mtk_vcp_video *dev = platform_get_drvdata(pdev);
	struct mtk_vcp_video_ctx *ctx;

	get_device(&dev->video.dev);
	mutex_lock(&dev->lock);
	dev->disconnected = true;
	list_for_each_entry(ctx, &dev->contexts, node) {
		mtk_vcp_video_shutdown(ctx);
		vb2_queue_error(v4l2_m2m_get_src_vq(ctx->m2m));
		vb2_queue_error(v4l2_m2m_get_dst_vq(ctx->m2m));
	}
	v4l2_device_disconnect(&dev->v4l2);
	video_unregister_device(&dev->video);
	mutex_unlock(&dev->lock);
	put_device(&dev->video.dev);
}

static int mtk_vcp_video_suspend(struct device *device)
{
	struct mtk_vcp_video *dev = dev_get_drvdata(device);
	struct mtk_vcp_video_ctx *ctx;

	v4l2_m2m_suspend(dev->m2m);
	mutex_lock(&dev->lock);
	ctx = dev->active;
	if (ctx) {
		mutex_lock(&ctx->lock);
		ctx->discard = true;
		mtk_vcp_video_close_session(ctx);
		mtk_vcp_video_fail(ctx, -EHOSTDOWN);
		mutex_unlock(&ctx->lock);
	}
	mutex_unlock(&dev->lock);
	return 0;
}

static int mtk_vcp_video_resume(struct device *device)
{
	struct mtk_vcp_video *dev = dev_get_drvdata(device);

	v4l2_m2m_resume(dev->m2m);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mtk_vcp_video_pm_ops,
			       mtk_vcp_video_suspend, mtk_vcp_video_resume);

static struct platform_driver mtk_vcp_video_driver = {
	.probe = mtk_vcp_video_probe,
	.remove = mtk_vcp_video_remove,
	.driver = {
		.name = MTK_VCP_VDEC_DEVICE_NAME,
		.pm = pm_sleep_ptr(&mtk_vcp_video_pm_ops),
	},
};
module_platform_driver(mtk_vcp_video_driver);

MODULE_ALIAS("platform:" MTK_VCP_VDEC_DEVICE_NAME);
MODULE_DESCRIPTION("MediaTek VCP stateful V4L2 video decoder");
MODULE_LICENSE("GPL");
