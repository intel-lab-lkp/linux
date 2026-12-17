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
#include <linux/interrupt.h>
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

typedef int (*av1e_session_cmd_fn)(struct av1e_session *sess, const void *arg);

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
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Wrap @fn in start/close fences and ring the doorbell. The sync table has
 * max_dma_queue_entries + 1 entries, at most max_dma_queue_entries
 * submissions are outstanding.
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

static int av1e_session_cmd_start(struct av1e_session *sess, const void *arg)
{
	int ret;

	ret = av1e_sess_send(sess, HFI_CMD_OPEN, sess->id);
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

/*
 * Linear NV12 only. Fills @r (input layout) and @bits_size, with no session
 * so that the format ioctls can use it.
 */
int av1e_calc_buffer_reqs(struct av1e_session_prop *p, struct av1e_res_reqs *r,
			  u32 *bits_size)
{
	u32 y_size, uv_size;

	if (!p->input_width || !p->input_height)
		return -EINVAL;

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

	y_size = r->size[1];
	uv_size = r->size[3];

	*bits_size = ALIGN((y_size + uv_size) / 2, AV1E_BUFFER_START_ALIGN);

	return 0;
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

	ida_free(&core->sess_ida, sess->id);
	sess->id = 0;
}

static bool av1e_session_state_left(struct av1e_session *sess, enum av1e_session_state state)
{
	return av1e_session_get_state(sess) != state || !av1e_session_alive(sess);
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

	/* Before submitting, the OPEN response moves the session on */
	sess->boot_id = READ_ONCE(core->boot_id);
	av1e_session_set_state(sess, AV1E_SESS_STARTING);

	ret = av1e_session_submit(sess, av1e_session_cmd_start, NULL);
	if (ret)
		goto err_stop;

	wait_event_timeout(sess->state_wq, av1e_session_state_left(sess, AV1E_SESS_STARTING),
			   msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS));

	state = av1e_session_get_state(sess);
	if (state != AV1E_SESS_STARTED) {
		dev_err(core->dev, "session %u: start failed, state %d\n", sess->id, state);
		ret = -EIO;
		if (state == AV1E_SESS_STARTING)
			ret = -ETIMEDOUT;
		goto err_stop;
	}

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
	bool fw_alive;
	int ret = 0;

	state = av1e_session_get_state(sess);
	if (state == AV1E_SESS_INACTIVE || state == AV1E_SESS_CREATED)
		return 0;

	fw_alive = av1e_session_alive(sess);
	if (state != AV1E_SESS_STOPPING && state != AV1E_SESS_STOPPED && fw_alive) {
		av1e_session_set_state(sess, AV1E_SESS_STOPPING);

		ret = av1e_session_submit(sess, av1e_session_cmd_stop, NULL);
		if (!ret) {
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
			if (!ret)
				ret = -EIO;
		}
	}

	av1e_session_set_state(sess, AV1E_SESS_CREATED);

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
		return;
	}

	if (fence != READ_ONCE(core->completed_fence_id)) {
		dev_dbg(core->dev, "fence %u sync %u completed\n", fence, sync_id);
		WRITE_ONCE(core->completed_fence_id, fence);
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
