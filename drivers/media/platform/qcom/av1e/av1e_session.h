/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_SESSION_H__
#define __AV1E_SESSION_H__

#include <linux/list.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

struct av1e_core;
struct av1e_hfi_cmd_encode_frame_done;
struct av1e_hfi_pkt;
struct av1e_session;

/* Valid session ids are 1..AV1E_MAX_SESSIONS */
#define AV1E_MAX_SESSIONS			31

#define AV1E_SESS_TIMEOUT_MS			2000
/* Longer than a HW response, so that idle means idle */
#define AV1E_AUTOSUSPEND_DELAY_MS		(AV1E_SESS_TIMEOUT_MS + 500)

enum av1e_session_state {
	AV1E_SESS_INACTIVE,
	AV1E_SESS_CREATED,
	AV1E_SESS_STARTING,
	AV1E_SESS_STARTED,
	AV1E_SESS_ACTIVE,
	AV1E_SESS_DRAINING,
	AV1E_SESS_DRAINED,
	AV1E_SESS_STOPPING,
	AV1E_SESS_STOPPED,
	AV1E_SESS_ERROR,
};

/* Rate control modes, the subset reachable from V4L2 */
enum av1e_rc_mode {
	AV1E_RC_CBR,
	AV1E_RC_PEAK_CONSTRAINED_VBR,
	AV1E_RC_QUALITY,
};

/* Input buffer requirements, plane order is Y meta, Y, UV meta, UV */
struct av1e_res_reqs {
	u32 stride[4];
	u32 height[4];
	u32 size[4];
};

/* DMA buffer owned by the kernel */
struct av1e_dma_buf {
	void *kva;
	dma_addr_t daddr;
	size_t size;
	unsigned long attrs;
};

/* Sequence header request (HFI_CMD_SESSION_GET_SEQ_HEADER) */
struct av1e_seq_hdr {
	struct av1e_dma_buf buff;
	u32 buff_size;
	/* Unused, the FW replies over the MsgQ when 0 */
	u32 done_buff;
	u32 done_buff_size;
	/* Filled from HFI_CMD_SESSION_GET_SEQ_HEADER done */
	u32 len;
};

/* Frame encode request (HFI_CMD_SESSION_ENC_FRAME) */
struct av1e_enc_frame {
	u64 timestamp;
	u32 input[4];
	u32 input_offset[4];
	u32 output_len;
	u32 output;
	u32 output_offset;
	u32 tag;
	u32 eos;
	u32 qp_packed[4];
	u32 done_buff;
	u32 done_buff_size;
};

struct av1e_session_prop {
	u32 input_width;
	u32 input_height;
	u32 output_width;
	u32 output_height;
	u32 color_format;		/* HFI_COLOR_FMT_* */
	u32 profile;			/* HFI_AV1_PROFILE_* */
	u32 level;			/* HFI_AV1_LEVEL_* */
	u32 tier;			/* HFI_AV1_TIER_* */
	u32 frame_rate;			/* Q16 */
	u32 max_num_refs;
	u32 quality_vs_speed;
	bool low_power;
	u32 max_b_frames;
	u32 gop_size;
	bool secure;
	enum av1e_rc_mode rc_mode;
	u32 bitrate;
	u32 peak_bitrate;
	u32 initial_qp;
	u32 min_qp;
	u32 max_qp;
};

/* Per frame changes */
struct av1e_dyn_props {
	bool frame_rate_chng;
	u32 frame_rate;			/* Q16 */
	bool bitrate_chng;
	u32 bitrate;
	bool inject_key_frame;
};

/*
 * struct av1e_session_ops - MsgQ events forwarded to the V4L2 instance
 *
 * @frame_done: HFI_CMD_SESSION_ENC_FRAME done, @error set unless the FW
 *	reported success. Runs in the IRQ thread.
 * @drain_done: HFI_CMD_DRAIN done, all frames before it have been returned.
 *	Runs in the IRQ thread.
 * @error: session or core error. Runs in the IRQ thread with
 *	core->sess_lock held, must not sleep.
 */
struct av1e_session_ops {
	void (*frame_done)(struct av1e_session *sess,
			   const struct av1e_hfi_cmd_encode_frame_done *done, bool error);
	void (*drain_done)(struct av1e_session *sess);
	void (*error)(struct av1e_session *sess);
};

/*
 * struct av1e_session - one FW encode session
 *
 * @state is written by the submit path and by the MsgQ handler, both under
 * core->sess_lock.
 * @last_fence_id: fence of the last submission for this session, waited on
 *	before buffers the FW may still access are freed.
 * @mbps: macroblocks per second while started, 0
 *	otherwise. Written under core->lock.
 * @boot_id: core->boot_id the session was started on. After a reset the FW
 *	does not know the session, nor its fences.
 * @drain_work: fails the core when a drain does not complete, restarted by
 *	every frame the FW returns meanwhile.
 * @pm_ref: the session holds a runtime PM reference, from its start until
 *	it is stopped. Under core->sess_lock.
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
	u32 int_buff_size[2];
	u32 bits_buff_size;
	struct av1e_dma_buf int_buffer[2];
	struct av1e_seq_hdr seq_hdr;
	u32 last_fence_id;
	u32 mbps;
	u32 boot_id;
	struct delayed_work drain_work;
	bool pm_ref;
};

void av1e_session_init(struct av1e_core *core, struct av1e_session *sess,
		       const struct av1e_session_ops *ops, void *priv);
int av1e_calc_buffer_reqs(struct av1e_session_prop *p, struct av1e_res_reqs *r,
			  u32 int_size[2], u32 *bits_size);

int av1e_session_create(struct av1e_session *sess);
void av1e_session_destroy(struct av1e_session *sess);
int av1e_session_start(struct av1e_session *sess);
int av1e_session_stop(struct av1e_session *sess);
int av1e_session_process_frame(struct av1e_session *sess, const struct av1e_enc_frame *frame,
			       struct av1e_dyn_props *dyn);
int av1e_session_drain(struct av1e_session *sess);

void av1e_session_process_msg_pkt(struct av1e_core *core, struct av1e_hfi_pkt *pkt);
void av1e_session_process_fence(struct av1e_core *core);
void av1e_session_error_all(struct av1e_core *core);
void av1e_session_put_pm_refs(struct av1e_core *core);
void av1e_session_free_dead_bufs(struct av1e_core *core);

#endif
