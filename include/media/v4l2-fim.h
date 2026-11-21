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
	u32 ctrl_base;
	u32 event_type;
	void *priv;
	bool (*external_timestamp)(void *priv, bool curval, bool use_val);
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
