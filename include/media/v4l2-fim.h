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

struct v4l2_fim_config {
	u32 ctrl_base; /* First ID of the five FIM controls. */
	u32 event_type; /* Event emitted on excessive interval error. */
	void *priv;
	/* Atomic context; use_val selects pending over committed values. */
	bool (*external_timestamp)(void *priv, bool use_val);
	/* Process context with the control-handler lock held; may sleep. */
	void (*wait_first_timestamp)(void *priv);
};

/* Device-managed FIM instance; the caller owns and frees hdlr. */
struct v4l2_fim *v4l2_fim_init(struct v4l2_subdev *sd,
			       struct v4l2_ctrl_handler *hdlr,
			       const struct v4l2_fim_config *config);
/* For curval=false, hold the handler lock and pass the active control. */
void v4l2_fim_reset(struct v4l2_fim *fim, bool curval, struct v4l2_ctrl *ctrl);
/* Process context; acquires the control-handler lock. */
void v4l2_fim_set_stream(struct v4l2_fim *fim,
			 const struct v4l2_fract *frame_interval, bool on);
/* Interrupt-context safe; acquires the internal FIM spinlock. */
void v4l2_fim_eof_monitor(struct v4l2_fim *fim, ktime_t timestamp);
/* Interrupt-context safe; acquires the internal FIM spinlock. */
void v4l2_fim_monitor_timestamp(struct v4l2_fim *fim, ktime_t timestamp);
/* Returns the current stream state without taking locks. */
bool v4l2_fim_is_streaming(struct v4l2_fim *fim);

#endif
