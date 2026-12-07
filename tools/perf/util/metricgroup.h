// SPDX-License-Identifier: GPL-2.0-only
#ifndef METRICGROUP_H
#define METRICGROUP_H 1

#include <linux/list.h>
#include <linux/rbtree.h>
#include <stdbool.h>
#include "pmu-events/pmu-events.h"

struct evlist;
struct evsel;
struct option;
struct perf_pmus;
struct print_callbacks;
struct rblist;
struct cgroup;

/**
 * A node in a rblist keyed by the evsel. The global rblist of metric events
 * generally exists in evlist. The evsel is looked up in the rblist
 * yielding a list of metric_expr.
 */
struct metric_event {
	struct rb_node nd;
	struct evsel *evsel;
	bool is_default; /* the metric evsel from the Default metricgroup */
	struct list_head head; /* list of metric_expr */
};

/**
 * A metric referenced by a metric_expr. When parsing a metric expression IDs
 * will be looked up, matching either a value (from metric_events) or a
 * metric_ref. A metric_ref will then be parsed recursively. The metric_refs and
 * metric_events need to be known before parsing so that their values may be
 * placed in the parse context for lookup.
 */
struct metric_ref {
	const char *metric_name;
	const char *metric_expr;
};

/**
 * One in a list of metric_expr associated with an evsel. The data is used to
 * generate a metric value during stat output.
 */
struct metric_expr {
	struct list_head nd;
	/** The expression to parse, for example, "instructions/cycles". */
	const char *metric_expr;
	/** The name of the meric such as "IPC". */
	const char *metric_name;
	const char *metric_threshold;
	/**
	 * The "ScaleUnit" that scales and adds a unit to the metric during
	 * output. For example, "6.4e-05MiB" means to scale the resulting metric
	 * by 6.4e-05 (typically converting a unit like cache lines to something
	 * more human intelligible) and then add "MiB" afterward when displayed.
	 */
	const char *metric_unit;
	/** Displayed metricgroup name of the Default metricgroup */
	const char *default_metricgroup_name;
	/** Null terminated array of events used by the metric. */
	struct evsel **metric_events;
	/** Null terminated array of referenced metrics. */
	struct metric_ref *metric_refs;
	/** A value substituted for '?' during parsing. */
	int runtime;
};

struct metric_event *metricgroup__lookup(struct rblist *metric_events,
					 struct evsel *evsel,
					 bool create);
int metricgroup__parse_groups(struct evlist *perf_evlist,
			      const char *pmu,
			      bool cputype_filter,
			      const char *str,
			      bool metric_no_group,
			      bool metric_no_merge,
			      bool metric_no_threshold,
			      const char *user_requested_cpu_list,
			      bool system_wide,
			      bool hardware_aware_grouping);
int metricgroup__parse_groups_test(struct evlist *evlist,
				   const struct pmu_metrics_table *table,
				   const char *str,
				   bool cputype_filter);

/**
 * metricgroup__for_each_metric() - Iterate over metrics in @table and system
 *                                  metrics matching @pmus.
 * @pmus: The PMUs used to match system metric compat identifiers.
 * @table: Optional CPU metrics table to iterate over.
 * @fn: Callback invoked for each metric.
 * @data: User data passed to @fn.
 *
 * Return: 0 on success or the non-zero return value from @fn.
 */
int metricgroup__for_each_metric(struct perf_pmus *pmus, const struct pmu_metrics_table *table,
				 pmu_metric_iter_fn fn, void *data);
/**
 * metricgroup__add_matching_metrics() - Add metrics whose events are in @evlist.
 * @evlist: The evlist, typically read from a perf.data file, to add metrics to.
 * @system_wide: Are the events in @evlist system wide?
 *
 * For every metric whose events all have a corresponding evsel in @evlist,
 * add the metric to the metric events of @evlist so that it is computed and
 * displayed along with the counts of the evsels. Evsels correspond when they
 * program the same counter on a PMU of the same name, with legacy hardware
 * events matching the equivalent sysfs event of the PMU. A metric already added
 * for the same evsels isn't added again.
 *
 * Return: 0 on success or a negative error code.
 */
int metricgroup__add_matching_metrics(struct evlist *evlist, bool system_wide);
/**
 * metricgroup__add_matching_metric_groups() - Parse @str and attach metrics
 *                                             whose events match @evlist.
 * @evlist: The recorded evlist to attach matching metric expressions to.
 * @pmu: PMU filter name or "all".
 * @cputype_filter: Was @pmu specified via --cputype?
 * @str: Metric or metricgroup names to parse.
 * @metric_no_group: Do not group metric events.
 * @metric_no_merge: Do not merge shared metric events.
 * @metric_no_threshold: Ignore metric threshold expressions.
 * @system_wide: Were the events recorded system-wide?
 * @default_metricgroup: Mark matched events with Default metricgroup display flags.
 *
 * Return: 0 on success or a negative error code.
 */
int metricgroup__add_matching_metric_groups(struct evlist *evlist,
					    const char *pmu,
					    bool cputype_filter,
					    const char *str,
					    bool metric_no_group,
					    bool metric_no_merge,
					    bool metric_no_threshold,
					    bool system_wide,
					    bool default_metricgroup);
/**
 * metricgroup__add_recorded_metrics() - Add metrics for a recorded perf.data
 *                                       evlist.
 * @evlist: The recorded evlist to attach metrics to.
 * @metrics: Explicit metric names requested by the reporting command, or NULL
 *           to inspect the recorded perf stat command line in perf_env.
 * @pmu_filter: Optional PMU filter string.
 * @cputype_filter: Was @pmu_filter specified via --cputype?
 * @metric_no_group: Default metric_no_group setting.
 * @metric_no_merge: Default metric_no_merge setting.
 * @metric_no_threshold: Default metric_no_threshold setting.
 * @all_metrics: Also add all JSON metrics whose events match @evlist.
 * @system_wide: Were the events recorded system-wide?
 * @default_metricgroup: Enable Default metricgroup header/skip display flags.
 * @metric_only: Optional pointer updated if the recorded command line forced
 *               --metric-only or --no-metric-only.
 */
void metricgroup__add_recorded_metrics(struct evlist *evlist,
				       const char *metrics,
				       const char *pmu_filter,
				       bool cputype_filter,
				       bool metric_no_group,
				       bool metric_no_merge,
				       bool metric_no_threshold,
				       bool all_metrics,
				       bool system_wide,
				       bool default_metricgroup,
				       bool *metric_only);
/**
 * metricgroup__has_metric_or_groups() - Check if a metric or metricgroup
 *                                       named @metric_or_groups exists.
 * @pmus: The PMUs to search.
 * @pmu: PMU filter name or "all".
 * @metric_or_groups: A metric or metricgroup name.
 *
 * Return: true if a metric on @pmu is named @metric_or_groups or is in the
 * metricgroup @metric_or_groups.
 */
bool metricgroup__has_metric_or_groups(struct perf_pmus *pmus, const char *pmu,
				       const char *metric_or_groups);
unsigned int metricgroups__topdown_max_level(void);
int arch_get_runtimeparam(const struct pmu_metric *pm);
void metricgroup__rblist_init(struct rblist *metric_events);
void metricgroup__rblist_exit(struct rblist *metric_events);

int metricgroup__copy_metric_events(struct evlist *evlist, struct cgroup *cgrp,
				    struct rblist *new_metric_events,
				    struct rblist *old_metric_events);
#endif
