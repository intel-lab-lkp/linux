// SPDX-License-Identifier: GPL-2.0+
/*
 * Frame Interval Monitor.
 *
 * Copyright (c) 2016 Mentor Graphics Inc.
 */
#include <linux/completion.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fim.h>
#include <media/v4l2-subdev.h>
#include <media/imx.h>
#include "imx-media.h"

enum {
	FIM_CL_ICAP_EDGE = 0,
	FIM_CL_ICAP_CHANNEL,
	FIM_NUM_ICAP_CONTROLS,
};

struct imx_media_fim {
	struct v4l2_subdev *sd;
	struct v4l2_fim *core;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *icap_ctrl[FIM_NUM_ICAP_CONTROLS];

	int icap_channel;
	int icap_flags;
	struct completion icap_first_event;
};

static bool icap_enabled(struct imx_media_fim *fim)
{
	return fim->icap_flags != IRQ_TYPE_NONE;
}

static bool imx_fim_external_timestamp(void *priv, bool curval)
{
	struct imx_media_fim *fim = priv;
	struct v4l2_ctrl *icap_chan = fim->icap_ctrl[FIM_CL_ICAP_CHANNEL];
	struct v4l2_ctrl *icap_edge = fim->icap_ctrl[FIM_CL_ICAP_EDGE];

	if (curval) {
		fim->icap_flags = icap_edge->cur.val;
		fim->icap_channel = icap_chan->cur.val;
	} else {
		fim->icap_flags = icap_edge->val;
		fim->icap_channel = icap_chan->val;
	}

	return icap_enabled(fim);
}

static void imx_fim_wait_first_timestamp(void *priv)
{
	struct imx_media_fim *fim = priv;
	unsigned long ret;

	ret = wait_for_completion_timeout(&fim->icap_first_event,
					  msecs_to_jiffies(IMX_MEDIA_EOF_TIMEOUT));
	if (ret == 0)
		v4l2_warn(fim->sd, "wait first icap event timeout\n");
}

static int fim_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx_media_fim *fim = ctrl->priv;
	int ret = 0;

	switch (ctrl->id) {
	case V4L2_CID_IMX_FIM_ICAP_EDGE:
		if (v4l2_fim_is_streaming(fim->core))
			ret = -EBUSY;
		break;
	case V4L2_CID_IMX_FIM_ICAP_CHANNEL:
		break;
	default:
		ret = -EINVAL;
		break;
	}

	if (!ret)
		v4l2_fim_reset(fim->core, false);

	return ret;
}

static const struct v4l2_ctrl_ops fim_ctrl_ops = {
	.s_ctrl = fim_s_ctrl,
};

static const struct v4l2_ctrl_config fim_icap_ctrl[] = {
	[FIM_CL_ICAP_EDGE] = {
		.ops = &fim_ctrl_ops,
		.id = V4L2_CID_IMX_FIM_ICAP_EDGE,
		.name = "FIM Input Capture Edge",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.def =  IRQ_TYPE_NONE,
		.min =  IRQ_TYPE_NONE,
		.max =  IRQ_TYPE_EDGE_BOTH,
		.step = 1,
	},
	[FIM_CL_ICAP_CHANNEL] = {
		.ops = &fim_ctrl_ops,
		.id = V4L2_CID_IMX_FIM_ICAP_CHANNEL,
		.name = "FIM Input Capture Channel",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.def =  0,
		.min =  0,
		.max =  1,
		.step = 1,
	},
};

void imx_media_fim_eof_monitor(struct imx_media_fim *fim, ktime_t timestamp)
{
	v4l2_fim_eof_monitor(fim->core, timestamp);
}

void imx_media_fim_set_stream(struct imx_media_fim *fim,
			      const struct v4l2_fract *frame_interval,
			      bool on)
{
	v4l2_fim_set_stream(fim->core, frame_interval, on);
}

int imx_media_fim_add_controls(struct imx_media_fim *fim)
{
	return v4l2_ctrl_add_handler(fim->sd->ctrl_handler,
				     &fim->ctrl_handler, NULL, true);
}

struct imx_media_fim *imx_media_fim_init(struct v4l2_subdev *sd)
{
	struct v4l2_fim_config config = {
		.ctrl_base = V4L2_CID_IMX_FIM_ENABLE,
		.event_type = V4L2_EVENT_IMX_FRAME_INTERVAL_ERROR,
		.external_timestamp = imx_fim_external_timestamp,
		.wait_first_timestamp = imx_fim_wait_first_timestamp,
	};
	struct imx_media_fim *fim;
	int i, ret;

	fim = devm_kzalloc(sd->dev, sizeof(*fim), GFP_KERNEL);
	if (!fim)
		return ERR_PTR(-ENOMEM);

	fim->sd = sd;
	config.priv = fim;

	v4l2_ctrl_handler_init(&fim->ctrl_handler,
			       V4L2_FIM_NUM_CONTROLS + FIM_NUM_ICAP_CONTROLS);

	fim->core = v4l2_fim_init(sd, &fim->ctrl_handler, &config);
	if (IS_ERR(fim->core)) {
		ret = PTR_ERR(fim->core);
		goto err_free;
	}

	for (i = 0; i < FIM_NUM_ICAP_CONTROLS; i++)
		fim->icap_ctrl[i] = v4l2_ctrl_new_custom(&fim->ctrl_handler,
							 &fim_icap_ctrl[i], fim);
	if (fim->ctrl_handler.error) {
		ret = fim->ctrl_handler.error;
		goto err_free;
	}

	v4l2_ctrl_cluster(FIM_NUM_ICAP_CONTROLS, fim->icap_ctrl);

	return fim;

err_free:
	v4l2_ctrl_handler_free(&fim->ctrl_handler);
	return ERR_PTR(ret);
}

void imx_media_fim_free(struct imx_media_fim *fim)
{
	v4l2_ctrl_handler_free(&fim->ctrl_handler);
}
