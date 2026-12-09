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
struct v4l2_fh;

enum v4l2_driver_type {
	V4L2_DRIVER_TYPE_UNKNOWN = 0,
	V4L2_DRIVER_TYPE_STATELESS_ENCODER,
	V4L2_DRIVER_TYPE_STATELESS_DECODER,

	V4L2_DRIVER_TYPE_COUNT,
};

struct v4l2_metrics_core {
	atomic64_t hw_usage_time;
	atomic64_t hw_usage_cycles;
};

/**
 * struct v4l2_metrics - Per file handle usage metrics
 *
 * @driver_type: type of the device, as &enum v4l2_driver_type
 * @num_cores: number of entries in @cores
 * @cores: per-core counters, or NULL if no per-core metrics are reported
 */
struct v4l2_metrics {
	enum v4l2_driver_type driver_type;
	unsigned int num_cores;
	struct v4l2_metrics_core *cores;
};

/* Used internally by the V4L2 core. */
void v4l2_metrics_init(struct v4l2_metrics *metrics);
void v4l2_metrics_exit(struct v4l2_metrics *metrics);

/**
 * v4l2_fh_metrics_init - Enable driver provided metrics for a file handle
 *
 * @fh: pointer to &struct v4l2_fh
 * @type: type of the device, as &enum v4l2_driver_type
 * @num_cores: number of hardware cores to report per-core metrics for
 *
 * Sets the value reported by the v4l2-driver-type key and allocates the
 * per-core counters. Without this call, the file handle reports
 * %V4L2_DRIVER_TYPE_UNKNOWN and no per-core metrics.
 *
 * Must be called at most once, after v4l2_fh_init() and before any usage is
 * recorded, typically from the open handler of the driver. The per-core
 * counters are released by v4l2_fh_exit().
 *
 * Return: 0 on success, -EINVAL if @type is invalid, or -ENOMEM if the
 * per-core counters cannot be allocated.
 */
int v4l2_fh_metrics_init(struct v4l2_fh *fh, enum v4l2_driver_type type,
			 unsigned int num_cores);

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
 * v4l2_metrics_show - Print the metrics in the fdinfo file
 *
 * @metrics: pointer to &struct v4l2_metrics
 * @m: pointer to the fdinfo &struct seq_file
 *
 * Prints the v4l2-driver-type key and the per-core usage keys. Called by the
 * V4L2 core for every file handle, before the
 * &v4l2_file_operations.show_fdinfo callback of the driver.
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
