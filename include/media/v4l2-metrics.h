/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v4l2-metrics.h
 *
 * V4L2 metrics management.
 *
 * Maintain a per-file handle list of statistics about the hardware and handle
 * exposing it in the fdinfo.
 *
 * Copyright (C) 2026 Collabora.
 *
 * Contact: Detlev Casanova <detlev.casanova@collabora.com>
 */
#ifndef V4L2_METRICS_H
#define V4L2_METRICS_H

#include <linux/atomic.h>
#include <linux/types.h>

struct seq_file;

enum v4l2_driver_type {
	V4L2_DRIVER_TYPE_UNKNOWN = 0,
	V4L2_DRIVER_TYPE_STATELESS_ENCODER,
	V4L2_DRIVER_TYPE_STATELESS_DECODER,

	V4L2_DRIVER_TYPE_COUNT,
};

#define V4L2_METRICS_MAX_CORES	32

struct v4l2_metrics_core {
	atomic64_t hw_usage_time;
	atomic64_t hw_usage_cycles;
};

struct v4l2_metrics {
	enum v4l2_driver_type driver_type;
	struct v4l2_metrics_core cores[V4L2_METRICS_MAX_CORES];
	unsigned int num_cores;
};

void v4l2_metrics_init(struct v4l2_metrics *metrics);

/**
 * v4l2_metrics_set_core_count - Set the number of hardware cores
 *
 * @metrics: pointer to &struct v4l2_metrics
 * @num_cores: number of hardware cores to report metrics for
 *
 * Sets the number of cores for which per-core metrics are reported. The
 * default is a single core. When the number of cores changes, all per-core
 * counters are reset, so this should be called when opening the file handle,
 * before any usage is recorded.
 *
 * Return: 0 on success, or -EINVAL if @num_cores is greater than
 * %V4L2_METRICS_MAX_CORES.
 */
int v4l2_metrics_set_core_count(struct v4l2_metrics *metrics, unsigned int num_cores);

/**
 * v4l2_metrics_update_hw_time - Account hardware usage time to a core
 *
 * @metrics: pointer to &struct v4l2_metrics
 * @time_ns: time in nanoseconds the core spent processing work
 * @core_id: index of the core that processed the work
 *
 * Adds @time_ns to the usage time of core @core_id. The update is ignored if
 * @core_id is not lower than the number of cores. Safe to call from any
 * context, including interrupt context.
 */
void v4l2_metrics_update_hw_time(struct v4l2_metrics *metrics, u64 time_ns, unsigned int core_id);

/**
 * v4l2_metrics_update_hw_cycles - Account hardware clock cycles to a core
 *
 * @metrics: pointer to &struct v4l2_metrics
 * @cycles: number of clock cycles the core spent processing work
 * @core_id: index of the core that processed the work
 *
 * Adds @cycles to the usage cycles of core @core_id. The update is ignored if
 * @core_id is not lower than the number of cores. Safe to call from any
 * context, including interrupt context.
 *
 * The cycles key is only reported in fdinfo once the counter is non-zero.
 */
void v4l2_metrics_update_hw_cycles(struct v4l2_metrics *metrics, u64 cycles, unsigned int core_id);

/**
 * v4l2_metrics_set_driver_type - Set the type of the V4L2 device
 *
 * @metrics: pointer to &struct v4l2_metrics
 * @type: type of the device, as &enum v4l2_driver_type
 *
 * Sets the value reported by the v4l2-driver-type key. The default is
 * %V4L2_DRIVER_TYPE_UNKNOWN. Invalid values are ignored.
 */
void v4l2_metrics_set_driver_type(struct v4l2_metrics *metrics, enum v4l2_driver_type type);

/**
 * v4l2_metrics_show - Print the metrics in the fdinfo file
 *
 * @metrics: pointer to &struct v4l2_metrics
 * @m: pointer to the fdinfo &struct seq_file
 *
 * Prints the v4l2-driver-type key and the per-core usage keys. Meant to be
 * called from the &v4l2_file_operations.show_fdinfo callback of the driver.
 */
void v4l2_metrics_show(struct v4l2_metrics *metrics, struct seq_file *m);

/**
 * v4l2_metrics_show_cur_max_freq - Print the clock frequencies of a core
 *
 * @m: pointer to the fdinfo &struct seq_file
 * @cur_freq: current frequency of the core main clock, in Hz
 * @max_freq: maximum frequency of the core main clock, in Hz
 * @core_id: index of the core
 *
 * Prints the v4l2-maxfreq-<core_id> and v4l2-curfreq-<core_id> keys. Meant to
 * be called from the &v4l2_file_operations.show_fdinfo callback of the driver.
 */
void v4l2_metrics_show_cur_max_freq(struct seq_file *m, unsigned long cur_freq,
				    unsigned long max_freq, unsigned int core_id);

#endif /* V4L2_METRICS_H */
