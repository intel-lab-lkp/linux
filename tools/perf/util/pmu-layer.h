/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PMU_LAYER_H
#define __PMU_LAYER_H

#include <stdbool.h>
#include <stddef.h>
#include "pmu-events/pmu-events.h"

#define UNIT_MAX_LEN 31 /* max length for event unit name */

struct perf_pmu;
struct pmu_layer;

/**
 * enum pmu_event_file_kind - Kind of file found in a PMU events/ directory.
 * @PMU_EVENT_FILE_BASE: Base event file containing event config terms.
 * @PMU_EVENT_FILE_UNIT: Kernel sysfs ".unit" sidecar with unit string.
 * @PMU_EVENT_FILE_SCALE: Kernel sysfs ".scale" sidecar with scale factor.
 * @PMU_EVENT_FILE_PER_PKG: Boolean ".per-pkg" sidecar (0/1).
 * @PMU_EVENT_FILE_SNAPSHOT: Boolean ".snapshot" sidecar (0/1).
 * @PMU_EVENT_FILE_SCALE_UNIT: Combined ".scale-unit" sidecar (e.g. "1e-6Joules").
 * @PMU_EVENT_FILE_DESC: Brief event description (".desc").
 * @PMU_EVENT_FILE_LONG_DESC: Extended event description (".long-desc").
 * @PMU_EVENT_FILE_TOPIC: Event topic grouping (".topic").
 * @PMU_EVENT_FILE_COMPAT: Uncore/system PMU identifier match pattern (".compat").
 * @PMU_EVENT_FILE_DEPRECATED: Boolean deprecation flag (".deprecated").
 * @PMU_EVENT_FILE_LEGACY_TERMS: Fallback legacy encoding terms (".legacy-terms").
 * @PMU_EVENT_FILE_RETIRE_LAT_MEAN: Mean retirement latency sidecar (".retire-lat-mean").
 * @PMU_EVENT_FILE_RETIRE_LAT_MIN: Minimum retirement latency sidecar (".retire-lat-min").
 * @PMU_EVENT_FILE_RETIRE_LAT_MAX: Maximum retirement latency sidecar (".retire-lat-max").
 */
enum pmu_event_file_kind {
	PMU_EVENT_FILE_BASE,
	PMU_EVENT_FILE_UNIT,
	PMU_EVENT_FILE_SCALE,
	PMU_EVENT_FILE_PER_PKG,
	PMU_EVENT_FILE_SNAPSHOT,
	PMU_EVENT_FILE_SCALE_UNIT,
	PMU_EVENT_FILE_DESC,
	PMU_EVENT_FILE_LONG_DESC,
	PMU_EVENT_FILE_TOPIC,
	PMU_EVENT_FILE_COMPAT,
	PMU_EVENT_FILE_DEPRECATED,
	PMU_EVENT_FILE_LEGACY_TERMS,
	PMU_EVENT_FILE_RETIRE_LAT_MEAN,
	PMU_EVENT_FILE_RETIRE_LAT_MIN,
	PMU_EVENT_FILE_RETIRE_LAT_MAX,
};

/**
 * struct perf_pmu_alias - Internal resolved PMU event alias entry.
 *
 * Cached on &struct perf_pmu->aliases and populated top-down across the
 * layered PMU stack with "first non-empty attribute wins" merge semantics.
 * Shared privately between util/pmu.c and util/pmu-layer.c.
 */
struct perf_pmu_alias {
	/** @name: Canonical name of the event (e.g. "mem-loads"). */
	char *name;
	/** @desc: Optional short description of the event. */
	char *desc;
	/** @long_desc: Optional longer description of the event. */
	char *long_desc;
	/** @topic: Optional topic category used by 'perf list'. */
	char *topic;
	/** @terms: Event encoding terms parsed by parse-events (e.g. "event=0x3c"). */
	char *terms;
	/**
	 * @legacy_terms: Optional fallback legacy encoding terms from common
	 * JSON or a ".legacy-terms" sidecar.
	 */
	char *legacy_terms;
	/**
	 * @pmu_name: Source PMU name recorded with the event, which may omit
	 * numeric instance suffixes (e.g. "uncore_imc" for "uncore_imc_0").
	 */
	char *pmu_name;
	/** @compat: Optional uncore/system PMU identifier match pattern. */
	char *compat;
	/** @unit: Units string for scaling counter values (e.g. "Joules"). */
	char unit[UNIT_MAX_LEN + 1];
	/** @scale: Multiplicative scale factor applied to raw counter values. */
	double scale;
	/** @retirement_latency_mean: Unsampled mean retirement latency, if set. */
	double retirement_latency_mean;
	/** @retirement_latency_min: Unsampled minimum retirement latency, if set. */
	double retirement_latency_min;
	/** @retirement_latency_max: Unsampled maximum retirement latency, if set. */
	double retirement_latency_max;
	/** @per_pkg: True if the event counts per-package rather than per-CPU. */
	bool per_pkg;
	/** @snapshot: True if the event is a point-in-time snapshot counter. */
	bool snapshot;
	/** @deprecated: True if the event is marked deprecated. */
	bool deprecated;
	/**
	 * @legacy_deprecated_checked: True once legacy event availability has
	 * been probed against the kernel PMU.
	 */
	bool legacy_deprecated_checked;
	/** @from_sysfs: True if a kernel sysfs event file contributed to this alias. */
	bool from_sysfs;
	/** @info_loaded: True once sysfs sidecars (unit/scale/per-pkg/snapshot) were read. */
	bool info_loaded;
	/** @resolved: True once all PMU layers have been merged into this alias. */
	bool resolved;
	/** @terms_from_legacy: True if @terms was promoted from @legacy_terms. */
	bool terms_from_legacy;
	/** @has_scale: True if @scale was explicitly populated by a layer. */
	bool has_scale;
	/** @has_unit: True if @unit was explicitly populated by a layer. */
	bool has_unit;
	/** @has_per_pkg: True if @per_pkg was explicitly populated by a layer. */
	bool has_per_pkg;
	/** @has_snapshot: True if @snapshot was explicitly populated by a layer. */
	bool has_snapshot;
	/** @has_deprecated: True if @deprecated was explicitly populated by a layer. */
	bool has_deprecated;
	/** @has_retire_lat_mean: True if @retirement_latency_mean was set by a layer. */
	bool has_retire_lat_mean;
	/** @has_retire_lat_min: True if @retirement_latency_min was set by a layer. */
	bool has_retire_lat_min;
	/** @has_retire_lat_max: True if @retirement_latency_max was set by a layer. */
	bool has_retire_lat_max;
};

/**
 * enum pmu_metric_file_kind - Kind of file found in a PMU metrics/ directory.
 * @PMU_METRIC_FILE_BASE: Base metric file containing the metric expression.
 * @PMU_METRIC_FILE_SCALE_UNIT: Scale and unit string (".scale-unit").
 * @PMU_METRIC_FILE_DESC: Brief metric description (".desc").
 * @PMU_METRIC_FILE_LONG_DESC: Extended metric description (".long-desc").
 * @PMU_METRIC_FILE_GROUP: Semicolon-separated metricgroup names (".group").
 * @PMU_METRIC_FILE_NO_GROUP: Metricgroups that disable event grouping (".no-group").
 * @PMU_METRIC_FILE_DEFAULT_GROUP: Default metricgroup display name (".default-group").
 * @PMU_METRIC_FILE_THRESHOLD: Threshold expression (".threshold").
 * @PMU_METRIC_FILE_COMPAT: Uncore/system PMU identifier match pattern (".compat").
 * @PMU_METRIC_FILE_AGGR_MODE: Aggregation mode class (".aggr-mode").
 * @PMU_METRIC_FILE_CONSTRAINT: Event grouping constraint (".constraint").
 * @PMU_METRIC_FILE_SHOW_EVENTS: Boolean default-show-events flag (".show-events").
 */
enum pmu_metric_file_kind {
	PMU_METRIC_FILE_BASE,
	PMU_METRIC_FILE_SCALE_UNIT,
	PMU_METRIC_FILE_DESC,
	PMU_METRIC_FILE_LONG_DESC,
	PMU_METRIC_FILE_GROUP,
	PMU_METRIC_FILE_NO_GROUP,
	PMU_METRIC_FILE_DEFAULT_GROUP,
	PMU_METRIC_FILE_THRESHOLD,
	PMU_METRIC_FILE_COMPAT,
	PMU_METRIC_FILE_AGGR_MODE,
	PMU_METRIC_FILE_CONSTRAINT,
	PMU_METRIC_FILE_SHOW_EVENTS,
};

/**
 * struct perf_pmu_metric - Internal resolved PMU metric entry.
 *
 * Cached on &struct perf_pmu->metrics and populated top-down across the
 * layered PMU stack. Exported to callers outside pmu.c/pmu-layer.c via
 * perf_pmu_metric__to_pmu_metric() into &struct pmu_metric.
 */
struct perf_pmu_metric {
	/** @pmu: Target PMU name for the metric (or NULL / "default_core"). */
	char *pmu;
	/** @metric_name: Canonical metric name. */
	char *metric_name;
	/** @metric_group: Optional semicolon-separated metricgroup list. */
	char *metric_group;
	/** @metric_expr: Metric formula expression string. */
	char *metric_expr;
	/** @metric_threshold: Optional threshold formula expression string. */
	char *metric_threshold;
	/** @unit: Optional scale and unit string (e.g. "100%"). */
	char *unit;
	/** @compat: Optional uncore/system PMU identifier match pattern. */
	char *compat;
	/** @desc: Optional brief description of the metric. */
	char *desc;
	/** @long_desc: Optional longer description of the metric. */
	char *long_desc;
	/** @metricgroup_no_group: Metricgroups where events should not be grouped. */
	char *metricgroup_no_group;
	/** @default_metricgroup_name: Display name when printed as a default group. */
	char *default_metricgroup_name;
	/** @aggr_mode: Aggregation mode class (PerChip / PerCore). */
	enum aggr_mode_class aggr_mode;
	/** @event_grouping: Event grouping constraint for this metric. */
	enum metric_event_groups event_grouping;
	/** @default_show_events: True if constituent events are printed by default. */
	bool default_show_events;
	/** @has_aggr_mode: True if @aggr_mode was explicitly set by a layer. */
	bool has_aggr_mode;
	/** @has_event_grouping: True if @event_grouping was explicitly set by a layer. */
	bool has_event_grouping;
	/** @has_default_show_events: True if @default_show_events was set by a layer. */
	bool has_default_show_events;
};

/**
 * struct perf_pmu_metricgroup - Internal cached metricgroup description.
 *
 * Stored in &struct perf_pmu->metricgroups. Entries with @desc == NULL
 * act as negative cache entries to avoid rescanning layers on repeated lookups.
 */
struct perf_pmu_metricgroup {
	/** @name: Metricgroup name. */
	char *name;
	/** @desc: Resolved description string, or NULL if undescribed. */
	char *desc;
	/** @from_builtin: True if @desc came from compiled-in jevents tables. */
	bool from_builtin;
};

/**
 * enum pmu_layer_kind - Priority tier of a PMU metadata layer.
 * @PMU_LAYER_USER_DIR: User directory from colon-separated pmu-events.dir (highest).
 * @PMU_LAYER_BUILTIN_CPU: Compiled-in CPUID- and sys-matched jevents tables.
 * @PMU_LAYER_SYSFS: Kernel sysfs /sys/bus/event_source/devices/<pmu>/events/.
 * @PMU_LAYER_BUILTIN_COMMON: Compiled-in default_core / common fallback tables (lowest).
 */
enum pmu_layer_kind {
	PMU_LAYER_USER_DIR,
	PMU_LAYER_BUILTIN_CPU,
	PMU_LAYER_SYSFS,
	PMU_LAYER_BUILTIN_COMMON,
};

/**
 * struct pmu_layer_ops - Stateless backend operations for a PMU layer.
 *
 * Layers are queried in priority order from highest to lowest and merge
 * missing fields into the caller-supplied @alias, @metric, or @mg without
 * overwriting attributes already populated by higher-priority layers.
 */
struct pmu_layer_ops {
	/**
	 * @find_event: Probe a single event @name on @pmu and fill unset fields
	 * in @alias. Returns 0 on success (found or not found), or a negative
	 * errno on fatal error (such as -ENOMEM).
	 */
	int (*find_event)(const struct pmu_layer *layer, struct perf_pmu *pmu,
			  const char *name, struct perf_pmu_alias *alias);
	/**
	 * @for_each_event: Enumerate all events provided by @layer for @pmu
	 * into @pmu->aliases. Returns 0 on success or a negative errno.
	 */
	int (*for_each_event)(const struct pmu_layer *layer,
			      struct perf_pmu *pmu);

	/**
	 * @find_metric: Probe a single metric @name on @pmu and fill unset
	 * fields in @metric. Returns 0 on success or a negative errno.
	 */
	int (*find_metric)(const struct pmu_layer *layer, struct perf_pmu *pmu,
			   const char *name, struct perf_pmu_metric *metric);
	/**
	 * @for_each_metric: Enumerate all metrics provided by @layer for @pmu
	 * into @pmu->metrics. Returns 0 on success or a negative errno.
	 */
	int (*for_each_metric)(const struct pmu_layer *layer,
			       struct perf_pmu *pmu);

	/**
	 * @load_metricgroup: Populate @mg->desc for metricgroup @group on @pmu
	 * if not already set. Returns 0 on success or a negative errno.
	 */
	int (*load_metricgroup)(const struct pmu_layer *layer,
				struct perf_pmu *pmu,
				const char *group,
				struct perf_pmu_metricgroup *mg);
};

/**
 * struct pmu_layer - Single configured layer in the global PMU layer stack.
 */
struct pmu_layer {
	/** @kind: Priority tier of this layer. */
	enum pmu_layer_kind kind;
	/** @ops: Backend vtable implementing lookups and enumeration. */
	const struct pmu_layer_ops *ops;
	/** @root_path: Root directory path for %PMU_LAYER_USER_DIR, else NULL. */
	char *root_path;
};

/**
 * pmu_layers__exit - Tear down the global PMU layer stack and free paths.
 */
void pmu_layers__exit(void);

/**
 * pmu_event_file_kind - Classify a filename inside a PMU events/ directory.
 * @name: Filename (without directory prefix) to inspect.
 * @base_len: Optional output set to the byte length of the event base name
 *            before any recognized sidecar suffix.
 *
 * Return: The matching &enum pmu_event_file_kind (%PMU_EVENT_FILE_BASE if no
 * recognized sidecar suffix is present).
 */
enum pmu_event_file_kind pmu_event_file_kind(const char *name, size_t *base_len);

/**
 * pmu_metric_file_kind - Classify a filename inside a PMU metrics/ directory.
 * @name: Filename (without directory prefix) to inspect.
 * @base_len: Optional output set to the byte length of the metric base name
 *            before any recognized sidecar suffix.
 *
 * Return: The matching &enum pmu_metric_file_kind (%PMU_METRIC_FILE_BASE if no
 * recognized sidecar suffix is present).
 */
enum pmu_metric_file_kind pmu_metric_file_kind(const char *name, size_t *base_len);

/**
 * perf_pmu_free_alias - Free a &struct perf_pmu_alias and its owned strings.
 * @alias: Alias to free (NULL-safe).
 */
void perf_pmu_free_alias(struct perf_pmu_alias *alias);

/**
 * perf_pmu_free_metric - Free a &struct perf_pmu_metric and its owned strings.
 * @metric: Metric to free (NULL-safe).
 */
void perf_pmu_free_metric(struct perf_pmu_metric *metric);

/**
 * perf_pmu_free_metricgroup - Free a &struct perf_pmu_metricgroup and its strings.
 * @mg: Metricgroup entry to free (NULL-safe).
 */
void perf_pmu_free_metricgroup(struct perf_pmu_metricgroup *mg);

/**
 * perf_pmu_metric__to_pmu_metric - Populate a public &struct pmu_metric view.
 * @src: Internal owned &struct perf_pmu_metric cached on a PMU.
 * @dst: Output &struct pmu_metric whose pointers borrow strings owned by @src.
 */
void perf_pmu_metric__to_pmu_metric(const struct perf_pmu_metric *src,
				    struct pmu_metric *dst);

/**
 * pmu_layer__encode_filename - Escape '/' as "%2F" for overlay filenames.
 * @name: Logical event, metric, or metricgroup name.
 * @buf: Destination buffer for the NUL-terminated encoded filename.
 * @size: Size of @buf in bytes.
 *
 * Return: 0 on success, or -EINVAL / -ENAMETOOLONG on invalid or overly long input.
 */
int pmu_layer__encode_filename(const char *name, char *buf, size_t size);

/**
 * pmu_layer__decode_filename - Decode "%2F" escapes back to '/' in a filename.
 * @encoded: Encoded filename buffer (need not be NUL-terminated).
 * @len: Number of bytes to decode from @encoded.
 * @buf: Destination buffer for the NUL-terminated decoded name.
 * @size: Size of @buf in bytes.
 *
 * Return: 0 on success, or -EINVAL / -ENAMETOOLONG on error.
 */
int pmu_layer__decode_filename(const char *encoded, size_t len,
			       char *buf, size_t size);

/**
 * pmu_layer__find_event - Resolve a single event lazily across all PMU layers.
 * @pmu: Target PMU whose @aliases cache is consulted and updated.
 * @name: Event name to look up.
 *
 * Probes user overlay directories, compiled-in CPU/sys tables, kernel sysfs
 * (without scanning sysfs/events/ with readdir()), and compiled-in common
 * fallback tables in priority order, caching the resolved alias on @pmu.
 *
 * Return: Pointer to the cached &struct perf_pmu_alias owned by @pmu, or NULL
 * if the event was not found or allocation failed.
 */
struct perf_pmu_alias *pmu_layer__find_event(struct perf_pmu *pmu,
					     const char *name);

/**
 * pmu_layer__load_events - Enumerate all events across all PMU layers for @pmu.
 * @pmu: Target PMU to populate.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__load_events(struct perf_pmu *pmu);

/**
 * pmu_layer__load_events_at - Enumerate all events using a custom sysfs dirfd.
 * @pmu: Target PMU to populate.
 * @sysfs_fd: Directory fd representing /sys/bus/event_source/devices/ (used by
 *            unit tests and eager-load paths), or -1 to use real sysfs.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__load_events_at(struct perf_pmu *pmu, int sysfs_fd);

/**
 * pmu_layer__merge_event_table - Merge an explicit events table into @pmu.
 * @pmu: Target PMU whose aliases are created or overridden.
 * @table: Compiled-in &struct pmu_events_table to merge (NULL-safe no-op).
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__merge_event_table(struct perf_pmu *pmu,
				 const struct pmu_events_table *table);

/**
 * pmu_layer__merge_sys_events - Merge matching system PMU table events into @pmu.
 * @pmu: Target uncore/system PMU with a non-NULL @pmu->id.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__merge_sys_events(struct perf_pmu *pmu);

/**
 * pmu_layer__find_metric - Resolve a single metric lazily across all PMU layers.
 * @pmu: Target PMU whose @metrics cache is consulted and updated.
 * @name: Metric name to look up.
 *
 * Return: Pointer to the cached &struct perf_pmu_metric owned by @pmu, or NULL
 * if not found or on error.
 */
struct perf_pmu_metric *pmu_layer__find_metric(struct perf_pmu *pmu,
					       const char *name);

/**
 * pmu_layer__load_metrics - Enumerate all metrics across all PMU layers for @pmu.
 * @pmu: Target PMU to populate.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__load_metrics(struct perf_pmu *pmu);

/**
 * pmu_layer__describe_metricgroup - Look up a metricgroup description on @pmu.
 * @pmu: Target PMU whose @metricgroups cache is consulted and updated.
 * @group: Metricgroup name to describe.
 *
 * Return: Cached description string owned by @pmu, or NULL if undescribed.
 */
const char *pmu_layer__describe_metricgroup(struct perf_pmu *pmu,
					    const char *group);

/**
 * struct pmu_layer_export_opts - Filter options for pmu_layer__export_cpuid().
 */
struct pmu_layer_export_opts {
	/** @pmu_glob: Optional PMU name filter glob (NULL matches all PMUs). */
	const char *pmu_glob;
	/** @event_glob: Optional event/metric/metricgroup name filter glob. */
	const char *event_glob;
	/** @events: True to export PMU events. */
	bool events;
	/** @metrics: True to export PMU metrics. */
	bool metrics;
	/** @metricgroups: True to export metricgroup descriptions. */
	bool metricgroups;
	/** @deprecated: True to include deprecated events. */
	bool deprecated;
	/** @exclude_abi: True to skip software ABI PMU events (for 'perf list pmu'). */
	bool exclude_abi;
};

/**
 * pmu_layer__mkdir_p - Recursively create a directory and any missing parents.
 * @path: Directory path to create.
 *
 * Return: 0 on success (including if @path already exists as a directory),
 * or a negative errno on error.
 */
int pmu_layer__mkdir_p(const char *path);

/**
 * pmu_layer__export_event - Export one resolved PMU event into an overlay tree.
 * @root_dir: Destination root directory for host-direct export.
 * @pmu_name: Active PMU name owning @event_name.
 * @event_name: Event name to materialize under @root_dir/<pmu>/events/.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__export_event(const char *root_dir, const char *pmu_name,
			    const char *event_name);

/**
 * pmu_layer__export_metricgroup - Export one metricgroup description file.
 * @root_dir: Destination root directory.
 * @group: Metricgroup name.
 * @desc: Metricgroup description text written to metricgroups/<group>.desc.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__export_metricgroup(const char *root_dir, const char *group,
				  const char *desc);

/**
 * pmu_layer__export_metric - Export one resolved metric and its sidecars.
 * @root_dir: Destination root directory.
 * @eff_pmu: Effective PMU directory name (e.g. "cpu_core" or "default_core").
 * @group: Optional metricgroup list string.
 * @name: Metric name.
 * @desc: Optional brief description.
 * @long_desc: Optional extended description.
 * @expr: Metric expression written to the base metric file.
 * @threshold: Optional threshold expression.
 * @unit: Optional scale/unit string.
 *
 * Return: 0 on success, or a negative errno on error.
 */
int pmu_layer__export_metric(const char *root_dir, const char *eff_pmu,
			     const char *group, const char *name,
			     const char *desc, const char *long_desc,
			     const char *expr, const char *threshold,
			     const char *unit);

/**
 * pmu_layer__export_cpuid - Export compiled-in CPU/sys models into an overlay tree.
 * @root_dir: Destination root directory for models/, cpus/, and sys/ output.
 * @selector: Literal CPUID, system PMU identifier, architecture, "<arch>/<model>"
 *            glob, or "all".
 * @opts: Export filter options controlling which items are written.
 *
 * Return: 0 on success, -ENOENT if @selector matches no compiled-in table,
 * or another negative errno on I/O or allocation error.
 */
int pmu_layer__export_cpuid(const char *root_dir, const char *selector,
			    const struct pmu_layer_export_opts *opts);

#endif /* __PMU_LAYER_H */
