// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * Encode sessions.
 *
 * The buffer requirements of the firmware are computed by
 * av1e_calc_buffer_reqs().
 *
 * Every command after SysInit is sent as a DMA submission:
 *
 *   START_ACTIVE_FENCE, <session packets>, CLOSE_ACTIVE_FENCE, doorbell
 *
 * The FW writes the fence and sync ids to the sync buffer once it has
 * consumed the submission and raises the interrupt requested by the close
 * fence.
 *
 * Session responses arrive on the MsgQ, independently of the fences.
 */

#include <linux/align.h>
#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "av1e_core.h"
#include "av1e_hfi_command.h"
#include "av1e_hfi_queue.h"
#include "av1e_session.h"
#include "av1e_vpu_common.h"

/* Session buffer start alignment */
#define AV1E_BUFFER_START_ALIGN			4096

/* NV12 linear stride/height alignment */
#define AV1E_NV12_STRIDE_ALIGN			256
#define AV1E_NV12_HEIGHT_ALIGN			32
#define AV1E_NV12_SIZE_ALIGN			128

/* Rate control buffer (VBV) size, in ms */
#define AV1E_VBV_DELAY_MS			1000

/* Internal buffer sizes, see av1e_calc_buffer_reqs() */
#define AV1E_MV_COL_SIZE			(ALIGN(12 * 1024, 4096) + 4096)
#define AV1E_CDF_SIZE				(48 * 1024)
#define AV1E_ART_SIZE				(1 * 1024)
#define AV1E_TEMP_SIZE_4K			(555 * 1024)
#define AV1E_TEMP_SIZE_8K			(1108 * 1024)
#define AV1E_MAX_INT_BUF_COUNT			8

typedef int (*av1e_session_cmd_fn)(struct av1e_session *sess, const void *arg);

static u32 av1e_session_build_qp(u32 qp_i, u32 qp_p, u32 qp_b, u32 layer)
{
	return FIELD_PREP(HFI_QP_PACKED_I, qp_i) | FIELD_PREP(HFI_QP_PACKED_P, qp_p) |
	       FIELD_PREP(HFI_QP_PACKED_B, qp_b) | FIELD_PREP(HFI_QP_PACKED_ENABLE, 0x7) |
	       FIELD_PREP(HFI_QP_PACKED_LAYERS, layer);
}

static void av1e_session_set_state(struct av1e_session *sess, enum av1e_session_state state)
{
	spin_lock(&sess->core->sess_lock);
	sess->state = state;
	spin_unlock(&sess->core->sess_lock);

	wake_up_all(&sess->state_wq);
}

static enum av1e_session_state av1e_session_get_state(struct av1e_session *sess)
{
	enum av1e_session_state state;

	spin_lock(&sess->core->sess_lock);
	state = sess->state;
	spin_unlock(&sess->core->sess_lock);

	return state;
}

static bool av1e_session_fence_done(struct av1e_core *core, u32 fence_id)
{
	return (s32)(READ_ONCE(core->completed_fence_id) - fence_id) >= 0;
}

static bool av1e_session_fence_space(struct av1e_core *core)
{
	return READ_ONCE(core->last_fence_id) - READ_ONCE(core->completed_fence_id) <
	       core->hfi.queue_info.max_dma_queue_entries;
}

/* The FW that @sess was started on is still running */
static bool av1e_session_alive(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;

	return READ_ONCE(core->state) == AV1E_CORE_INIT &&
	       READ_ONCE(core->boot_id) == sess->boot_id;
}

/*
 * Wait until the FW has consumed @fence_id. Returns 0 when done, also when the
 * core failed or was reset since that FW is not running anymore then.
 */
static int av1e_session_wait_fence(struct av1e_session *sess, u32 fence_id)
{
	struct av1e_core *core = sess->core;
	long ret;

	ret = wait_event_timeout(core->fence_wq,
				 !av1e_session_alive(sess) ||
				 av1e_session_fence_done(core, fence_id),
				 msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));
	if (!ret) {
		dev_err(core->dev, "timeout waiting for fence %u, completed %u\n", fence_id,
			READ_ONCE(core->completed_fence_id));
		av1e_core_fatal(core, "fence timeout");
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Wrap @fn in start/close fences and ring the doorbell. The sync table has
 * max_dma_queue_entries + 1 entries, at most max_dma_queue_entries
 * submissions are outstanding.
 * Only for a started session, which holds the runtime PM reference.
 */
static int av1e_session_submit(struct av1e_session *sess, av1e_session_cmd_fn fn,
			       const void *arg)
{
	struct av1e_core *core = sess->core;
	u32 max_entries = core->hfi.queue_info.max_dma_queue_entries;
	u32 fence_id, sync_id;
	long wait;
	int ret, ret_close;

	/* A file left open after unbind must not wake the device again */
	if (!av1e_session_alive(sess))
		return -EIO;

	mutex_lock(&core->lock);

	while (av1e_session_alive(sess) && !av1e_session_fence_space(core)) {
		mutex_unlock(&core->lock);
		wait = wait_event_timeout(core->fence_wq,
					  !av1e_session_alive(sess) ||
					  av1e_session_fence_space(core),
					  msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));
		mutex_lock(&core->lock);
		if (!wait) {
			dev_err(core->dev, "session %u: no free fence\n", sess->id);
			av1e_core_fatal(core, "fence queue stuck");
			ret = -ETIMEDOUT;
			goto unlock;
		}
	}

	if (!av1e_session_alive(sess)) {
		ret = -EIO;
		goto unlock;
	}

	/*
	 * Room for a whole submission, so that the close fence cannot fail
	 * after the start one. None is larger than AV1E_HFI_MAX_PKT_SIZE_PER_CMD.
	 */
	if (av1e_hfi_cmdq_space(core) <= AV1E_HFI_MAX_PKT_SIZE_PER_CMD) {
		dev_err(core->dev, "session %u: CmdQ full\n", sess->id);
		ret = -ENOSPC;
		goto unlock;
	}

	fence_id = core->last_fence_id + 1;
	ret = av1e_hfi_send_start_fence(core, fence_id);
	if (ret)
		goto unlock;

	WRITE_ONCE(core->last_fence_id, fence_id);
	sess->last_fence_id = fence_id;

	ret = fn(sess, arg);

	/* Close the submission even if a packet failed, the FW has the start */
	sync_id = (core->curr_sync_id + 1) % (max_entries + 1);
	ret_close = av1e_hfi_send_close_fence(core, fence_id, sync_id,
					      HFI_SYNC_FLAGS_SET_COMPLETED_FENCE_ID);
	if (!ret_close) {
		core->curr_sync_id = sync_id;
		av1e_vpu_host_int_req(core);
		av1e_core_kick_hang_check(core, false);
	}

	if (!ret)
		ret = ret_close;

unlock:
	mutex_unlock(&core->lock);

	return ret;
}

static int av1e_sess_send(struct av1e_session *sess, u32 cmd_prop, u32 payload)
{
	return av1e_hfi_send_cmd_prop(sess->core, cmd_prop, payload, sess->id);
}

static int av1e_session_send_basic_prop(struct av1e_session *sess)
{
	struct av1e_session_prop *p = &sess->prop;
	u32 quality_mode;
	int ret;

	ret = av1e_sess_send(sess, HFI_PROP_DX_ARCH_VERSION, HFI_DX_ARCH_VERSION_DX11);
	if (ret)
		return ret;

	ret = av1e_sess_send(sess, HFI_PROP_PROFILE, p->profile);
	if (ret)
		return ret;

	ret = av1e_sess_send(sess, HFI_PROP_LEVEL, p->level);
	if (ret)
		return ret;

	ret = av1e_sess_send(sess, HFI_PROP_TIER, p->tier);
	if (ret)
		return ret;

	ret = av1e_sess_send(sess, HFI_PROP_FRAME_RATE, p->frame_rate);
	if (ret)
		return ret;

	ret = av1e_sess_send(sess, HFI_PROP_BUFFER_MAX_NUM_REFERENCE, p->max_num_refs);
	if (ret)
		return ret;

	if (p->low_power || p->quality_vs_speed <= 50)
		quality_mode = HFI_MODE_POWER_SAVE;
	else
		quality_mode = HFI_MODE_MAX_QUALITY;
	ret = av1e_sess_send(sess, HFI_PROP_QUALITY_MODE, quality_mode);
	if (ret)
		return ret;

	ret = av1e_sess_send(sess, HFI_PROP_MAX_B_FRAMES, p->max_b_frames);
	if (ret)
		return ret;

	/* The FW counts the frames after the key frame, V4L2 the key frame too */
	ret = av1e_sess_send(sess, HFI_PROP_MAX_GOP_FRAMES, p->gop_size - 1);
	if (ret)
		return ret;

	/* The FW takes the inverted flag, 1 for a non-secure session */
	ret = av1e_sess_send(sess, HFI_PROP_SECURE, p->secure ? 0 : 1);
	if (ret)
		return ret;

	/* The FW takes the frame size here, not a sample aspect ratio */
	return av1e_sess_send(sess, HFI_PROP_PIXEL_ASPECT_RATIO,
			      (p->output_width << 16) | (p->output_height & 0xffff));
}

static int av1e_session_send_int_buffers(struct av1e_session *sess)
{
	static const u32 types[] = { HFI_BUFFER_LINE, HFI_BUFFER_DPB };
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(types); i++) {
		ret = av1e_hfi_send_cmd_buffer(sess->core, types[i], sess->prop.secure,
					       sess->int_buffer[i].daddr,
					       sess->int_buffer[i].size, sess->id);
		if (ret)
			return ret;
	}

	return 0;
}

static int av1e_session_send_rc_prop(struct av1e_session *sess)
{
	struct av1e_session_prop *p = &sess->prop;
	u32 rc, peak = 0, qp;
	int ret;

	switch (p->rc_mode) {
	case AV1E_RC_CBR:
		rc = HFI_RC_CBR_CFR;
		peak = p->bitrate;
		break;
	case AV1E_RC_PEAK_CONSTRAINED_VBR:
		rc = HFI_RC_VBR_CFR;
		peak = p->peak_bitrate;
		break;
	case AV1E_RC_QUALITY:
	default:
		rc = HFI_RC_OFF;
		break;
	}

	ret = av1e_sess_send(sess, HFI_PROP_RATE_CONTROL, rc);
	if (ret)
		return ret;

	/* The peak the FW has, a dynamic bitrate is checked against it */
	p->peak_bitrate = peak;
	if (peak) {
		ret = av1e_sess_send(sess, HFI_PROP_TOTAL_PEAK_BITRATE, peak);
		if (ret)
			return ret;
	}

	if (p->rc_mode != AV1E_RC_QUALITY) {
		ret = av1e_sess_send(sess, HFI_PROP_VBV_DELAY, AV1E_VBV_DELAY_MS);
		if (ret)
			return ret;

		ret = av1e_sess_send(sess, HFI_PROP_TOTAL_BITRATE, p->bitrate);
		if (ret)
			return ret;
	}

	qp = av1e_session_build_qp(p->initial_qp, p->initial_qp, p->initial_qp, 0);
	ret = av1e_sess_send(sess, HFI_PROP_QP_PACKED, qp);
	if (ret)
		return ret;

	qp = av1e_session_build_qp(p->min_qp, p->min_qp, p->min_qp, 0);
	ret = av1e_sess_send(sess, HFI_PROP_MIN_QP_PACKED, qp);
	if (ret)
		return ret;

	qp = av1e_session_build_qp(p->max_qp, p->max_qp, p->max_qp, 0);

	return av1e_sess_send(sess, HFI_PROP_MAX_QP_PACKED, qp);
}

static int av1e_session_send_format_prop(struct av1e_session *sess)
{
	struct av1e_session_prop *p = &sess->prop;
	int ret;

	ret = av1e_sess_send(sess, HFI_PROP_COLOR_FORMAT, p->color_format);
	if (ret)
		return ret;

	ret = av1e_hfi_send_multi_payload(sess->core, HFI_PROP_LINEAR_STRIDE_SCANLINE,
					  &sess->yuv_req, sess->id);
	if (ret)
		return ret;

	return av1e_sess_send(sess, HFI_PROP_BITSTREAM_RESOLUTION,
			      FIELD_PREP(HFI_BITSTREAM_RESOLUTION_WIDTH, p->output_width) |
			      FIELD_PREP(HFI_BITSTREAM_RESOLUTION_HEIGHT, p->output_height));
}

/*
 * LTR, hierarchical layers, intra refresh and tiles are not exposed by the
 * V4L2 interface yet and nothing is sent for them while they are off, only
 * the look ahead is always sent.
 */
static int av1e_session_send_adv_prop(struct av1e_session *sess)
{
	struct av1e_session_prop *p = &sess->prop;
	u32 look_ahead;

	look_ahead = (p->max_b_frames && !p->low_power) ? p->max_b_frames : 0;

	return av1e_sess_send(sess, HFI_PROP_AV1_MAX_LOOK_AHEAD_FRAMES, look_ahead);
}

static int av1e_session_cmd_start(struct av1e_session *sess, const void *arg)
{
	struct av1e_core *core = sess->core;
	int ret;

	ret = av1e_sess_send(sess, HFI_CMD_OPEN, sess->id);
	if (ret)
		return ret;

	ret = av1e_session_send_basic_prop(sess);
	if (ret)
		return ret;

	ret = av1e_session_send_int_buffers(sess);
	if (ret)
		return ret;

	ret = av1e_session_send_rc_prop(sess);
	if (ret)
		return ret;

	ret = av1e_session_send_format_prop(sess);
	if (ret)
		return ret;

	ret = av1e_session_send_adv_prop(sess);
	if (ret)
		return ret;

	ret = av1e_hfi_send_multi_payload(core, HFI_CMD_SESSION_GET_SEQ_HEADER, &sess->seq_hdr,
					  sess->id);
	if (ret)
		return ret;

	return av1e_sess_send(sess, HFI_CMD_START, 0);
}

static int av1e_session_cmd_stop(struct av1e_session *sess, const void *arg)
{
	int ret;

	ret = av1e_sess_send(sess, HFI_CMD_STOP, 0);
	if (ret)
		return ret;

	return av1e_sess_send(sess, HFI_CMD_CLOSE, 0);
}

static int av1e_session_cmd_drain(struct av1e_session *sess, const void *arg)
{
	/* Under core->lock: a STOP submitted before this one wins */
	if (av1e_session_get_state(sess) != AV1E_SESS_DRAINING)
		return -EINVAL;

	return av1e_sess_send(sess, HFI_CMD_DRAIN, 0);
}

struct av1e_session_frame_args {
	const struct av1e_enc_frame *frame;
	struct av1e_dyn_props *dyn;
};

/* Load in MB/s: fps * DIV_ROUND_UP(width, 16) * DIV_ROUND_UP(height, 16) */
static u32 av1e_session_mbps(const struct av1e_session_prop *p)
{
	u64 mbps = DIV_ROUND_UP_ULL(p->frame_rate, 1 << 16) *
		   DIV_ROUND_UP(p->input_width, 16) * DIV_ROUND_UP(p->input_height, 16);

	return min_t(u64, mbps, U32_MAX);
}

/* Dynamic properties, the subset V4L2 can change while streaming */
static int av1e_session_send_dyn_props(struct av1e_session *sess, struct av1e_dyn_props *dyn)
{
	struct av1e_session_prop *p = &sess->prop;
	int ret;

	if (dyn->frame_rate_chng) {
		ret = av1e_sess_send(sess, HFI_PROP_FRAME_RATE, dyn->frame_rate);
		if (ret)
			return ret;
		p->frame_rate = dyn->frame_rate;
		dyn->frame_rate_chng = false;
		/* Submitted under core->lock */
		WRITE_ONCE(sess->mbps, av1e_session_mbps(p));
		av1e_core_update_load(sess->core);
	}

	if (dyn->bitrate_chng && p->rc_mode != AV1E_RC_QUALITY) {
		/* Raised first, the FW never has a bitrate above the peak */
		if (dyn->bitrate > p->peak_bitrate) {
			ret = av1e_sess_send(sess, HFI_PROP_TOTAL_PEAK_BITRATE, dyn->bitrate);
			if (ret)
				return ret;
			p->peak_bitrate = dyn->bitrate;
		}

		ret = av1e_sess_send(sess, HFI_PROP_TOTAL_BITRATE, dyn->bitrate);
		if (ret)
			return ret;
		p->bitrate = dyn->bitrate;
	}
	dyn->bitrate_chng = false;

	if (dyn->inject_key_frame) {
		ret = av1e_sess_send(sess, HFI_PROP_REQUEST_SYNC_FRAME,
				     HFI_SYNC_FRAME_REQUEST_WITH_PREFIX_SEQ_HDR);
		if (ret)
			return ret;
		dyn->inject_key_frame = false;
	}

	return 0;
}

/* Frames and drains are accepted from STARTED until the session stops or fails */
static bool av1e_session_can_encode(enum av1e_session_state state)
{
	return state == AV1E_SESS_STARTED || state == AV1E_SESS_ACTIVE ||
	       state == AV1E_SESS_DRAINED;
}

static int av1e_session_cmd_frame(struct av1e_session *sess, const void *arg)
{
	const struct av1e_session_frame_args *args = arg;
	int ret;

	/* Under core->lock: a STOP submitted before this one wins */
	if (!av1e_session_can_encode(av1e_session_get_state(sess)))
		return -EINVAL;

	if (args->dyn) {
		ret = av1e_session_send_dyn_props(sess, args->dyn);
		if (ret)
			return ret;
	}

	return av1e_hfi_send_multi_payload(sess->core, HFI_CMD_SESSION_ENC_FRAME, args->frame,
					   sess->id);
}

/*
 * Linear NV12 only. Fills @r (input layout) and @bits_size, with no session
 * so that the format ioctls can use it.
 *
 * @int_size (LINE, DPB) is filled too, and @p->max_num_refs is raised
 * to what the GOP needs.
 */
int av1e_calc_buffer_reqs(struct av1e_session_prop *p, struct av1e_res_reqs *r,
			  u32 int_size[2], u32 *bits_size)
{
	u32 y_size, uv_size;
	u32 y_width, y_height, uv_width;
	u32 num_refs = 1, count = 1, temp_size;
	u32 fbc_y, fbc_uv, sub_sample;

	if (!p->input_width || !p->input_height)
		return -EINVAL;

	if (p->color_format != HFI_COLOR_FMT_NV12)
		return -EOPNOTSUPP;

	memset(r, 0, sizeof(*r));

	r->stride[1] = ALIGN(p->input_width, AV1E_NV12_STRIDE_ALIGN);
	r->height[1] = ALIGN((p->input_height + 1) / 2, AV1E_NV12_HEIGHT_ALIGN);
	r->size[1] = ALIGN(r->stride[1] * r->height[1], AV1E_NV12_SIZE_ALIGN);
	r->height[1] *= 2;
	r->size[1] *= 2;

	r->stride[3] = ALIGN(p->input_width, AV1E_NV12_STRIDE_ALIGN);
	r->height[3] = ALIGN((p->input_height + 1) / 2, AV1E_NV12_HEIGHT_ALIGN);
	r->height[3] = ALIGN((r->height[3] + 1) / 2, AV1E_NV12_HEIGHT_ALIGN);
	r->size[3] = ALIGN(r->stride[3] * r->height[3], AV1E_NV12_SIZE_ALIGN);
	r->height[3] *= 2;
	r->size[3] *= 2;

	y_width = r->stride[1];
	y_height = r->height[1];
	uv_width = r->stride[3];
	y_size = r->size[1];
	uv_size = r->size[3];

	if (p->gop_size == 1)
		num_refs = 0;
	else if (!p->low_power && p->max_b_frames)
		num_refs = 2;

	p->max_num_refs = max(p->max_num_refs, num_refs);

	if (p->gop_size != 1)
		count = min_t(u32, count + p->max_num_refs, AV1E_MAX_INT_BUF_COUNT);

	temp_size = p->output_width <= 4096 ? AV1E_TEMP_SIZE_4K : AV1E_TEMP_SIZE_8K;
	fbc_y = (ALIGN(y_width, 256) * ALIGN(y_height, 64)) / 32;
	fbc_uv = (ALIGN(uv_width, 256) * ALIGN(y_height, 64)) / 32;
	sub_sample = ALIGN(y_width / 4, 64) * ALIGN(y_height / 4, 64);

	int_size[0] = count * (AV1E_MV_COL_SIZE + fbc_y + fbc_uv + sub_sample) +
		      AV1E_CDF_SIZE + AV1E_ART_SIZE + temp_size;
	int_size[1] = count * (y_size + uv_size);
	*bits_size = ALIGN((y_size + uv_size) / 2, AV1E_BUFFER_START_ALIGN);

	return 0;
}

static void av1e_session_free_buffers(struct av1e_session *sess)
{
	struct device *dev = sess->core->dev;
	struct av1e_dma_buf *buf;
	int i;

	for (i = 0; i < ARRAY_SIZE(sess->int_buffer); i++) {
		buf = &sess->int_buffer[i];
		if (buf->size)
			dma_free_attrs(dev, buf->size, buf->kva, buf->daddr, buf->attrs);
		memset(buf, 0, sizeof(*buf));
	}

	buf = &sess->seq_hdr.buff;
	if (buf->size)
		dma_free_attrs(dev, buf->size, buf->kva, buf->daddr, buf->attrs);
	memset(buf, 0, sizeof(*buf));
}

struct av1e_dead_buf {
	struct list_head list;
	struct av1e_dma_buf buf;
};

/* Called with core->lock held */
static void av1e_session_defer_buf(struct av1e_core *core, struct av1e_dma_buf *buf)
{
	struct av1e_dead_buf *dead;

	if (!buf->size)
		return;

	/* Without memory the buffer is leaked, never freed under the FW */
	dead = kzalloc_obj(*dead);
	if (dead) {
		dead->buf = *buf;
		list_add_tail(&dead->list, &core->dead_bufs);
	}
	memset(buf, 0, sizeof(*buf));
}

/* Called with core->lock held, once the core is in reset */
void av1e_session_free_dead_bufs(struct av1e_core *core)
{
	struct av1e_dead_buf *dead, *tmp;

	list_for_each_entry_safe(dead, tmp, &core->dead_bufs, list) {
		dma_free_attrs(core->dev, dead->buf.size, dead->buf.kva, dead->buf.daddr,
			       dead->buf.attrs);
		list_del(&dead->list);
		kfree(dead);
	}
}

static int av1e_session_alloc_buf(struct device *dev, struct av1e_dma_buf *buf, size_t size,
				  unsigned long attrs)
{
	buf->size = ALIGN(size, AV1E_BUFFER_START_ALIGN);
	buf->attrs = attrs;
	buf->kva = dma_alloc_attrs(dev, buf->size, &buf->daddr, GFP_KERNEL, attrs);
	if (!buf->kva) {
		buf->size = 0;
		return -ENOMEM;
	}

	return 0;
}

/*
 * The LINE and DPB internal buffers are sized by the buffer requirements
 * above, the sequence header buffer like the bitstream buffer.
 */
static int av1e_session_alloc_buffers(struct av1e_session *sess)
{
	struct device *dev = sess->core->dev;
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(sess->int_buffer); i++) {
		ret = av1e_session_alloc_buf(dev, &sess->int_buffer[i], sess->int_buff_size[i],
					     DMA_ATTR_NO_KERNEL_MAPPING);
		if (ret)
			goto err_free;
	}

	ret = av1e_session_alloc_buf(dev, &sess->seq_hdr.buff, sess->bits_buff_size, 0);
	if (ret)
		goto err_free;

	sess->seq_hdr.buff_size = sess->seq_hdr.buff.size;
	sess->seq_hdr.done_buff = 0;
	sess->seq_hdr.done_buff_size = 0;
	sess->seq_hdr.len = 0;

	return 0;

err_free:
	av1e_session_free_buffers(sess);

	return ret;
}

/*
 * The DRAIN response only comes after the frames before it, its fence is
 * done long before. No response and no frame for the HW timeout: the FW hung.
 */
static void av1e_session_drain_work(struct work_struct *work)
{
	struct av1e_session *sess = container_of(to_delayed_work(work), struct av1e_session,
						 drain_work);

	if (av1e_session_get_state(sess) == AV1E_SESS_DRAINING && av1e_session_alive(sess)) {
		dev_err(sess->core->dev, "session %u: no DRAIN response\n", sess->id);
		av1e_core_fatal(sess->core, "drain timeout");
	}
}

void av1e_session_init(struct av1e_core *core, struct av1e_session *sess,
		       const struct av1e_session_ops *ops, void *priv)
{
	memset(sess, 0, sizeof(*sess));
	sess->core = core;
	sess->ops = ops;
	sess->priv = priv;
	sess->state = AV1E_SESS_INACTIVE;
	INIT_LIST_HEAD(&sess->list);
	init_waitqueue_head(&sess->state_wq);
	INIT_DELAYED_WORK(&sess->drain_work, av1e_session_drain_work);
}

/* Allocate the session id and add the session to core->sessions */
int av1e_session_create(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;
	int id;

	id = ida_alloc_range(&core->sess_ida, 1, AV1E_MAX_SESSIONS, GFP_KERNEL);
	if (id < 0)
		return id == -ENOSPC ? -EBUSY : id;

	sess->id = id;

	spin_lock(&core->sess_lock);
	sess->state = AV1E_SESS_CREATED;
	list_add_tail(&sess->list, &core->sessions);
	spin_unlock(&core->sess_lock);

	return 0;
}

/* Only after av1e_session_init() */
void av1e_session_destroy(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;

	if (!sess->id)
		return;

	av1e_session_stop(sess);

	spin_lock(&core->sess_lock);
	list_del_init(&sess->list);
	sess->state = AV1E_SESS_INACTIVE;
	spin_unlock(&core->sess_lock);

	/* The IRQ thread may still be using the session it looked up */
	synchronize_irq(core->irq);
	/* Nothing finds the session now, the drain timeout cannot come back */
	cancel_delayed_work_sync(&sess->drain_work);

	ida_free(&core->sess_ida, sess->id);
	sess->id = 0;
}

static bool av1e_session_state_left(struct av1e_session *sess, enum av1e_session_state state)
{
	return av1e_session_get_state(sess) != state || !av1e_session_alive(sess);
}

static void av1e_session_set_load(struct av1e_session *sess, u32 mbps)
{
	struct av1e_core *core = sess->core;

	mutex_lock(&core->lock);
	WRITE_ONCE(sess->mbps, mbps);
	av1e_core_update_load(core);
	mutex_unlock(&core->lock);
}

/*
 * The FW holds frames and answers a DRAIN long after the doorbell, so the
 * runtime PM reference covers the started session, not each submission.
 * Warm boots a collapsed core. Not under core->lock, the PM callbacks take it.
 * Once remove has dropped the session references, none is taken anymore.
 */
static int av1e_session_pm_get(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;
	bool removed;
	int ret;

	ret = pm_runtime_resume_and_get(core->dev);
	if (ret)
		return ret;

	spin_lock(&core->sess_lock);
	removed = READ_ONCE(core->removed);
	if (!removed)
		sess->pm_ref = true;
	spin_unlock(&core->sess_lock);

	if (removed) {
		pm_runtime_put_noidle(core->dev);
		return -ENODEV;
	}

	return 0;
}

/* Not under core->lock */
static void av1e_session_pm_put(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;
	bool held;

	spin_lock(&core->sess_lock);
	held = sess->pm_ref;
	sess->pm_ref = false;
	spin_unlock(&core->sess_lock);

	if (held)
		pm_runtime_put_autosuspend(core->dev);
}

int av1e_session_start(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;
	enum av1e_session_state state;
	int ret;

	state = av1e_session_get_state(sess);
	if (state != AV1E_SESS_CREATED) {
		dev_err(core->dev, "session %u: start in state %d\n", sess->id, state);
		return -EINVAL;
	}

	ret = av1e_calc_buffer_reqs(&sess->prop, &sess->yuv_req, sess->int_buff_size,
				    &sess->bits_buff_size);
	if (ret)
		return ret;

	ret = av1e_session_pm_get(sess);
	if (ret)
		return ret;

	ret = av1e_session_alloc_buffers(sess);
	if (ret) {
		av1e_session_pm_put(sess);
		return ret;
	}

	/* Before submitting, the OPEN response moves the session on */
	sess->boot_id = READ_ONCE(core->boot_id);
	av1e_session_set_state(sess, AV1E_SESS_STARTING);
	av1e_session_set_load(sess, av1e_session_mbps(&sess->prop));

	ret = av1e_session_submit(sess, av1e_session_cmd_start, NULL);
	if (ret)
		goto err_stop;

	wait_event_timeout(sess->state_wq, av1e_session_state_left(sess, AV1E_SESS_STARTING),
			   msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));

	state = av1e_session_get_state(sess);
	if (state != AV1E_SESS_STARTED) {
		dev_err(core->dev, "session %u: start failed, state %d\n", sess->id, state);
		ret = -EIO;
		if (state == AV1E_SESS_STARTING) {
			av1e_core_fatal(core, "no OPEN response");
			ret = -ETIMEDOUT;
		}
		goto err_stop;
	}

	dev_dbg(core->dev, "session %u started %ux%u, int %u/%u bits %u\n", sess->id,
		sess->prop.input_width, sess->prop.input_height, sess->int_buff_size[0],
		sess->int_buff_size[1], sess->bits_buff_size);

	return 0;

err_stop:
	av1e_session_stop(sess);

	return ret;
}

/*
 * Waits for the CLOSE response and for the submission to be consumed, after
 * that the FW does not touch any session buffer.
 */
int av1e_session_stop(struct av1e_session *sess)
{
	struct av1e_core *core = sess->core;
	enum av1e_session_state state;
	bool fw_alive, sent = false;
	int ret = 0, i;

	state = av1e_session_get_state(sess);
	if (state == AV1E_SESS_INACTIVE || state == AV1E_SESS_CREATED)
		return 0;

	fw_alive = av1e_session_alive(sess);
	if (state != AV1E_SESS_STOPPING && state != AV1E_SESS_STOPPED && fw_alive) {
		av1e_session_set_state(sess, AV1E_SESS_STOPPING);

		ret = av1e_session_submit(sess, av1e_session_cmd_stop, NULL);
		if (!ret) {
			sent = true;
			/* A session error on the way does not end it, the CLOSE still comes */
			wait_event_timeout(sess->state_wq,
					   av1e_session_get_state(sess) == AV1E_SESS_STOPPED ||
					   !av1e_session_alive(sess),
					   msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));
			ret = av1e_session_wait_fence(sess, sess->last_fence_id);
		}

		state = av1e_session_get_state(sess);
		if (state != AV1E_SESS_STOPPED) {
			dev_err(core->dev, "session %u: stop failed, state %d\n", sess->id, state);
			/*
			 * The FW keeps the session either way, only a reset drops it.
			 * A core reset and booted again since then has no such session.
			 */
			if ((state == AV1E_SESS_STOPPING || state == AV1E_SESS_ERROR) &&
			    av1e_session_alive(sess))
				av1e_core_fatal(core,
						sent ? "no CLOSE response" : "CLOSE not sent");
			if (!ret)
				ret = -EIO;
		}
	}

	/* Out of DRAINING, nothing arms the timeout again. Does not take core->lock */
	cancel_delayed_work_sync(&sess->drain_work);

	/*
	 * The FW of a failed core may still be encoding, into buffers the
	 * caller hands back to user space next. Stop it first.
	 */
	if (READ_ONCE(core->state) == AV1E_CORE_ERROR &&
	    READ_ONCE(core->boot_id) == sess->boot_id)
		av1e_core_reset_failed(core);

	/*
	 * Unless the FW closed the session or the core was reset since it
	 * started, it may still write to the buffers. Keep them until the core
	 * is reset rather than risk a stray write into reused memory.
	 */
	mutex_lock(&core->lock);
	if ((fw_alive && !ret) || core->state == AV1E_CORE_DEINIT ||
	    core->boot_id != sess->boot_id) {
		av1e_session_free_buffers(sess);
	} else {
		dev_warn(core->dev, "session %u: buffers kept until the core is reset\n",
			 sess->id);
		for (i = 0; i < ARRAY_SIZE(sess->int_buffer); i++)
			av1e_session_defer_buf(core, &sess->int_buffer[i]);
		av1e_session_defer_buf(core, &sess->seq_hdr.buff);
	}
	WRITE_ONCE(sess->mbps, 0);
	av1e_core_update_load(core);
	mutex_unlock(&core->lock);

	av1e_session_set_state(sess, AV1E_SESS_CREATED);
	/* Last, the FW is done with the session or the core was reset */
	av1e_session_pm_put(sess);

	return ret;
}

int av1e_session_process_frame(struct av1e_session *sess, const struct av1e_enc_frame *frame,
			       struct av1e_dyn_props *dyn)
{
	struct av1e_session_frame_args args = { .frame = frame, .dyn = dyn };
	int ret;

	if (!av1e_session_can_encode(av1e_session_get_state(sess)))
		return -EINVAL;

	ret = av1e_session_submit(sess, av1e_session_cmd_frame, &args);
	if (ret)
		return ret;

	spin_lock(&sess->core->sess_lock);
	if (sess->state == AV1E_SESS_STARTED || sess->state == AV1E_SESS_DRAINED)
		sess->state = AV1E_SESS_ACTIVE;
	spin_unlock(&sess->core->sess_lock);

	return 0;
}

int av1e_session_drain(struct av1e_session *sess)
{
	enum av1e_session_state prev;
	bool can_drain;
	int ret;

	spin_lock(&sess->core->sess_lock);
	prev = sess->state;
	can_drain = av1e_session_can_encode(prev);
	if (can_drain)
		sess->state = AV1E_SESS_DRAINING;
	spin_unlock(&sess->core->sess_lock);

	if (!can_drain)
		return -EINVAL;

	ret = av1e_session_submit(sess, av1e_session_cmd_drain, NULL);

	/* A stop, an error or the DRAIN response since then keeps its state */
	spin_lock(&sess->core->sess_lock);
	if (sess->state == AV1E_SESS_DRAINING) {
		if (ret)
			sess->state = prev;
		else
			queue_delayed_work(system_freezable_wq, &sess->drain_work,
					   msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));
	}
	spin_unlock(&sess->core->sess_lock);
	if (ret)
		wake_up_all(&sess->state_wq);

	return ret;
}

/* Fence completion: wake the submitters that wait for space or for a fence */
void av1e_session_process_fence(struct av1e_core *core)
{
	u32 *sync = (u32 *)core->hfi.sync_buffer.kva;
	u32 fence, sync_id;

	if (!sync)
		return;

	/* Read the sync buffer after the FW interrupt that announced it */
	rmb();
	fence = READ_ONCE(sync[HFI_SYNC_BUFFER_COMPLETED_FENCE_ID]);
	sync_id = READ_ONCE(sync[HFI_SYNC_BUFFER_COMPLETED_SYNC_ID]);

	if (sync_id > core->hfi.queue_info.max_dma_queue_entries) {
		dev_err(core->dev, "invalid sync id %u\n", sync_id);
		av1e_core_fatal(core, "sync buffer corrupt");
		return;
	}

	if (fence != READ_ONCE(core->completed_fence_id)) {
		dev_dbg(core->dev, "fence %u sync %u completed\n", fence, sync_id);
		WRITE_ONCE(core->completed_fence_id, fence);
		av1e_core_kick_hang_check(core, true);
		wake_up_all(&core->fence_wq);
	}
}

/* Called with core->sess_lock held */
static void av1e_session_error_locked(struct av1e_session *sess)
{
	if (sess->state == AV1E_SESS_ERROR)
		return;

	sess->state = AV1E_SESS_ERROR;
	if (sess->ops && sess->ops->error)
		sess->ops->error(sess);
	wake_up_all(&sess->state_wq);
}

static void av1e_session_error(struct av1e_session *sess)
{
	spin_lock(&sess->core->sess_lock);
	av1e_session_error_locked(sess);
	spin_unlock(&sess->core->sess_lock);
}

/*
 * At remove, after av1e_core_deinit(): drop the runtime PM references of the
 * started sessions, their stop then puts none.
 */
void av1e_session_put_pm_refs(struct av1e_core *core)
{
	struct av1e_session *sess;
	u32 refs = 0;

	spin_lock(&core->sess_lock);
	list_for_each_entry(sess, &core->sessions, list) {
		refs += sess->pm_ref;
		sess->pm_ref = false;
	}
	spin_unlock(&core->sess_lock);

	while (refs--)
		pm_runtime_put_noidle(core->dev);
}

/*
 * Fail every session on a FW failure and at remove. A session that is not
 * started has nothing in the FW, it starts again on the next boot.
 */
void av1e_session_error_all(struct av1e_core *core)
{
	struct av1e_session *sess;

	spin_lock(&core->sess_lock);
	list_for_each_entry(sess, &core->sessions, list)
		if (sess->state != AV1E_SESS_INACTIVE && sess->state != AV1E_SESS_CREATED)
			av1e_session_error_locked(sess);
	spin_unlock(&core->sess_lock);

	wake_up_all(&core->fence_wq);
}

/*
 * Move @sess from @from to @to if it is in @from. Returns false if the
 * session was in another state.
 */
static bool av1e_session_transition(struct av1e_session *sess, enum av1e_session_state from,
				    enum av1e_session_state to)
{
	bool ok;

	spin_lock(&sess->core->sess_lock);
	ok = sess->state == from;
	if (ok)
		sess->state = to;
	spin_unlock(&sess->core->sess_lock);

	wake_up_all(&sess->state_wq);

	return ok;
}

static bool av1e_session_pkt_has(struct av1e_hfi_pkt *pkt, size_t payload_size)
{
	return pkt->header.size >= sizeof(pkt->header) + sizeof(pkt->packet) + payload_size;
}

/* Handle one MsgQ packet. Runs in the IRQ thread. */
void av1e_session_process_msg_pkt(struct av1e_core *core, struct av1e_hfi_pkt *pkt)
{
	u32 sess_id = pkt->header.session_id;
	u32 type = pkt->packet.type;
	u32 flags = pkt->packet.flags;
	struct av1e_session *sess = NULL, *s;
	bool ok, stale;

	if (!sess_id || sess_id > AV1E_MAX_SESSIONS) {
		dev_err_ratelimited(core->dev, "MsgQ: invalid session %u, type 0x%08x\n",
				    sess_id, type);
		return;
	}

	/* The session stays valid until destroy, which waits for this thread */
	spin_lock(&core->sess_lock);
	list_for_each_entry(s, &core->sessions, list) {
		if (s->id == sess_id) {
			sess = s;
			break;
		}
	}
	spin_unlock(&core->sess_lock);

	if (!sess) {
		dev_err_ratelimited(core->dev, "MsgQ: session %u not found, type 0x%08x\n",
				    sess_id, type);
		return;
	}

	ok = (flags & HFI_FW_FLAGS_SUCCESS) &&
	     !(flags & (HFI_FW_FLAGS_SESSION_ERROR | HFI_FW_FLAGS_SYSTEM_ERROR));

	dev_dbg(core->dev, "MsgQ: session %u type 0x%08x flags 0x%x\n", sess_id, type, flags);

	switch (type) {
	case HFI_CMD_SESSION_ENC_FRAME:
		if (!av1e_session_pkt_has(pkt, offsetof(struct av1e_hfi_cmd_encode_frame_done,
							reserved))) {
			dev_err(core->dev, "session %u: short ENC_FRAME done %u\n", sess_id,
				pkt->header.size);
			av1e_session_error(sess);
			break;
		}
		if (!ok)
			dev_err(core->dev, "session %u: encode error 0x%x flags 0x%x tag %u\n",
				sess_id, pkt->enc_frame_done.error_type, flags,
				pkt->enc_frame_done.tag);
		/* The FW is still working through the frames before the drain */
		spin_lock(&core->sess_lock);
		if (sess->state == AV1E_SESS_DRAINING)
			mod_delayed_work(system_freezable_wq, &sess->drain_work,
					 msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));
		spin_unlock(&core->sess_lock);
		if (sess->ops && sess->ops->frame_done)
			sess->ops->frame_done(sess, &pkt->enc_frame_done, !ok);
		/* The buffer is returned first, then a broken session fails */
		if (flags & (HFI_FW_FLAGS_SESSION_ERROR | HFI_FW_FLAGS_SYSTEM_ERROR))
			av1e_session_error(sess);
		break;
	case HFI_CMD_SESSION_GET_SEQ_HEADER:
		if (!av1e_session_pkt_has(pkt, sizeof(pkt->seq_hdr_done))) {
			dev_err(core->dev, "session %u: short seq header reply, flags 0x%x\n",
				sess_id, flags);
			break;
		}
		if (!ok) {
			dev_err(core->dev, "session %u: seq header error 0x%x flags 0x%x\n",
				sess_id, pkt->seq_hdr_done.error_type, flags);
			break;
		}
		WRITE_ONCE(sess->seq_hdr.len, min(pkt->seq_hdr_done.seq_header_size,
						  sess->seq_hdr.buff_size));
		dev_dbg(core->dev, "session %u: seq header %u bytes\n", sess_id,
			sess->seq_hdr.len);
		break;
	case HFI_CMD_DRAIN:
		if (!ok) {
			av1e_session_error(sess);
			break;
		}
		cancel_delayed_work(&sess->drain_work);
		if (!av1e_session_transition(sess, AV1E_SESS_DRAINING, AV1E_SESS_DRAINED)) {
			/* A stop ends the drain, the FW still answers it */
			enum av1e_session_state state = av1e_session_get_state(sess);

			if (state != AV1E_SESS_STOPPING && state != AV1E_SESS_STOPPED)
				dev_warn(core->dev, "session %u: unexpected drain done\n", sess_id);
		}
		if (sess->ops && sess->ops->drain_done)
			sess->ops->drain_done(sess);
		break;
	case HFI_CMD_OPEN:
		if (!ok)
			av1e_session_error(sess);
		else if (!av1e_session_transition(sess, AV1E_SESS_STARTING, AV1E_SESS_STARTED))
			dev_warn(core->dev, "session %u: unexpected open done\n", sess_id);
		break;
	case HFI_CMD_CLOSE:
		if (!ok)
			dev_err(core->dev, "session %u: close failed flags 0x%x\n", sess_id, flags);
		/*
		 * The FW session is gone either way. A late CLOSE of a stop
		 * that gave up keeps the state set since then.
		 */
		spin_lock(&core->sess_lock);
		stale = sess->state != AV1E_SESS_STOPPING && sess->state != AV1E_SESS_ERROR;
		if (!stale)
			sess->state = AV1E_SESS_STOPPED;
		spin_unlock(&core->sess_lock);
		if (stale)
			dev_warn(core->dev, "session %u: unexpected close done\n", sess_id);
		wake_up_all(&sess->state_wq);
		break;
	case HFI_CMD_START:
	case HFI_CMD_STOP:
		if (!ok) {
			dev_err(core->dev, "session %u: cmd 0x%08x failed flags 0x%x\n", sess_id,
				type, flags);
			if (type != HFI_CMD_STOP)
				av1e_session_error(sess);
		}
		break;
	case HFI_MSG_EVENT_NOTIFY_2:
		dev_info(core->dev, "session %u: event 0x%x data 0x%x 0x%x\n", sess_id,
			 pkt->event_notify.event_id, pkt->event_notify.data1,
			 pkt->event_notify.data2);
		break;
	default:
		dev_warn(core->dev, "session %u: unhandled pkt 0x%08x\n", sess_id, type);
		break;
	}
}
