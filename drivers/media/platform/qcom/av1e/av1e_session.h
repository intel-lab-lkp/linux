/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_SESSION_H__
#define __AV1E_SESSION_H__

#include <linux/list.h>
#include <linux/types.h>
#include <linux/wait.h>

struct av1e_core;
struct av1e_hfi_pkt;
struct av1e_session;

/* Valid session ids are 1..AV1E_MAX_SESSIONS */
#define AV1E_MAX_SESSIONS			31

#define AV1E_SESS_TIMEOUT_MS			2000

enum av1e_session_state {
	AV1E_SESS_INACTIVE,
	AV1E_SESS_CREATED,
	AV1E_SESS_STARTING,
	AV1E_SESS_STARTED,
	AV1E_SESS_STOPPING,
	AV1E_SESS_STOPPED,
	AV1E_SESS_ERROR,
};

/* Input buffer requirements, plane order is Y meta, Y, UV meta, UV */
struct av1e_res_reqs {
	u32 stride[4];
	u32 height[4];
	u32 size[4];
};

struct av1e_session_prop {
	u32 input_width;
	u32 input_height;
};

/*
 * struct av1e_session_ops - MsgQ events forwarded to the V4L2 instance
 *
 * @error: session or core error. Runs in the IRQ thread with
 *	core->sess_lock held, must not sleep.
 */
struct av1e_session_ops {
	void (*error)(struct av1e_session *sess);
};

/*
 * struct av1e_session - one FW encode session
 *
 * @state is written by the submit path and by the MsgQ handler, both under
 * core->sess_lock.
 * @last_fence_id: fence of the last submission for this session, waited on
 *	before buffers the FW may still access are freed.
 * @boot_id: core->boot_id the session was started on. After a reset the FW
 *	does not know the session, nor its fences.
 */
struct av1e_session {
	struct av1e_core *core;
	const struct av1e_session_ops *ops;
	void *priv;
	struct list_head list;
	u32 id;
	enum av1e_session_state state;
	wait_queue_head_t state_wq;

	struct av1e_session_prop prop;
	struct av1e_res_reqs yuv_req;
	u32 bits_buff_size;
	u32 last_fence_id;
	u32 boot_id;
};

void av1e_session_init(struct av1e_core *core, struct av1e_session *sess,
		       const struct av1e_session_ops *ops, void *priv);
int av1e_calc_buffer_reqs(struct av1e_session_prop *p, struct av1e_res_reqs *r,
			  u32 *bits_size);

int av1e_session_create(struct av1e_session *sess);
void av1e_session_destroy(struct av1e_session *sess);
int av1e_session_start(struct av1e_session *sess);
int av1e_session_stop(struct av1e_session *sess);

void av1e_session_process_msg_pkt(struct av1e_core *core, struct av1e_hfi_pkt *pkt);
void av1e_session_process_fence(struct av1e_core *core);

#endif
