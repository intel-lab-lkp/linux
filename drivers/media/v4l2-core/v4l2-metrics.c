// SPDX-License-Identifier: GPL-2.0-only
/*
 * v4l2-metrics.c
 *
 * V4L2 metrics management.
 *
 * Maintain a per-file handle list of metrics about the hardware and handle
 * exposing it in the fdinfo.
 *
 * Copyright (C) 2026 Collabora.
 *
 * Contact: Detlev Casanova <detlev.casanova@collabora.com>
 */

#include <linux/types.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <media/v4l2-metrics.h>

static const char * const driver_type_name[] = {
	[V4L2_DRIVER_TYPE_UNKNOWN] = "unknown",
	[V4L2_DRIVER_TYPE_STATELESS_ENCODER] = "stateless-encoder",
	[V4L2_DRIVER_TYPE_STATELESS_DECODER] = "stateless-decoder",
};

void v4l2_metrics_init(struct v4l2_metrics *metrics)
{
	metrics->driver_type = V4L2_DRIVER_TYPE_UNKNOWN;
	metrics->cores = NULL;
	metrics->num_cores = 0;
	v4l2_metrics_set_core_count(metrics, 1);
}

void v4l2_metrics_exit(struct v4l2_metrics *metrics)
{
	kfree(metrics->cores);
	metrics->cores = NULL;
}

void v4l2_metrics_set_core_count(struct v4l2_metrics *metrics, unsigned int num_cores)
{
	if (num_cores == metrics->num_cores)
		return;

	kfree(metrics->cores);

	metrics->cores = kzalloc_objs(*metrics->cores, num_cores);
	if (!metrics->cores) {
		metrics->num_cores = 0;
		return;
	}

	metrics->num_cores = num_cores;
}
EXPORT_SYMBOL_GPL(v4l2_metrics_set_core_count);

void v4l2_metrics_update_hw_time(struct v4l2_metrics *metrics, u64 time_ns, unsigned int core_id)
{
	struct v4l2_metrics_core *core;

	if (core_id >= metrics->num_cores)
		return;

	core = &metrics->cores[core_id];

	atomic64_add(time_ns, &core->hw_usage_time);
}
EXPORT_SYMBOL_GPL(v4l2_metrics_update_hw_time);

void v4l2_metrics_update_hw_cycles(struct v4l2_metrics *metrics, u64 cycles, unsigned int core_id)
{
	struct v4l2_metrics_core *core;

	if (core_id >= metrics->num_cores)
		return;

	core = &metrics->cores[core_id];

	atomic64_add(cycles, &core->hw_usage_cycles);
	core->has_hw_usage_cycles = true;
}
EXPORT_SYMBOL_GPL(v4l2_metrics_update_hw_cycles);

void v4l2_metrics_set_driver_type(struct v4l2_metrics *metrics, enum v4l2_driver_type type)
{
	if (type >= V4L2_DRIVER_TYPE_COUNT)
		return;

	metrics->driver_type = type;
}
EXPORT_SYMBOL_GPL(v4l2_metrics_set_driver_type);

void v4l2_metrics_show(struct v4l2_metrics *metrics, struct seq_file *m)
{
	unsigned int core_id;

	seq_printf(m, "v4l2-driver-type:\t%s\n", driver_type_name[metrics->driver_type]);

	for (core_id = 0; core_id < metrics->num_cores; core_id++) {
		struct v4l2_metrics_core *core = &metrics->cores[core_id];

		seq_printf(m, "v4l2-core-usage-time-%u:\t%llu ns\n", core_id,
			   (u64)atomic64_read(&core->hw_usage_time));

		if (core->has_hw_usage_cycles)
			seq_printf(m, "v4l2-core-usage-cycles-%u:\t%llu\n",
				   core_id, (u64)atomic64_read(&core->hw_usage_cycles));
	}
}
EXPORT_SYMBOL_GPL(v4l2_metrics_show);

void v4l2_metrics_show_max_cur_freq(struct seq_file *m, unsigned long cur_freq,
				    unsigned long max_freq, unsigned int core_id)
{
	seq_printf(m, "v4l2-maxfreq-%u:\t%lu Hz\n", core_id, max_freq);
	seq_printf(m, "v4l2-curfreq-%u:\t%lu Hz\n", core_id, cur_freq);
}
EXPORT_SYMBOL_GPL(v4l2_metrics_show_max_cur_freq);
