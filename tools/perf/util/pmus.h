/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PMUS_H
#define __PMUS_H

#include <stdbool.h>
#include <stddef.h>
#include "pmu-events/pmu-events.h"

struct perf_event_attr;
struct perf_pmu;
struct print_callbacks;

size_t pmu_name_len_no_suffix(const char *str);
/* Exposed for testing only. */
int pmu_name_cmp(const char *lhs_pmu_name, const char *rhs_pmu_name);

void perf_pmus__destroy(void);

struct perf_pmu *perf_pmus__find(const char *name);
struct perf_pmu *perf_pmus__find_by_type(unsigned int type);
struct perf_pmu *perf_pmus__find_by_attr(const struct perf_event_attr *attr);

struct perf_pmu *perf_pmus__scan(struct perf_pmu *pmu);
struct perf_pmu *perf_pmus__scan_core(struct perf_pmu *pmu);
struct perf_pmu *perf_pmus__scan_for_event(struct perf_pmu *pmu, const char *event);
struct perf_pmu *perf_pmus__scan_matching_wildcard(struct perf_pmu *pmu, const char *wildcard);
/**
 * perf_pmus__scan_for_metrics - Scan PMUs that may provide metrics.
 * @pmu: Previous PMU returned by this iterator, or NULL to start from the first.
 *
 * Ensures core, other sysfs/uncore, and tool PMUs are discovered (avoiding
 * unnecessary hwmon/drm/tracepoint PMU discovery) and iterates all discovered
 * core and other PMUs without suffix collapsing.
 *
 * Return: Next &struct perf_pmu to inspect, or NULL when finished.
 */
struct perf_pmu *perf_pmus__scan_for_metrics(struct perf_pmu *pmu);
struct perf_pmu *perf_pmus__scan_for_uncore_id(struct perf_pmu *pmu, const char *compat);

const struct perf_pmu *perf_pmus__pmu_for_pmu_filter(const char *str);

void perf_pmus__print_pmu_events(const struct print_callbacks *print_cb, void *print_state);
void perf_pmus__print_raw_pmu_events(const struct print_callbacks *print_cb, void *print_state);
bool perf_pmus__have_event(const char *pname, const char *name);
/**
 * typedef pmus_metric_iter_fn - Callback invoked for each PMU-owned metric.
 * @pmu: Originating PMU that owns @pm.
 * @pm: Public view of the resolved metric.
 * @table: Backing compiled-in &struct pmu_metrics_table for @pmu (may be NULL).
 * @data: Opaque caller context pointer.
 *
 * Return: 0 to continue iteration, or non-zero to stop early and propagate.
 */
typedef int (*pmus_metric_iter_fn)(struct perf_pmu *pmu,
				   const struct pmu_metric *pm,
				   const struct pmu_metrics_table *table,
				   void *data);

/**
 * perf_pmus__find_metric_pmu - Find a metric on a specific PMU or across all PMUs.
 * @pmu_name: Optional PMU name filter (NULL searches all metric-capable PMUs).
 * @name: Metric name to look up.
 * @out: Optional output populated with the resolved &struct pmu_metric view.
 *
 * Return: true if the metric was found, false otherwise.
 */
bool perf_pmus__find_metric_pmu(const char *pmu_name, const char *name,
				struct pmu_metric *out);

/**
 * perf_pmus__find_metric - Find a metric across all metric-capable PMUs.
 * @name: Metric name to look up.
 * @out: Optional output populated with the resolved &struct pmu_metric view.
 *
 * Return: true if the metric was found, false otherwise.
 */
bool perf_pmus__find_metric(const char *name, struct pmu_metric *out);

/**
 * perf_pmus__for_each_pmu_metric - Iterate all metrics across all PMUs with PMU context.
 * @fn: Callback invoked with the owning &struct perf_pmu and &struct pmu_metric.
 * @data: Opaque caller context passed to @fn.
 *
 * Return: 0 on completion, or the first non-zero return value from @fn or loading.
 */
int perf_pmus__for_each_pmu_metric(pmus_metric_iter_fn fn, void *data);

/**
 * perf_pmus__for_each_metric - Iterate deduplicated metrics across all PMUs.
 * @fn: Callback invoked once per unique (pmu, name, expr, threshold) metric.
 * @data: Opaque caller context passed to @fn.
 *
 * Return: 0 on completion, or the first non-zero return value from @fn or error.
 */
int perf_pmus__for_each_metric(pmu_metric_iter_fn fn, void *data);

/**
 * perf_pmus__describe_metricgroup - Resolve a metricgroup description across PMUs.
 * @group: Metricgroup name to describe.
 *
 * Prefers user overlay descriptions on any PMU over compiled-in descriptions.
 *
 * Return: Description string owned by a cached PMU entry or compiled-in table,
 * or NULL if no description exists.
 */
const char *perf_pmus__describe_metricgroup(const char *group);
int perf_pmus__num_core_pmus(void);
bool perf_pmus__supports_extended_type(void);

struct perf_pmu *perf_pmus__add_test_pmu(int test_sysfs_dirfd, const char *name);
struct perf_pmu *perf_pmus__add_test_hwmon_pmu(const char *hwmon_dir,
					       const char *sysfs_name,
					       const char *name);
struct perf_pmu *perf_pmus__fake_pmu(void);
struct perf_pmu *perf_pmus__find_core_pmu(void);

#endif /* __PMUS_H */
