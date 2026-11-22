// SPDX-License-Identifier: GPL-2.0+
/*
 * Frame Interval Monitor.
 *
 * Copyright (c) 2016 Mentor Graphics Inc.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fim.h>
#include <media/v4l2-subdev.h>

enum {
	FIM_CL_ENABLE = 0,
	FIM_CL_NUM,
	FIM_CL_TOLERANCE_MIN,
	FIM_CL_TOLERANCE_MAX,
	FIM_CL_NUM_SKIP,
};

#define FIM_CL_ENABLE_DEF          0 /* FIM disabled by default */
#define FIM_CL_NUM_DEF             8 /* average 8 frames */
#define FIM_CL_NUM_SKIP_DEF        2 /* skip 2 frames after restart */
#define FIM_CL_TOLERANCE_MIN_DEF  50 /* usec */
#define FIM_CL_TOLERANCE_MAX_DEF   0 /* no max tolerance (unbounded) */

struct v4l2_fim {
	struct v4l2_subdev *sd;
	struct v4l2_fim_config config;
	struct v4l2_ctrl *ctrl[V4L2_FIM_NUM_CONTROLS];

	spinlock_t lock; /* protect control values and monitoring state */

	bool enabled;
	int num_avg;
	int num_skip;
	unsigned long tolerance_min;
	unsigned long tolerance_max;
	bool external_timestamp;

	int counter;
	ktime_t last_ts;
	unsigned long sum;
	unsigned long nominal;
	bool stream_on;
};

static void update_fim_nominal(struct v4l2_fim *fim,
			       const struct v4l2_fract *fi)
{
	if (fi->denominator == 0) {
		dev_dbg(fim->sd->dev, "no frame interval, FIM disabled\n");
		fim->enabled = false;
		return;
	}

	fim->nominal = DIV_ROUND_CLOSEST_ULL(1000000ULL * (u64)fi->numerator,
					     fi->denominator);

	dev_dbg(fim->sd->dev, "FI=%lu usec\n", fim->nominal);
}

static void reset_fim(struct v4l2_fim *fim, bool curval, struct v4l2_ctrl *ctrl)
{
	struct v4l2_ctrl *en = fim->ctrl[FIM_CL_ENABLE];
	struct v4l2_ctrl *num = fim->ctrl[FIM_CL_NUM];
	struct v4l2_ctrl *skip = fim->ctrl[FIM_CL_NUM_SKIP];
	struct v4l2_ctrl *tol_min = fim->ctrl[FIM_CL_TOLERANCE_MIN];
	struct v4l2_ctrl *tol_max = fim->ctrl[FIM_CL_TOLERANCE_MAX];
	bool core_active = !curval && ctrl &&
			   ctrl->cluster == en->cluster;

	/*
	 * When curval is false, read ->val only for controls in the cluster
	 * currently being set; other clusters may hold uncommitted values.
	 */
	if (fim->config.external_timestamp)
		fim->external_timestamp =
			fim->config.external_timestamp(fim->config.priv,
						       !curval && !core_active);

	if (!curval && core_active) {
		fim->enabled = en->val;
		fim->num_avg = num->val;
		fim->num_skip = skip->val;
		fim->tolerance_min = tol_min->val;
		fim->tolerance_max = tol_max->val;
	} else {
		fim->enabled = en->cur.val;
		fim->num_avg = num->cur.val;
		fim->num_skip = skip->cur.val;
		fim->tolerance_min = tol_min->cur.val;
		fim->tolerance_max = tol_max->cur.val;
	}

	/* disable tolerance range if max <= min */
	if (fim->tolerance_max <= fim->tolerance_min)
		fim->tolerance_max = 0;

	/* num_skip must be >= 1 if input capture not used */
	if (!fim->external_timestamp)
		fim->num_skip = max_t(int, fim->num_skip, 1);

	fim->counter = -fim->num_skip;
	fim->sum = 0;
}

/**
 * v4l2_fim_reset - reset the monitor state from control values
 * @fim: FIM instance
 * @curval: read committed values instead of values being updated
 * @ctrl: control in the cluster being updated, or NULL for committed values
 *
 * When @curval is false, new values are read only from @ctrl's cluster;
 * committed values are read from other clusters. The caller must hold the
 * control-handler lock in that case.
 */
void v4l2_fim_reset(struct v4l2_fim *fim, bool curval, struct v4l2_ctrl *ctrl)
{
	unsigned long flags;

	spin_lock_irqsave(&fim->lock, flags);
	reset_fim(fim, curval, ctrl);
	spin_unlock_irqrestore(&fim->lock, flags);
}
EXPORT_SYMBOL_GPL(v4l2_fim_reset);

static void send_fim_event(struct v4l2_fim *fim)
{
	struct v4l2_event ev = {
		.type = fim->config.event_type,
	};

	v4l2_subdev_notify_event(fim->sd, &ev);
}

/*
 * Monitor an averaged frame interval. If the average deviates too much
 * from the nominal frame rate, send the frame interval error event. The
 * frame intervals are averaged in order to quiet noise from
 * (presumably random) interrupt latency.
 */
static void frame_interval_monitor(struct v4l2_fim *fim, ktime_t timestamp)
{
	long long interval, error;
	unsigned long error_avg;
	bool send_event = false;

	if (!fim->enabled || ++fim->counter <= 0)
		goto out_update_ts;

	/* max error is less than 100µs, so use 32-bit division or fail */
	interval = ktime_to_ns(ktime_sub(timestamp, fim->last_ts));
	error = abs(interval - NSEC_PER_USEC * (s64)fim->nominal);
	if (error > U32_MAX)
		error = U32_MAX;
	else
		error = abs((u32)error / NSEC_PER_USEC);

	if (fim->tolerance_max && error >= fim->tolerance_max) {
		dev_dbg(fim->sd->dev,
			"FIM: %llu ignored, out of tolerance bounds\n",
			error);
		fim->counter--;
		goto out_update_ts;
	}

	fim->sum += error;

	if (fim->counter == fim->num_avg) {
		error_avg = DIV_ROUND_CLOSEST(fim->sum, fim->num_avg);

		if (error_avg > fim->tolerance_min)
			send_event = true;

		dev_dbg(fim->sd->dev, "FIM: error: %lu usec%s\n",
			error_avg, send_event ? " (!!!)" : "");

		fim->counter = 0;
		fim->sum = 0;
	}

out_update_ts:
	fim->last_ts = timestamp;
	if (send_event)
		send_fim_event(fim);
}

/**
 * v4l2_fim_eof_monitor - monitor a frame interval from an EOF timestamp
 * @fim: FIM instance
 * @timestamp: end-of-frame timestamp
 *
 * Does nothing when external timestamps are selected. This function takes
 * the FIM spinlock and may be called in interrupt context.
 */
void v4l2_fim_eof_monitor(struct v4l2_fim *fim, ktime_t timestamp)
{
	unsigned long flags;

	spin_lock_irqsave(&fim->lock, flags);

	if (!fim->external_timestamp)
		frame_interval_monitor(fim, timestamp);

	spin_unlock_irqrestore(&fim->lock, flags);
}
EXPORT_SYMBOL_GPL(v4l2_fim_eof_monitor);

/**
 * v4l2_fim_monitor_timestamp - monitor a frame interval from a timestamp
 * @fim: FIM instance
 * @timestamp: externally supplied frame timestamp
 *
 * This function takes the FIM spinlock and may be called in interrupt
 * context.
 */
void v4l2_fim_monitor_timestamp(struct v4l2_fim *fim, ktime_t timestamp)
{
	unsigned long flags;

	spin_lock_irqsave(&fim->lock, flags);
	frame_interval_monitor(fim, timestamp);
	spin_unlock_irqrestore(&fim->lock, flags);
}
EXPORT_SYMBOL_GPL(v4l2_fim_monitor_timestamp);

/**
 * v4l2_fim_set_stream - start or stop frame interval monitoring
 * @fim: FIM instance
 * @fi: nominal frame interval, or NULL when stopping
 * @on: true to start monitoring, false to stop
 *
 * Starts by resetting the monitor from committed control values. This
 * function acquires the control-handler lock and must be called in process
 * context. The optional wait_first_timestamp callback may sleep.
 */
void v4l2_fim_set_stream(struct v4l2_fim *fim,
			 const struct v4l2_fract *fi, bool on)
{
	unsigned long flags;

	v4l2_ctrl_lock(fim->ctrl[FIM_CL_ENABLE]);

	if (fim->stream_on == on)
		goto out;

	if (on) {
		spin_lock_irqsave(&fim->lock, flags);
		reset_fim(fim, true, NULL);
		update_fim_nominal(fim, fi);
		spin_unlock_irqrestore(&fim->lock, flags);

		if (fim->external_timestamp && fim->enabled && !fim->num_skip &&
		    fim->config.wait_first_timestamp)
			fim->config.wait_first_timestamp(fim->config.priv);
	}

	fim->stream_on = on;
out:
	v4l2_ctrl_unlock(fim->ctrl[FIM_CL_ENABLE]);
}
EXPORT_SYMBOL_GPL(v4l2_fim_set_stream);

/**
 * v4l2_fim_is_streaming - return whether monitoring is active
 * @fim: FIM instance
 *
 * Returns the current stream state without taking locks. Callers that need
 * serialization with stream changes must provide their own locking.
 */
bool v4l2_fim_is_streaming(struct v4l2_fim *fim)
{
	return fim->stream_on;
}
EXPORT_SYMBOL_GPL(v4l2_fim_is_streaming);

static int fim_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct v4l2_fim *fim = ctrl->priv;
	unsigned long flags;

	spin_lock_irqsave(&fim->lock, flags);
	reset_fim(fim, false, ctrl);
	spin_unlock_irqrestore(&fim->lock, flags);

	return 0;
}

static const struct v4l2_ctrl_ops fim_ctrl_ops = {
	.s_ctrl = fim_s_ctrl,
};

static const struct v4l2_ctrl_config fim_ctrl[] = {
	[FIM_CL_ENABLE] = {
		.ops = &fim_ctrl_ops,
		.name = "FIM Enable",
		.type = V4L2_CTRL_TYPE_BOOLEAN,
		.def = FIM_CL_ENABLE_DEF,
		.min = 0,
		.max = 1,
		.step = 1,
	},
	[FIM_CL_NUM] = {
		.ops = &fim_ctrl_ops,
		.name = "FIM Num Average",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.def = FIM_CL_NUM_DEF,
		.min =  1,
		.max = 64,
		.step = 1,
	},
	[FIM_CL_TOLERANCE_MIN] = {
		.ops = &fim_ctrl_ops,
		.name = "FIM Tolerance Min",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.def = FIM_CL_TOLERANCE_MIN_DEF,
		.min =    2,
		.max =  200,
		.step =  1,
	},
	[FIM_CL_TOLERANCE_MAX] = {
		.ops = &fim_ctrl_ops,
		.name = "FIM Tolerance Max",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.def = FIM_CL_TOLERANCE_MAX_DEF,
		.min =    0,
		.max =  500,
		.step =   1,
	},
	[FIM_CL_NUM_SKIP] = {
		.ops = &fim_ctrl_ops,
		.name = "FIM Num Skip",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.def = FIM_CL_NUM_SKIP_DEF,
		.min =   0,
		.max = 256,
		.step = 1,
	},
};

/**
 * v4l2_fim_init - allocate and initialize a frame interval monitor
 * @sd: subdevice that owns the FIM instance and emits its events
 * @hdlr: control handler to which the five FIM controls are added
 * @config: driver-specific control IDs, event type, and callbacks
 *
 * The FIM instance is managed by @sd->dev. The caller retains ownership of
 * @hdlr and must free it with v4l2_ctrl_handler_free().
 *
 * Return: a FIM instance on success, or an ERR_PTR() on failure.
 */
struct v4l2_fim *v4l2_fim_init(struct v4l2_subdev *sd,
			       struct v4l2_ctrl_handler *hdlr,
			       const struct v4l2_fim_config *config)
{
	struct v4l2_fim *fim;
	int i;

	fim = devm_kzalloc(sd->dev, sizeof(*fim), GFP_KERNEL);
	if (!fim)
		return ERR_PTR(-ENOMEM);

	fim->sd = sd;
	fim->config = *config;
	spin_lock_init(&fim->lock);

	for (i = 0; i < V4L2_FIM_NUM_CONTROLS; i++) {
		struct v4l2_ctrl_config cfg = fim_ctrl[i];

		cfg.id = config->ctrl_base + i;
		fim->ctrl[i] = v4l2_ctrl_new_custom(hdlr, &cfg, fim);
	}
	if (hdlr->error)
		return ERR_PTR(hdlr->error);

	v4l2_ctrl_cluster(V4L2_FIM_NUM_CONTROLS, fim->ctrl);

	return fim;
}
EXPORT_SYMBOL_GPL(v4l2_fim_init);

MODULE_DESCRIPTION("V4L2 frame interval monitor helpers");
MODULE_LICENSE("GPL");
