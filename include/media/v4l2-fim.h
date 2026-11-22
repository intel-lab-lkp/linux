/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * V4L2 frame interval monitor helpers
 *
 * Copyright (c) 2016 Mentor Graphics Inc.
 */

#ifndef _V4L2_FIM_H
#define _V4L2_FIM_H

#include <linux/ktime.h>
#include <linux/types.h>

struct v4l2_ctrl;
struct v4l2_ctrl_handler;
struct v4l2_fract;
struct v4l2_subdev;

struct v4l2_fim;

#define V4L2_FIM_NUM_CONTROLS	5

/**
 * struct v4l2_fim_config - configuration for a frame interval monitor
 * @ctrl_base: first ID of the five FIM controls
 * @event_type: event emitted when the averaged interval error is too large
 * @priv: driver-private data passed to the callbacks
 * @external_timestamp: return whether external timestamps are used
 * @wait_first_timestamp: optionally wait for the first external timestamp
 *
 * @external_timestamp runs in atomic context with the FIM spinlock and
 * control-handler lock held. If the callback's use_val argument is true, it
 * reads pending control values; otherwise it reads committed values. It must
 * not sleep.
 *
 * @wait_first_timestamp runs in process context with the control-handler
 * lock held and may sleep.
 */
struct v4l2_fim_config {
	u32 ctrl_base;
	u32 event_type;
	void *priv;
	bool (*external_timestamp)(void *priv, bool use_val);
	void (*wait_first_timestamp)(void *priv);
};

struct v4l2_fim *v4l2_fim_init(struct v4l2_subdev *sd,
			       struct v4l2_ctrl_handler *hdlr,
			       const struct v4l2_fim_config *config);
void v4l2_fim_reset(struct v4l2_fim *fim, bool curval, struct v4l2_ctrl *ctrl);
void v4l2_fim_set_stream(struct v4l2_fim *fim,
			 const struct v4l2_fract *frame_interval, bool on);
void v4l2_fim_eof_monitor(struct v4l2_fim *fim, ktime_t timestamp);
void v4l2_fim_monitor_timestamp(struct v4l2_fim *fim, ktime_t timestamp);
bool v4l2_fim_is_streaming(struct v4l2_fim *fim);

#endif
