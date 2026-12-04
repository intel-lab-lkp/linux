// SPDX-License-Identifier: GPL-2.0
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <api/fs/fs.h>
#include <api/io.h>
#include <api/io_dir.h>
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include "config.h"
#include "cpumap.h"
#include "debug.h"
#include "hashmap.h"
#include "header.h"
#include "pmu.h"
#include "pmus.h"
#include "pmu-layer.h"
#include "string2.h"
#include "pmu-events/pmu-events.h"

static struct pmu_layer *pmu_layers;
static size_t nr_pmu_layers;
static bool pmu_layers_initialized;
static int active_sysfs_override_fd = -1;

static struct perf_pmu_alias *pmu_layer_alloc_alias(const char *name)
{
	struct perf_pmu_alias *alias = zalloc(sizeof(*alias));

	if (!alias)
		return NULL;

	alias->name = strdup(name);
	if (!alias->name) {
		free(alias);
		return NULL;
	}
	alias->scale = 1.0;
	alias->unit[0] = '\0';
	return alias;
}

static struct perf_pmu_alias *pmu_layer_get_or_create_alias(struct perf_pmu *pmu,
							    const char *name)
{
	struct perf_pmu_alias *alias = NULL, *old_alias = NULL;

	if (hashmap__find(pmu->aliases, name, &alias))
		return alias;

	alias = pmu_layer_alloc_alias(name);
	if (!alias)
		return NULL;

	if (hashmap__set(pmu->aliases, alias->name, alias,
			 /*old_key=*/NULL, &old_alias)) {
		perf_pmu_free_alias(alias);
		return NULL;
	}
	perf_pmu_free_alias(old_alias);
	return alias;
}

static struct perf_pmu_metric *pmu_layer_alloc_metric(const char *name)
{
	struct perf_pmu_metric *metric = zalloc(sizeof(*metric));

	if (!metric)
		return NULL;

	metric->metric_name = strdup(name);
	if (!metric->metric_name) {
		free(metric);
		return NULL;
	}
	return metric;
}

static struct perf_pmu_metric *pmu_layer_get_or_create_metric(struct perf_pmu *pmu,
							      const char *name)
{
	struct perf_pmu_metric *metric = NULL, *old_metric = NULL;

	if (hashmap__find(pmu->metrics, name, &metric))
		return metric;

	metric = pmu_layer_alloc_metric(name);
	if (!metric)
		return NULL;

	if (hashmap__set(pmu->metrics, metric->metric_name, metric,
			 /*old_key=*/NULL, &old_metric)) {
		perf_pmu_free_metric(metric);
		return NULL;
	}
	perf_pmu_free_metric(old_metric);
	return metric;
}

static int pmu_layer_merge_pe(struct perf_pmu_alias *alias,
			      const struct pmu_event *pe,
			      bool is_common)
{
	int ret = 0;

	if (pe->event) {
		if (is_common) {
			if (!alias->legacy_terms) {
				alias->legacy_terms = strdup(pe->event);
				if (!alias->legacy_terms)
					return -ENOMEM;
			}
		} else if (!alias->terms) {
			alias->terms = strdup(pe->event);
			if (!alias->terms)
				return -ENOMEM;
		}
	}

	if (!alias->desc && pe->desc) {
		alias->desc = strdup(pe->desc);
		if (!alias->desc)
			return -ENOMEM;
	}
	if (!alias->long_desc && pe->long_desc) {
		alias->long_desc = strdup(pe->long_desc);
		if (!alias->long_desc)
			return -ENOMEM;
	}
	if (!alias->topic && pe->topic) {
		alias->topic = strdup(pe->topic);
		if (!alias->topic)
			return -ENOMEM;
	}
	if (!alias->pmu_name && pe->pmu && strcmp(pe->pmu, "default_core")) {
		alias->pmu_name = strdup(pe->pmu);
		if (!alias->pmu_name)
			return -ENOMEM;
	}
	if (!alias->compat && pe->compat) {
		alias->compat = strdup(pe->compat);
		if (!alias->compat)
			return -ENOMEM;
	}

	if (!alias->has_per_pkg && pe->perpkg) {
		alias->per_pkg = true;
		alias->has_per_pkg = true;
	}
	if (!alias->has_deprecated && pe->deprecated) {
		alias->deprecated = true;
		alias->has_deprecated = true;
	}

	if (pe->unit && (!alias->has_scale || !alias->has_unit)) {
		char *unit_str = NULL;
		double sval = 1.0;

		ret = perf_pmu__convert_scale(pe->unit, &unit_str, &sval);
		if (ret)
			return ret;
		if (!alias->has_scale) {
			alias->scale = sval;
			alias->has_scale = true;
		}
		if (!alias->has_unit && unit_str) {
			snprintf(alias->unit, sizeof(alias->unit), "%s", unit_str);
			alias->has_unit = true;
		}
	}

	if (!alias->has_retire_lat_mean && pe->retirement_latency_mean) {
		ret = perf_pmu__convert_scale(pe->retirement_latency_mean, NULL,
					      &alias->retirement_latency_mean);
		if (ret)
			return ret;
		alias->has_retire_lat_mean = true;
	}
	if (!alias->has_retire_lat_min && pe->retirement_latency_min) {
		ret = perf_pmu__convert_scale(pe->retirement_latency_min, NULL,
					      &alias->retirement_latency_min);
		if (ret)
			return ret;
		alias->has_retire_lat_min = true;
	}
	if (!alias->has_retire_lat_max && pe->retirement_latency_max) {
		ret = perf_pmu__convert_scale(pe->retirement_latency_max, NULL,
					      &alias->retirement_latency_max);
		if (ret)
			return ret;
		alias->has_retire_lat_max = true;
	}

	return 0;
}

static int pmu_layer_merge_pm(struct perf_pmu_metric *metric,
			      const struct pmu_metric *pm)
{
	if (!metric->pmu && pm->pmu) {
		metric->pmu = strdup(pm->pmu);
		if (!metric->pmu)
			return -ENOMEM;
	}
	if (!metric->metric_expr && pm->metric_expr) {
		metric->metric_expr = strdup(pm->metric_expr);
		if (!metric->metric_expr)
			return -ENOMEM;
	}
	if (!metric->metric_group && pm->metric_group) {
		metric->metric_group = strdup(pm->metric_group);
		if (!metric->metric_group)
			return -ENOMEM;
	}
	if (!metric->metric_threshold && pm->metric_threshold) {
		metric->metric_threshold = strdup(pm->metric_threshold);
		if (!metric->metric_threshold)
			return -ENOMEM;
	}
	if (!metric->unit && pm->unit) {
		metric->unit = strdup(pm->unit);
		if (!metric->unit)
			return -ENOMEM;
	}
	if (!metric->compat && pm->compat) {
		metric->compat = strdup(pm->compat);
		if (!metric->compat)
			return -ENOMEM;
	}
	if (!metric->desc && pm->desc) {
		metric->desc = strdup(pm->desc);
		if (!metric->desc)
			return -ENOMEM;
	}
	if (!metric->long_desc && pm->long_desc) {
		metric->long_desc = strdup(pm->long_desc);
		if (!metric->long_desc)
			return -ENOMEM;
	}
	if (!metric->metricgroup_no_group && pm->metricgroup_no_group) {
		metric->metricgroup_no_group = strdup(pm->metricgroup_no_group);
		if (!metric->metricgroup_no_group)
			return -ENOMEM;
	}
	if (!metric->default_metricgroup_name && pm->default_metricgroup_name) {
		metric->default_metricgroup_name = strdup(pm->default_metricgroup_name);
		if (!metric->default_metricgroup_name)
			return -ENOMEM;
	}
	if (!metric->has_aggr_mode && pm->aggr_mode) {
		metric->aggr_mode = pm->aggr_mode;
		metric->has_aggr_mode = true;
	}
	if (!metric->has_event_grouping && pm->event_grouping != MetricGroupEvents) {
		metric->event_grouping = pm->event_grouping;
		metric->has_event_grouping = true;
	}
	if (!metric->has_default_show_events && pm->default_show_events) {
		metric->default_show_events = true;
		metric->has_default_show_events = true;
	}
	return 0;
}

struct builtin_find_event_ctx {
	struct perf_pmu *pmu;
	const char *name;
	struct perf_pmu_alias *alias;
	bool is_common;
};

static bool pmu_layer_alias_is_empty(const struct perf_pmu_alias *alias)
{
	return !alias->terms && !alias->legacy_terms &&
	       !alias->desc && !alias->long_desc && !alias->topic &&
	       !alias->pmu_name && !alias->compat && !alias->has_scale &&
	       !alias->has_unit && !alias->has_per_pkg &&
	       !alias->has_snapshot && !alias->has_deprecated &&
	       !alias->has_retire_lat_mean && !alias->has_retire_lat_min &&
	       !alias->has_retire_lat_max;
}

static void pmu_layer_canon_alias_name(struct perf_pmu_alias *alias,
				       const char *canon)
{
	char *dup_name;

	if (!canon || !canon[0] || !pmu_layer_alias_is_empty(alias) ||
	    !strcmp(alias->name, canon))
		return;

	dup_name = strdup(canon);
	if (dup_name) {
		free(alias->name);
		alias->name = dup_name;
	}
}

static int builtin_find_event_cb(const struct pmu_event *pe,
				 const struct pmu_events_table *table __maybe_unused,
				 void *vdata)
{
	struct builtin_find_event_ctx *ctx = vdata;

	pmu_layer_canon_alias_name(ctx->alias, pe->name);
	return pmu_layer_merge_pe(ctx->alias, pe, ctx->is_common);
}

static int builtin_find_sys_event_cb(const struct pmu_event *pe,
				     const struct pmu_events_table *table __maybe_unused,
				     void *vdata)
{
	struct builtin_find_event_ctx *ctx = vdata;
	int ret;

	if (!pe->name || !pe->compat || !pe->pmu)
		return 0;
	if (strcasecmp(pe->name, ctx->name) != 0)
		return 0;
	if (!perf_pmu__name_wildcard_match(ctx->pmu, pe->pmu))
		return 0;
	if (!pmu_uncore_identifier_match(pe->compat, ctx->pmu->id))
		return 0;
	pmu_layer_canon_alias_name(ctx->alias, pe->name);
	ret = pmu_layer_merge_pe(ctx->alias, pe, /*is_common=*/false);
	return ret ? ret : 1;
}

struct builtin_iter_event_ctx {
	struct perf_pmu *pmu;
	bool is_common;
	bool override_existing;
};

static int pmu_layer_override_pe(struct perf_pmu_alias *alias,
				 const struct pmu_event *pe)
{
	char *new_terms = NULL, *new_desc = NULL, *new_long_desc = NULL;
	char *new_topic = NULL, *new_pmu_name = NULL, *new_compat = NULL;
	char *unit_str = NULL;
	double new_scale = 1.0, new_rl_mean = 0, new_rl_min = 0, new_rl_max = 0;
	int ret = 0;

	if (pe->event) {
		new_terms = strdup(pe->event);
		if (!new_terms)
			return -ENOMEM;
	}
	if (pe->desc) {
		new_desc = strdup(pe->desc);
		if (!new_desc) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	if (pe->long_desc) {
		new_long_desc = strdup(pe->long_desc);
		if (!new_long_desc) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	if (pe->topic) {
		new_topic = strdup(pe->topic);
		if (!new_topic) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	if (pe->pmu && strcmp(pe->pmu, "default_core")) {
		new_pmu_name = strdup(pe->pmu);
		if (!new_pmu_name) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	if (pe->compat) {
		new_compat = strdup(pe->compat);
		if (!new_compat) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	if (pe->unit) {
		ret = perf_pmu__convert_scale(pe->unit, &unit_str, &new_scale);
		if (ret)
			goto out_err;
	}
	if (pe->retirement_latency_mean) {
		ret = perf_pmu__convert_scale(pe->retirement_latency_mean, NULL,
					      &new_rl_mean);
		if (ret)
			goto out_err;
	}
	if (pe->retirement_latency_min) {
		ret = perf_pmu__convert_scale(pe->retirement_latency_min, NULL,
					      &new_rl_min);
		if (ret)
			goto out_err;
	}
	if (pe->retirement_latency_max) {
		ret = perf_pmu__convert_scale(pe->retirement_latency_max, NULL,
					      &new_rl_max);
		if (ret)
			goto out_err;
	}

	if (new_terms) {
		if (alias->terms_from_legacy && !alias->legacy_terms) {
			alias->legacy_terms = alias->terms;
			alias->terms = NULL;
			alias->terms_from_legacy = false;
		} else {
			free(alias->terms);
		}
		alias->terms = new_terms;
	}
	if (new_desc) {
		free(alias->desc);
		alias->desc = new_desc;
	}
	if (new_long_desc) {
		free(alias->long_desc);
		alias->long_desc = new_long_desc;
	}
	if (new_topic) {
		free(alias->topic);
		alias->topic = new_topic;
	}
	if (new_pmu_name) {
		free(alias->pmu_name);
		alias->pmu_name = new_pmu_name;
	}
	if (new_compat) {
		free(alias->compat);
		alias->compat = new_compat;
	}
	if (pe->perpkg) {
		alias->per_pkg = true;
		alias->has_per_pkg = true;
	}
	if (pe->deprecated) {
		alias->deprecated = true;
		alias->has_deprecated = true;
	}
	if (pe->unit) {
		alias->scale = new_scale;
		alias->has_scale = true;
		if (unit_str) {
			snprintf(alias->unit, sizeof(alias->unit), "%s", unit_str);
			alias->has_unit = true;
		}
	}
	if (pe->retirement_latency_mean) {
		alias->retirement_latency_mean = new_rl_mean;
		alias->has_retire_lat_mean = true;
	}
	if (pe->retirement_latency_min) {
		alias->retirement_latency_min = new_rl_min;
		alias->has_retire_lat_min = true;
	}
	if (pe->retirement_latency_max) {
		alias->retirement_latency_max = new_rl_max;
		alias->has_retire_lat_max = true;
	}
	return 0;

out_err:
	free(new_terms);
	free(new_desc);
	free(new_long_desc);
	free(new_topic);
	free(new_pmu_name);
	free(new_compat);
	return ret;
}

static int builtin_for_each_event_cb(const struct pmu_event *pe,
				     const struct pmu_events_table *table __maybe_unused,
				     void *vdata)
{
	struct builtin_iter_event_ctx *ctx = vdata;
	struct perf_pmu_alias *alias;

	if (!pe->name)
		return 0;

	alias = pmu_layer_get_or_create_alias(ctx->pmu, pe->name);
	if (!alias)
		return -ENOMEM;
	if (ctx->override_existing)
		return pmu_layer_override_pe(alias, pe);
	if (alias->resolved)
		return 0;

	return pmu_layer_merge_pe(alias, pe, ctx->is_common);
}

static int builtin_for_each_sys_event_cb(const struct pmu_event *pe,
					 const struct pmu_events_table *table __maybe_unused,
					 void *vdata)
{
	struct builtin_iter_event_ctx *ctx = vdata;
	struct perf_pmu_alias *alias;

	if (!pe->name || !pe->compat || !pe->pmu)
		return 0;
	if (!perf_pmu__name_wildcard_match(ctx->pmu, pe->pmu))
		return 0;
	if (!pmu_uncore_identifier_match(pe->compat, ctx->pmu->id))
		return 0;

	alias = pmu_layer_get_or_create_alias(ctx->pmu, pe->name);
	if (!alias)
		return -ENOMEM;
	if (ctx->override_existing)
		return pmu_layer_override_pe(alias, pe);
	if (alias->resolved)
		return 0;

	return pmu_layer_merge_pe(alias, pe, /*is_common=*/false);
}

struct builtin_find_metric_ctx {
	struct perf_pmu *pmu;
	const char *name;
	struct perf_pmu_metric *metric;
};

static int builtin_find_metric_cb(const struct pmu_metric *pm,
				  const struct pmu_metrics_table *table __maybe_unused,
				  void *vdata)
{
	struct builtin_find_metric_ctx *ctx = vdata;

	return pmu_layer_merge_pm(ctx->metric, pm);
}

static int builtin_find_sys_metric_cb(const struct pmu_metric *pm,
				      const struct pmu_metrics_table *table __maybe_unused,
				      void *vdata)
{
	struct builtin_find_metric_ctx *ctx = vdata;
	int ret;

	if (!pm->metric_name || !pm->compat || !pm->pmu)
		return 0;
	if (strcmp(pm->metric_name, ctx->name) != 0)
		return 0;
	if (!perf_pmu__name_wildcard_match(ctx->pmu, pm->pmu))
		return 0;
	if (!pmu_uncore_identifier_match(pm->compat, ctx->pmu->id))
		return 0;
	ret = pmu_layer_merge_pm(ctx->metric, pm);
	return ret ? ret : 1;
}

static int builtin_for_each_metric_cb(const struct pmu_metric *pm,
				      const struct pmu_metrics_table *table __maybe_unused,
				      void *vdata)
{
	struct perf_pmu *pmu = vdata;
	struct perf_pmu_metric *metric;

	if (!pm->metric_name)
		return 0;
	if (pm->pmu && !perf_pmu__name_wildcard_match(pmu, pm->pmu))
		return 0;

	metric = pmu_layer_get_or_create_metric(pmu, pm->metric_name);
	if (!metric)
		return -ENOMEM;

	return pmu_layer_merge_pm(metric, pm);
}

static int builtin_for_each_sys_metric_cb(const struct pmu_metric *pm,
					  const struct pmu_metrics_table *table __maybe_unused,
					  void *vdata)
{
	struct perf_pmu *pmu = vdata;
	struct perf_pmu_metric *metric;

	if (!pm->metric_name || !pm->compat || !pm->pmu)
		return 0;
	if (!perf_pmu__name_wildcard_match(pmu, pm->pmu))
		return 0;
	if (!pmu_uncore_identifier_match(pm->compat, pmu->id))
		return 0;

	metric = pmu_layer_get_or_create_metric(pmu, pm->metric_name);
	if (!metric)
		return -ENOMEM;

	return pmu_layer_merge_pm(metric, pm);
}

static int builtin_cpu_find_event(const struct pmu_layer *layer __maybe_unused,
				  struct perf_pmu *pmu, const char *name,
				  struct perf_pmu_alias *alias)
{
	struct builtin_find_event_ctx ctx = {
		.pmu = pmu,
		.name = name,
		.alias = alias,
		.is_common = false,
	};
	bool found = false;
	int ret;

	if (pmu->events_table) {
		ret = pmu_events_table__find_event(pmu->events_table, pmu, name,
						   builtin_find_event_cb, &ctx);
		if (ret == 0)
			found = true;
		else if (ret != PMU_EVENTS__NOT_FOUND)
			return ret;
	}
	if (!found && pmu->id) {
		ret = pmu_for_each_sys_event(builtin_find_sys_event_cb, &ctx);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int builtin_cpu_for_each_event(const struct pmu_layer *layer __maybe_unused,
				      struct perf_pmu *pmu)
{
	struct builtin_iter_event_ctx ctx = {
		.pmu = pmu,
		.is_common = false,
	};
	int ret;

	if (pmu->events_table) {
		ret = pmu_events_table__for_each_event(pmu->events_table, pmu,
						       builtin_for_each_event_cb, &ctx);
		if (ret)
			return ret;
	}
	if (pmu->id) {
		ret = pmu_for_each_sys_event(builtin_for_each_sys_event_cb, &ctx);
		if (ret)
			return ret;
	}
	return 0;
}

static int builtin_cpu_find_metric(const struct pmu_layer *layer __maybe_unused,
				   struct perf_pmu *pmu, const char *name,
				   struct perf_pmu_metric *metric)
{
	struct builtin_find_metric_ctx ctx = {
		.pmu = pmu,
		.name = name,
		.metric = metric,
	};
	bool found = false;
	int ret;

	if (pmu->metrics_table) {
		ret = pmu_metrics_table__find_metric(pmu->metrics_table, pmu, name,
						     builtin_find_metric_cb, &ctx);
		if (ret == 0)
			found = true;
		else if (ret != PMU_METRICS__NOT_FOUND)
			return ret;
	}
	if (!found && pmu->id) {
		ret = pmu_for_each_sys_metric(builtin_find_sys_metric_cb, &ctx);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int builtin_cpu_for_each_metric(const struct pmu_layer *layer __maybe_unused,
				       struct perf_pmu *pmu)
{
	int ret;

	if (pmu->metrics_table) {
		ret = pmu_metrics_table__for_each_pmu_metric(pmu->metrics_table, pmu,
							     builtin_for_each_metric_cb, pmu);
		if (ret)
			return ret;
	}
	if (pmu->id) {
		ret = pmu_for_each_sys_metric(builtin_for_each_sys_metric_cb, pmu);
		if (ret)
			return ret;
	}
	return 0;
}

struct builtin_sys_mg_ctx {
	struct perf_pmu *pmu;
	const char *group;
	const char *desc;
	const struct pmu_metrics_table *last_table;
};

static int builtin_sys_metricgroup_cb(const struct pmu_metric *pm,
				      const struct pmu_metrics_table *table,
				      void *vdata)
{
	struct builtin_sys_mg_ctx *ctx = vdata;
	const char *desc;

	if (table == ctx->last_table)
		return 0;
	desc = pmu_metrics_table__describe_metricgroup(table, ctx->group);
	if (!desc) {
		ctx->last_table = table;
		return 0;
	}
	if (!pm->compat || !pm->pmu)
		return 0;
	if (!perf_pmu__name_wildcard_match(ctx->pmu, pm->pmu))
		return 0;
	if (!pmu_uncore_identifier_match(pm->compat, ctx->pmu->id))
		return 0;

	ctx->desc = desc;
	return 1;
}

static int builtin_cpu_load_metricgroup(const struct pmu_layer *layer __maybe_unused,
					struct perf_pmu *pmu,
					const char *group,
					struct perf_pmu_metricgroup *mg)
{
	const char *desc = NULL;

	if (mg->desc)
		return 0;

	if (pmu->metrics_table)
		desc = pmu_metrics_table__describe_metricgroup(pmu->metrics_table,
							       group);
	if (!desc && pmu->id) {
		struct builtin_sys_mg_ctx ctx = {
			.pmu = pmu,
			.group = group,
		};

		pmu_for_each_sys_metric(builtin_sys_metricgroup_cb, &ctx);
		desc = ctx.desc;
	}
	if (!desc)
		return 0;

	mg->desc = strdup(desc);
	if (!mg->desc)
		return -ENOMEM;
	mg->from_builtin = true;
	return 0;
}

static const struct pmu_layer_ops builtin_cpu_layer_ops = {
	.find_event = builtin_cpu_find_event,
	.for_each_event = builtin_cpu_for_each_event,
	.find_metric = builtin_cpu_find_metric,
	.for_each_metric = builtin_cpu_for_each_metric,
	.load_metricgroup = builtin_cpu_load_metricgroup,
};

static int builtin_common_find_event(const struct pmu_layer *layer __maybe_unused,
				     struct perf_pmu *pmu, const char *name,
				     struct perf_pmu_alias *alias)
{
	const struct pmu_events_table *table;
	struct builtin_find_event_ctx ctx = {
		.pmu = pmu,
		.name = name,
		.alias = alias,
		.is_common = true,
	};
	int ret;

	if (!pmu->is_core)
		return 0;

	table = perf_pmu__default_core_events_table();
	if (!table)
		return 0;

	ret = pmu_events_table__find_event(table, pmu, name,
					   builtin_find_event_cb, &ctx);
	if (ret == PMU_EVENTS__NOT_FOUND)
		return 0;
	return ret;
}

static int builtin_common_for_each_event(const struct pmu_layer *layer __maybe_unused,
					 struct perf_pmu *pmu)
{
	const struct pmu_events_table *table;
	struct builtin_iter_event_ctx ctx = {
		.pmu = pmu,
		.is_common = true,
	};

	if (!pmu->is_core)
		return 0;

	table = perf_pmu__default_core_events_table();
	if (!table)
		return 0;

	return pmu_events_table__for_each_event(table, pmu,
						builtin_for_each_event_cb, &ctx);
}

static int builtin_common_find_metric(const struct pmu_layer *layer __maybe_unused,
				      struct perf_pmu *pmu, const char *name,
				      struct perf_pmu_metric *metric)
{
	const struct pmu_metrics_table *table;
	struct builtin_find_metric_ctx ctx = {
		.pmu = pmu,
		.name = name,
		.metric = metric,
	};
	int ret;

	if (!pmu->is_core)
		return 0;

	table = pmu_metrics_table__default();
	if (!table)
		return 0;

	ret = pmu_metrics_table__find_metric(table, pmu, name,
					     builtin_find_metric_cb, &ctx);
	if (ret == PMU_METRICS__NOT_FOUND)
		return 0;
	return ret;
}

static int builtin_common_for_each_metric(const struct pmu_layer *layer __maybe_unused,
					  struct perf_pmu *pmu)
{
	const struct pmu_metrics_table *table;

	if (!pmu->is_core)
		return 0;

	table = pmu_metrics_table__default();
	if (!table)
		return 0;

	return pmu_metrics_table__for_each_pmu_metric(table, pmu,
						      builtin_for_each_metric_cb, pmu);
}

static int builtin_common_load_metricgroup(const struct pmu_layer *layer __maybe_unused,
					   struct perf_pmu *pmu,
					   const char *group,
					   struct perf_pmu_metricgroup *mg)
{
	const char *desc;

	if (!pmu->is_core || mg->desc)
		return 0;

	desc = pmu_metrics_table__describe_metricgroup(pmu_metrics_table__default(),
						       group);
	if (!desc)
		return 0;

	mg->desc = strdup(desc);
	if (!mg->desc)
		return -ENOMEM;
	mg->from_builtin = true;
	return 0;
}

static const struct pmu_layer_ops builtin_common_layer_ops = {
	.find_event = builtin_common_find_event,
	.for_each_event = builtin_common_for_each_event,
	.find_metric = builtin_common_find_metric,
	.for_each_metric = builtin_common_for_each_metric,
	.load_metricgroup = builtin_common_load_metricgroup,
};

int pmu_layer__encode_filename(const char *name, char *buf, size_t size)
{
	size_t out = 0;

	if (!name || size == 0)
		return -EINVAL;

	for (size_t i = 0; name[i] != '\0'; i++) {
		if (name[i] == '/') {
			if (out + 3 >= size)
				return -ENAMETOOLONG;
			buf[out++] = '%';
			buf[out++] = '2';
			buf[out++] = 'F';
		} else {
			if (out + 1 >= size)
				return -ENAMETOOLONG;
			buf[out++] = name[i];
		}
	}
	buf[out] = '\0';
	return 0;
}

int pmu_layer__decode_filename(const char *encoded, size_t len,
			       char *buf, size_t size)
{
	size_t out = 0;

	if (!encoded || size == 0)
		return -EINVAL;

	for (size_t i = 0; i < len; i++) {
		if (i + 2 < len && encoded[i] == '%' && encoded[i + 1] == '2' &&
		    (encoded[i + 2] == 'F' || encoded[i + 2] == 'f')) {
			if (out + 1 >= size)
				return -ENAMETOOLONG;
			buf[out++] = '/';
			i += 2;
		} else {
			if (out + 1 >= size)
				return -ENAMETOOLONG;
			buf[out++] = encoded[i];
		}
	}
	buf[out] = '\0';
	return 0;
}

static int dir_read_fd(int fd, bool single_read, char **out_str)
{
	char stack_buf[4096];
	char *buf = NULL;
	size_t cap, len = 0;
	ssize_t n;
	int ret = 0;

	do {
		n = read(fd, stack_buf, sizeof(stack_buf));
	} while (n < 0 && errno == EINTR);

	if (n < 0) {
		ret = -errno;
		close(fd);
		return ret;
	}

	len = (size_t)n;
	if (n == 0 || (single_read && len < sizeof(stack_buf))) {
		close(fd);
		if (len > 0 && stack_buf[len - 1] == '\n') {
			len--;
			if (len > 0 && stack_buf[len - 1] == '\r')
				len--;
		}
		buf = malloc(len + 1);
		if (!buf)
			return -ENOMEM;
		if (len > 0)
			memcpy(buf, stack_buf, len);
		buf[len] = '\0';
		*out_str = buf;
		return 0;
	}

	cap = len < sizeof(stack_buf) ? len + 256 : sizeof(stack_buf) * 2;
	buf = malloc(cap);
	if (!buf) {
		close(fd);
		return -ENOMEM;
	}
	memcpy(buf, stack_buf, len);

	for (;;) {
		if (len + 1 >= cap) {
			char *next;

			cap *= 2;
			next = realloc(buf, cap);
			if (!next) {
				free(buf);
				close(fd);
				return -ENOMEM;
			}
			buf = next;
		}
		n = read(fd, buf + len, cap - len - 1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			free(buf);
			close(fd);
			return ret;
		}
		if (n == 0)
			break;
		len += (size_t)n;
	}
	close(fd);

	if (len > 0 && buf[len - 1] == '\n') {
		len--;
		if (len > 0 && buf[len - 1] == '\r')
			len--;
	}
	buf[len] = '\0';
	*out_str = buf;
	return 0;
}

static int dir_read_file_at_mode(int dirfd, const char *filename,
				 bool single_read, char **out_str)
{
	int fd = openat(dirfd, filename, O_RDONLY);

	if (fd < 0)
		return -errno;
	return dir_read_fd(fd, single_read, out_str);
}

static int dir_read_file_at(int dirfd, const char *filename, char **out_str)
{
	return dir_read_file_at_mode(dirfd, filename, /*single_read=*/false, out_str);
}

static int parse_bool_str(char *str, bool *out_val)
{
	size_t len = strlen(str);

	while (len > 0 && isspace((unsigned char)str[len - 1]))
		str[--len] = '\0';

	if (!strcmp(str, "1") || !strcasecmp(str, "true") || !strcasecmp(str, "yes")) {
		*out_val = true;
		return 0;
	}
	if (!strcmp(str, "0") || !strcasecmp(str, "false") || !strcasecmp(str, "no")) {
		*out_val = false;
		return 0;
	}
	return -EINVAL;
}

static int dir_apply_event_file(int events_fd, const char *filename,
				enum pmu_event_file_kind kind,
				const char *pmu_dir_name,
				bool is_sysfs,
				struct perf_pmu_alias *alias,
				bool *matched)
{
	char *val = NULL;
	bool bval;
	int r = -ENOENT;

	switch (kind) {
	case PMU_EVENT_FILE_BASE:
		if (!alias->terms) {
			r = dir_read_file_at_mode(events_fd, filename, is_sysfs, &val);
			if (r == 0) {
				alias->terms = val;
				if (is_sysfs) {
					alias->from_sysfs = true;
					alias->info_loaded = true;
				}
			}
		}
		break;
	case PMU_EVENT_FILE_LEGACY_TERMS:
		if (!alias->legacy_terms) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0)
				alias->legacy_terms = val;
		}
		break;
	case PMU_EVENT_FILE_UNIT:
		if (!alias->has_unit) {
			r = dir_read_file_at_mode(events_fd, filename, is_sysfs, &val);
			if (r == 0) {
				snprintf(alias->unit, sizeof(alias->unit), "%s", val);
				alias->has_unit = true;
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_SCALE:
		if (!alias->has_scale) {
			r = dir_read_file_at_mode(events_fd, filename, is_sysfs, &val);
			if (r == 0) {
				if (perf_pmu__convert_scale(val, NULL, &alias->scale) == 0)
					alias->has_scale = true;
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_SCALE_UNIT:
		if (!alias->has_scale || !alias->has_unit) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0) {
				char *unit_str = NULL;
				double sval = 1.0;

				if (perf_pmu__convert_scale(val, &unit_str, &sval) == 0) {
					if (!alias->has_scale) {
						alias->scale = sval;
						alias->has_scale = true;
					}
					if (!alias->has_unit && unit_str) {
						snprintf(alias->unit, sizeof(alias->unit),
							 "%s", unit_str);
						alias->has_unit = true;
					}
				}
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_PER_PKG:
		if (!alias->has_per_pkg) {
			r = dir_read_file_at_mode(events_fd, filename, is_sysfs, &val);
			if (r == 0) {
				if (parse_bool_str(val, &bval) == 0) {
					alias->per_pkg = bval;
					alias->has_per_pkg = true;
				}
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_SNAPSHOT:
		if (!alias->has_snapshot) {
			r = dir_read_file_at_mode(events_fd, filename, is_sysfs, &val);
			if (r == 0) {
				if (parse_bool_str(val, &bval) == 0) {
					alias->snapshot = bval;
					alias->has_snapshot = true;
				}
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_DEPRECATED:
		if (!alias->has_deprecated) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0) {
				if (parse_bool_str(val, &bval) == 0) {
					alias->deprecated = bval;
					alias->has_deprecated = true;
				}
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_DESC:
		if (!alias->desc) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0)
				alias->desc = val;
		}
		break;
	case PMU_EVENT_FILE_LONG_DESC:
		if (!alias->long_desc) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0)
				alias->long_desc = val;
		}
		break;
	case PMU_EVENT_FILE_TOPIC:
		if (!alias->topic) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0)
				alias->topic = val;
		}
		break;
	case PMU_EVENT_FILE_COMPAT:
		if (!alias->compat) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0)
				alias->compat = val;
		}
		break;
	case PMU_EVENT_FILE_RETIRE_LAT_MEAN:
		if (!alias->has_retire_lat_mean) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0) {
				if (perf_pmu__convert_scale(val, NULL,
							    &alias->retirement_latency_mean) == 0)
					alias->has_retire_lat_mean = true;
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_RETIRE_LAT_MIN:
		if (!alias->has_retire_lat_min) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0) {
				if (perf_pmu__convert_scale(val, NULL,
							    &alias->retirement_latency_min) == 0)
					alias->has_retire_lat_min = true;
				free(val);
			}
		}
		break;
	case PMU_EVENT_FILE_RETIRE_LAT_MAX:
		if (!alias->has_retire_lat_max) {
			r = dir_read_file_at(events_fd, filename, &val);
			if (r == 0) {
				if (perf_pmu__convert_scale(val, NULL,
							    &alias->retirement_latency_max) == 0)
					alias->has_retire_lat_max = true;
				free(val);
			}
		}
		break;
	default:
		break;
	}

	if (r == 0) {
		if (matched)
			*matched = true;
		if (!is_sysfs && !alias->pmu_name && pmu_dir_name &&
		    strcmp(pmu_dir_name, "default_core") != 0) {
			alias->pmu_name = strdup(pmu_dir_name);
			if (!alias->pmu_name)
				return -ENOMEM;
		}
	}
	return r == -ENOMEM ? -ENOMEM : 0;
}

static int parse_aggr_mode_str(const char *str, enum aggr_mode_class *out)
{
	if (!strcasecmp(str, "PerChip") || !strcmp(str, "1")) {
		*out = PerChip;
		return 0;
	}
	if (!strcasecmp(str, "PerCore") || !strcmp(str, "2")) {
		*out = PerCore;
		return 0;
	}
	return -EINVAL;
}

static int parse_constraint_str(const char *str, enum metric_event_groups *out)
{
	if (!strcasecmp(str, "GROUP_EVENTS") || !strcmp(str, "0")) {
		*out = MetricGroupEvents;
		return 0;
	}
	if (!strcasecmp(str, "NO_GROUP_EVENTS") || !strcmp(str, "1")) {
		*out = MetricNoGroupEvents;
		return 0;
	}
	if (!strcasecmp(str, "NO_GROUP_EVENTS_NMI") ||
	    !strcasecmp(str, "NO_NMI_WATCHDOG") || !strcmp(str, "2")) {
		*out = MetricNoGroupEventsNmi;
		return 0;
	}
	if (!strcasecmp(str, "NO_GROUP_EVENTS_SMT") || !strcmp(str, "3")) {
		*out = MetricNoGroupEventsSmt;
		return 0;
	}
	if (!strcasecmp(str, "NO_THRESHOLD_AND_NMI") || !strcmp(str, "4")) {
		*out = MetricNoGroupEventsThresholdAndNmi;
		return 0;
	}
	return -EINVAL;
}

static int dir_apply_metric_file(int metrics_fd, const char *filename,
				 enum pmu_metric_file_kind kind,
				 const char *pmu_dir_name,
				 struct perf_pmu_metric *metric,
				 bool *matched)
{
	char *val = NULL;
	bool bval;
	int r = -ENOENT;

	switch (kind) {
	case PMU_METRIC_FILE_BASE:
		if (!metric->metric_expr) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->metric_expr = val;
		} else if (faccessat(metrics_fd, filename, F_OK, 0) == 0) {
			r = 0;
		}
		break;
	case PMU_METRIC_FILE_SCALE_UNIT:
		if (!metric->unit) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->unit = val;
		}
		break;
	case PMU_METRIC_FILE_DESC:
		if (!metric->desc) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->desc = val;
		}
		break;
	case PMU_METRIC_FILE_LONG_DESC:
		if (!metric->long_desc) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->long_desc = val;
		}
		break;
	case PMU_METRIC_FILE_GROUP:
		if (!metric->metric_group) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->metric_group = val;
		}
		break;
	case PMU_METRIC_FILE_NO_GROUP:
		if (!metric->metricgroup_no_group) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->metricgroup_no_group = val;
		}
		break;
	case PMU_METRIC_FILE_DEFAULT_GROUP:
		if (!metric->default_metricgroup_name) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->default_metricgroup_name = val;
		}
		break;
	case PMU_METRIC_FILE_THRESHOLD:
		if (!metric->metric_threshold) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->metric_threshold = val;
		}
		break;
	case PMU_METRIC_FILE_COMPAT:
		if (!metric->compat) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0)
				metric->compat = val;
		}
		break;
	case PMU_METRIC_FILE_AGGR_MODE:
		if (!metric->has_aggr_mode) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0) {
				if (parse_aggr_mode_str(val, &metric->aggr_mode) == 0)
					metric->has_aggr_mode = true;
				free(val);
			}
		}
		break;
	case PMU_METRIC_FILE_CONSTRAINT:
		if (!metric->has_event_grouping) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0) {
				if (parse_constraint_str(val, &metric->event_grouping) == 0)
					metric->has_event_grouping = true;
				free(val);
			}
		}
		break;
	case PMU_METRIC_FILE_SHOW_EVENTS:
		if (!metric->has_default_show_events) {
			r = dir_read_file_at(metrics_fd, filename, &val);
			if (r == 0) {
				if (parse_bool_str(val, &bval) == 0) {
					metric->default_show_events = bval;
					metric->has_default_show_events = true;
				}
				free(val);
			}
		}
		break;
	default:
		break;
	}

	if (r == 0) {
		if (matched)
			*matched = true;
		if (!metric->pmu && pmu_dir_name) {
			metric->pmu = strdup(pmu_dir_name);
			if (!metric->pmu)
				return -ENOMEM;
		}
	}
	return r == -ENOMEM ? -ENOMEM : 0;
}

static size_t build_cpuid_candidates(const char *cpuid,
				     char candidates[][128],
				     size_t max_candidates)
{
	size_t n = 0, len;

	if (!cpuid || !cpuid[0] || max_candidates == 0)
		return 0;

	len = strlen(cpuid);
	if (len >= sizeof(candidates[0]))
		return 0;

	snprintf(candidates[n++], sizeof(candidates[0]), "%s", cpuid);

	if (strchr(cpuid, '-') || strchr(cpuid, ',')) {
		char sep = strchr(cpuid, '-') ? '-' : ',';
		char work[128];

		snprintf(work, sizeof(work), "%s", cpuid);
		while (n < max_candidates) {
			char *last = strrchr(work, sep);

			if (!last || last == work || !strchr(work, sep) ||
			    strchr(work, sep) == last)
				break;
			*last = '\0';
			snprintf(candidates[n++], sizeof(candidates[0]), "%s", work);
		}
	} else if (!strncmp(cpuid, "0x", 2) || !strncmp(cpuid, "0X", 2)) {
		char *end = NULL;
		unsigned long long val = strtoull(cpuid, &end, 16);

		if (end && *end == '\0' && n < max_candidates) {
			if (len == 18) {
				/* ARM64 MIDR: zero Variant[23:20] and Revision[3:0]. */
				unsigned long long masked = val & ~0x00f0000fULL;

				if (masked != val)
					snprintf(candidates[n++], sizeof(candidates[0]),
						 "0x%016llx", masked);
			} else if (len == 10) {
				/* PowerPC PVR: zero Revision[15:0]. */
				unsigned long long masked = val & ~0xffffULL;

				if (masked != val)
					snprintf(candidates[n++], sizeof(candidates[0]),
						 "0x%08llx", masked);
			}
		}
	}
	return n;
}

static const char *pmu_layer_get_cpuid(struct perf_pmu *pmu, char **owned_out)
{
	const char *env_cpuid = getenv("PERF_CPUID");

	*owned_out = NULL;
	if (env_cpuid && env_cpuid[0])
		return env_cpuid;

	if (!pmu) {
		*owned_out = get_cpuid_str((struct perf_cpu){ -1 });
		return *owned_out;
	}

	if (!pmu->cpuid_loaded) {
		struct perf_cpu cpu = perf_cpu_map__min(pmu->cpus);

		pmu->cpuid = get_cpuid_str(cpu);
		if (!pmu->cpuid)
			pmu->cpuid = get_cpuid_str((struct perf_cpu){ -1 });
		pmu->cpuid_loaded = true;
	}
	return pmu->cpuid;
}

typedef int (*dir_scope_cb)(int scope_fd, struct perf_pmu *pmu, void *ctx);

static int dir_for_each_scope(const struct pmu_layer *layer,
			      struct perf_pmu *pmu,
			      dir_scope_cb cb, void *ctx)
{
	int root_fd, cpus_fd, ret = 0;

	if (!layer->root_path || !layer->root_path[0])
		return 0;

	root_fd = open(layer->root_path, O_RDONLY | O_DIRECTORY);
	if (root_fd < 0)
		return 0;

	/* 1. Exact and deterministic base CPUID scopes under <root>/cpus/. */
	cpus_fd = openat(root_fd, "cpus", O_RDONLY | O_DIRECTORY);
	if (cpus_fd >= 0) {
		char *owned_cpuid = NULL;
		const char *cpuid = pmu_layer_get_cpuid(pmu, &owned_cpuid);

		if (cpuid) {
			char cands[6][128];
			size_t nr_cands = build_cpuid_candidates(cpuid, cands,
								 ARRAY_SIZE(cands));

			for (size_t i = 0; i < nr_cands; i++) {
				int scope_fd = openat(cpus_fd, cands[i],
						      O_RDONLY | O_DIRECTORY);

				if (scope_fd < 0)
					continue;
				ret = cb(scope_fd, pmu, ctx);
				close(scope_fd);
				break;
			}
		}
		free(owned_cpuid);
		close(cpus_fd);
		if (ret) {
			close(root_fd);
			return ret;
		}
	}

	/* 2. Uncore/system PMU identifier scope under <root>/sys/<pmu->id>/. */
	if (pmu && pmu->id && pmu->id[0]) {
		int sys_fd = openat(root_fd, "sys", O_RDONLY | O_DIRECTORY);

		if (sys_fd >= 0) {
			int scope_fd = openat(sys_fd, pmu->id, O_RDONLY | O_DIRECTORY);

			if (scope_fd >= 0) {
				ret = cb(scope_fd, pmu, ctx);
				close(scope_fd);
			}
			close(sys_fd);
			if (ret) {
				close(root_fd);
				return ret;
			}
		}
	}

	/* 3. Host-direct layout directly under <root>/. */
	ret = cb(root_fd, pmu, ctx);
	close(root_fd);
	return ret;
}

typedef int (*dir_pmu_cb)(int pmu_fd, const char *pmu_dir_name,
			  struct perf_pmu *pmu, void *ctx);

static bool seen_pmu_dir(const char *seen[], size_t nr_seen, const char *name)
{
	for (size_t i = 0; i < nr_seen; i++) {
		if (!strcmp(seen[i], name))
			return true;
	}
	return false;
}

static int dir_for_each_pmu_subdir(int scope_fd, struct perf_pmu *pmu,
				   dir_pmu_cb cb, void *ctx)
{
	const char *cands[4];
	char no_suffix[MAX_PMU_NAME_LEN];
	size_t nr_cands = 0;
	int ret = 0;

	if (pmu->name && pmu->name[0])
		cands[nr_cands++] = pmu->name;

	if (pmu->alias_name && pmu->alias_name[0] &&
	    !seen_pmu_dir(cands, nr_cands, pmu->alias_name))
		cands[nr_cands++] = pmu->alias_name;

	if (pmu->is_core && !seen_pmu_dir(cands, nr_cands, "default_core"))
		cands[nr_cands++] = "default_core";

	if (pmu->is_uncore && pmu->name) {
		size_t base_len = pmu_name_len_no_suffix(pmu->name);

		if (base_len > 0 && base_len < sizeof(no_suffix) &&
		    base_len != strlen(pmu->name)) {
			memcpy(no_suffix, pmu->name, base_len);
			no_suffix[base_len] = '\0';
			if (!seen_pmu_dir(cands, nr_cands, no_suffix))
				cands[nr_cands++] = no_suffix;
		}
	}

	for (size_t i = 0; i < nr_cands; i++) {
		int pmu_fd = openat(scope_fd, cands[i], O_RDONLY | O_DIRECTORY);

		if (pmu_fd < 0)
			continue;
		ret = cb(pmu_fd, cands[i], pmu, ctx);
		close(pmu_fd);
		if (ret)
			return ret;
	}

	if (pmu->is_uncore) {
		int dup_fd = dup(scope_fd);

		if (dup_fd >= 0) {
			struct io_dir dir;
			struct io_dirent64 *dent;

			io_dir__init(&dir, dup_fd);
			while ((dent = io_dir__readdir(&dir)) != NULL) {
				int pmu_fd;

				if (dent->d_name[0] == '.' ||
				    seen_pmu_dir(cands, nr_cands, dent->d_name) ||
				    !strcmp(dent->d_name, "cpus") ||
				    !strcmp(dent->d_name, "sys") ||
				    !strcmp(dent->d_name, "models") ||
				    !strcmp(dent->d_name, "metricgroups"))
					continue;
				if (!perf_pmu__name_wildcard_match(pmu, dent->d_name))
					continue;
				pmu_fd = openat(scope_fd, dent->d_name,
						O_RDONLY | O_DIRECTORY);
				if (pmu_fd < 0)
					continue;
				ret = cb(pmu_fd, dent->d_name, pmu, ctx);
				close(pmu_fd);
				if (ret)
					break;
			}
			close(dup_fd);
		}
	}

	return ret;
}

static int dir_scan_events_fd(int events_fd, const char *pmu_dir_name,
			      bool is_sysfs, struct perf_pmu *pmu)
{
	int dup_fd = dup(events_fd);
	struct io_dir dir;
	struct io_dirent64 *dent;
	int ret = 0;

	if (dup_fd < 0)
		return -errno;

	io_dir__init(&dir, dup_fd);
	while ((dent = io_dir__readdir(&dir)) != NULL) {
		size_t base_len = 0;
		enum pmu_event_file_kind kind;
		char decoded[NAME_MAX];
		struct perf_pmu_alias *alias;

		if (dent->d_name[0] == '.')
			continue;

		kind = pmu_event_file_kind(dent->d_name, &base_len);
		if (base_len == 0 ||
		    pmu_layer__decode_filename(dent->d_name, base_len,
					       decoded, sizeof(decoded)) != 0)
			continue;

		alias = pmu_layer_get_or_create_alias(pmu, decoded);
		if (!alias) {
			ret = -ENOMEM;
			break;
		}
		if (alias->resolved && active_sysfs_override_fd < 0)
			continue;

		ret = dir_apply_event_file(events_fd, dent->d_name, kind,
					   pmu_dir_name, is_sysfs, alias, NULL);
		if (ret)
			break;
	}
	close(dup_fd);
	return ret;
}

static int dir_scan_metrics_fd(int metrics_fd, const char *pmu_dir_name,
			       struct perf_pmu *pmu)
{
	int dup_fd = dup(metrics_fd);
	struct io_dir dir;
	struct io_dirent64 *dent;
	int ret = 0;

	if (dup_fd < 0)
		return -errno;

	io_dir__init(&dir, dup_fd);
	while ((dent = io_dir__readdir(&dir)) != NULL) {
		size_t base_len = 0;
		enum pmu_metric_file_kind kind;
		char decoded[NAME_MAX];
		struct perf_pmu_metric *metric;

		if (dent->d_name[0] == '.')
			continue;

		kind = pmu_metric_file_kind(dent->d_name, &base_len);
		if (base_len == 0 ||
		    pmu_layer__decode_filename(dent->d_name, base_len,
					       decoded, sizeof(decoded)) != 0)
			continue;

		metric = pmu_layer_get_or_create_metric(pmu, decoded);
		if (!metric) {
			ret = -ENOMEM;
			break;
		}

		ret = dir_apply_metric_file(metrics_fd, dent->d_name, kind,
					    pmu_dir_name, metric, NULL);
		if (ret)
			break;
	}
	close(dup_fd);
	return ret;
}

struct dir_find_event_ctx {
	const char *name;
	struct perf_pmu_alias *alias;
};

static int dir_probe_user_event_base(int events_fd, const char *enc_base,
				     const char *canon_name,
				     const char *pmu_dir_name,
				     struct perf_pmu_alias *alias,
				     bool *matched_out)
{
	static const struct {
		const char *suffix;
		enum pmu_event_file_kind kind;
	} probes[] = {
		{ "",			PMU_EVENT_FILE_BASE },
		{ ".legacy-terms",	PMU_EVENT_FILE_LEGACY_TERMS },
		{ ".unit",		PMU_EVENT_FILE_UNIT },
		{ ".scale",		PMU_EVENT_FILE_SCALE },
		{ ".scale-unit",	PMU_EVENT_FILE_SCALE_UNIT },
		{ ".per-pkg",		PMU_EVENT_FILE_PER_PKG },
		{ ".snapshot",		PMU_EVENT_FILE_SNAPSHOT },
		{ ".desc",		PMU_EVENT_FILE_DESC },
		{ ".long-desc",		PMU_EVENT_FILE_LONG_DESC },
		{ ".topic",		PMU_EVENT_FILE_TOPIC },
		{ ".compat",		PMU_EVENT_FILE_COMPAT },
		{ ".deprecated",	PMU_EVENT_FILE_DEPRECATED },
		{ ".retire-lat-mean",	PMU_EVENT_FILE_RETIRE_LAT_MEAN },
		{ ".retire-lat-min",	PMU_EVENT_FILE_RETIRE_LAT_MIN },
		{ ".retire-lat-max",	PMU_EVENT_FILE_RETIRE_LAT_MAX },
	};
	char filename[NAME_MAX + 32];
	bool was_empty = pmu_layer_alias_is_empty(alias);
	bool matched_any = false;

	for (size_t i = 0; i < ARRAY_SIZE(probes); i++) {
		bool matched = false;
		int ret;

		snprintf(filename, sizeof(filename), "%s%s", enc_base, probes[i].suffix);
		ret = dir_apply_event_file(events_fd, filename, probes[i].kind,
					   pmu_dir_name, /*is_sysfs=*/false,
					   alias, &matched);
		if (ret)
			return ret;
		if (matched)
			matched_any = true;
	}

	if (was_empty && matched_any && canon_name && strcmp(alias->name, canon_name) != 0) {
		char *dup_name = strdup(canon_name);

		if (!dup_name)
			return -ENOMEM;
		free(alias->name);
		alias->name = dup_name;
	}
	if (matched_out)
		*matched_out = matched_any;
	return 0;
}

static int user_dir_find_event_pmu_cb(int pmu_fd, const char *pmu_dir_name,
				      struct perf_pmu *pmu __maybe_unused,
				      void *vctx)
{
	struct dir_find_event_ctx *ctx = vctx;
	char lower[NAME_MAX], upper[NAME_MAX];
	char enc_exact[NAME_MAX], enc_lower[NAME_MAX], enc_upper[NAME_MAX];
	const char *enc_cands[3], *raw_cands[3];
	size_t nr_cands = 0, len = strlen(ctx->name);
	const char *pmu_label;
	int events_fd;

	if (len == 0 || len >= NAME_MAX || ctx->name[0] == '.' ||
	    pmu_event_file_kind(ctx->name, NULL) != PMU_EVENT_FILE_BASE)
		return 0;

	events_fd = openat(pmu_fd, "events", O_RDONLY | O_DIRECTORY);
	if (events_fd < 0)
		return 0;

	for (size_t i = 0; i < len; i++) {
		lower[i] = tolower((unsigned char)ctx->name[i]);
		upper[i] = toupper((unsigned char)ctx->name[i]);
	}
	lower[len] = '\0';
	upper[len] = '\0';

	if (pmu_layer__encode_filename(ctx->name, enc_exact, sizeof(enc_exact)) == 0) {
		enc_cands[nr_cands] = enc_exact;
		raw_cands[nr_cands++] = ctx->name;
	}
	if (strcmp(lower, ctx->name) != 0 &&
	    pmu_layer__encode_filename(lower, enc_lower, sizeof(enc_lower)) == 0) {
		enc_cands[nr_cands] = enc_lower;
		raw_cands[nr_cands++] = lower;
	}
	if (strcmp(upper, ctx->name) != 0 && strcmp(upper, lower) != 0 &&
	    pmu_layer__encode_filename(upper, enc_upper, sizeof(enc_upper)) == 0) {
		enc_cands[nr_cands] = enc_upper;
		raw_cands[nr_cands++] = upper;
	}

	pmu_label = !strcmp(pmu_dir_name, "default_core") ? NULL : pmu_dir_name;

	for (size_t i = 0; i < nr_cands; i++) {
		bool matched = false;
		int ret = dir_probe_user_event_base(events_fd, enc_cands[i], raw_cands[i],
						    pmu_label, ctx->alias, &matched);
		if (ret) {
			close(events_fd);
			return ret;
		}
		if (matched)
			break;
	}

	close(events_fd);
	return 0;
}

static int user_dir_find_event_scope_cb(int scope_fd, struct perf_pmu *pmu, void *vctx)
{
	return dir_for_each_pmu_subdir(scope_fd, pmu, user_dir_find_event_pmu_cb, vctx);
}

static int user_dir_find_event(const struct pmu_layer *layer,
			       struct perf_pmu *pmu, const char *name,
			       struct perf_pmu_alias *alias)
{
	struct dir_find_event_ctx ctx = {
		.name = name,
		.alias = alias,
	};
	int ret = dir_for_each_scope(layer, pmu, user_dir_find_event_scope_cb, &ctx);

	return ret < 0 ? ret : 0;
}

static int user_dir_for_each_event_pmu_cb(int pmu_fd, const char *pmu_dir_name,
					  struct perf_pmu *pmu, void *vctx __maybe_unused)
{
	const char *pmu_label;
	int events_fd, ret;

	events_fd = openat(pmu_fd, "events", O_RDONLY | O_DIRECTORY);
	if (events_fd < 0)
		return 0;

	pmu_label = !strcmp(pmu_dir_name, "default_core") ? NULL : pmu_dir_name;
	ret = dir_scan_events_fd(events_fd, pmu_label, /*is_sysfs=*/false, pmu);
	close(events_fd);
	return ret;
}

static int user_dir_for_each_event_scope_cb(int scope_fd, struct perf_pmu *pmu, void *vctx)
{
	return dir_for_each_pmu_subdir(scope_fd, pmu, user_dir_for_each_event_pmu_cb, vctx);
}

static int user_dir_for_each_event(const struct pmu_layer *layer,
				   struct perf_pmu *pmu)
{
	return dir_for_each_scope(layer, pmu, user_dir_for_each_event_scope_cb, NULL);
}

struct dir_find_metric_ctx {
	const char *name;
	struct perf_pmu_metric *metric;
};

static int user_dir_find_metric_pmu_cb(int pmu_fd, const char *pmu_dir_name,
				       struct perf_pmu *pmu __maybe_unused,
				       void *vctx)
{
	static const struct {
		const char *suffix;
		enum pmu_metric_file_kind kind;
	} probes[] = {
		{ "",			PMU_METRIC_FILE_BASE },
		{ ".scale-unit",	PMU_METRIC_FILE_SCALE_UNIT },
		{ ".desc",		PMU_METRIC_FILE_DESC },
		{ ".long-desc",		PMU_METRIC_FILE_LONG_DESC },
		{ ".group",		PMU_METRIC_FILE_GROUP },
		{ ".no-group",		PMU_METRIC_FILE_NO_GROUP },
		{ ".default-group",	PMU_METRIC_FILE_DEFAULT_GROUP },
		{ ".threshold",		PMU_METRIC_FILE_THRESHOLD },
		{ ".compat",		PMU_METRIC_FILE_COMPAT },
		{ ".aggr-mode",		PMU_METRIC_FILE_AGGR_MODE },
		{ ".constraint",	PMU_METRIC_FILE_CONSTRAINT },
		{ ".show-events",	PMU_METRIC_FILE_SHOW_EVENTS },
	};
	struct dir_find_metric_ctx *ctx = vctx;
	char enc_name[NAME_MAX];
	char filename[NAME_MAX + 32];
	int metrics_fd;

	if (!ctx->name[0] || ctx->name[0] == '.' ||
	    pmu_metric_file_kind(ctx->name, NULL) != PMU_METRIC_FILE_BASE ||
	    pmu_layer__encode_filename(ctx->name, enc_name, sizeof(enc_name)) != 0)
		return 0;

	metrics_fd = openat(pmu_fd, "metrics", O_RDONLY | O_DIRECTORY);
	if (metrics_fd < 0)
		return 0;

	for (size_t i = 0; i < ARRAY_SIZE(probes); i++) {
		int ret;

		snprintf(filename, sizeof(filename), "%s%s", enc_name, probes[i].suffix);
		ret = dir_apply_metric_file(metrics_fd, filename, probes[i].kind,
					    pmu_dir_name, ctx->metric, NULL);
		if (ret) {
			close(metrics_fd);
			return ret;
		}
	}

	close(metrics_fd);
	return 0;
}

static int user_dir_find_metric_scope_cb(int scope_fd, struct perf_pmu *pmu, void *vctx)
{
	return dir_for_each_pmu_subdir(scope_fd, pmu, user_dir_find_metric_pmu_cb, vctx);
}

static int user_dir_find_metric(const struct pmu_layer *layer,
				struct perf_pmu *pmu, const char *name,
				struct perf_pmu_metric *metric)
{
	struct dir_find_metric_ctx ctx = {
		.name = name,
		.metric = metric,
	};
	int ret = dir_for_each_scope(layer, pmu, user_dir_find_metric_scope_cb, &ctx);

	return ret < 0 ? ret : 0;
}

static int user_dir_for_each_metric_pmu_cb(int pmu_fd, const char *pmu_dir_name,
					   struct perf_pmu *pmu,
					   void *vctx __maybe_unused)
{
	int metrics_fd, ret;

	metrics_fd = openat(pmu_fd, "metrics", O_RDONLY | O_DIRECTORY);
	if (metrics_fd < 0)
		return 0;

	ret = dir_scan_metrics_fd(metrics_fd, pmu_dir_name, pmu);
	close(metrics_fd);
	return ret;
}

static int user_dir_for_each_metric_scope_cb(int scope_fd, struct perf_pmu *pmu, void *vctx)
{
	return dir_for_each_pmu_subdir(scope_fd, pmu, user_dir_for_each_metric_pmu_cb, vctx);
}

static int user_dir_for_each_metric(const struct pmu_layer *layer,
				    struct perf_pmu *pmu)
{
	return dir_for_each_scope(layer, pmu, user_dir_for_each_metric_scope_cb, NULL);
}

struct dir_metricgroup_ctx {
	const char *group;
	struct perf_pmu_metricgroup *mg;
};

static int dir_probe_metricgroups_fd(int mg_fd, const char *enc_group,
				     struct perf_pmu_metricgroup *mg)
{
	char filename[NAME_MAX + 16];
	char *val = NULL;

	snprintf(filename, sizeof(filename), "%s.desc", enc_group);
	if (dir_read_file_at(mg_fd, filename, &val) == 0) {
		mg->desc = val;
		return 1;
	}
	return 0;
}

static int user_dir_metricgroup_pmu_cb(int pmu_fd, const char *pmu_dir_name __maybe_unused,
				       struct perf_pmu *pmu __maybe_unused, void *vctx)
{
	struct dir_metricgroup_ctx *ctx = vctx;
	char enc_group[NAME_MAX];
	int mg_fd, ret = 0;

	if (pmu_layer__encode_filename(ctx->group, enc_group, sizeof(enc_group)) != 0)
		return 0;

	mg_fd = openat(pmu_fd, "metricgroups", O_RDONLY | O_DIRECTORY);
	if (mg_fd < 0)
		return 0;

	ret = dir_probe_metricgroups_fd(mg_fd, enc_group, ctx->mg);
	close(mg_fd);
	return ret;
}

static int user_dir_metricgroup_scope_cb(int scope_fd, struct perf_pmu *pmu, void *vctx)
{
	struct dir_metricgroup_ctx *ctx = vctx;
	char enc_group[NAME_MAX];
	int mg_fd, ret = 0;

	if (pmu_layer__encode_filename(ctx->group, enc_group, sizeof(enc_group)) != 0)
		return 0;

	mg_fd = openat(scope_fd, "metricgroups", O_RDONLY | O_DIRECTORY);
	if (mg_fd >= 0) {
		ret = dir_probe_metricgroups_fd(mg_fd, enc_group, ctx->mg);
		close(mg_fd);
		if (ret)
			return ret;
	}
	if (pmu)
		return dir_for_each_pmu_subdir(scope_fd, pmu,
					       user_dir_metricgroup_pmu_cb, vctx);
	return 0;
}

static int user_dir_load_metricgroup(const struct pmu_layer *layer,
				     struct perf_pmu *pmu,
				     const char *group,
				     struct perf_pmu_metricgroup *mg)
{
	struct dir_metricgroup_ctx ctx = {
		.group = group,
		.mg = mg,
	};
	int ret;

	if (mg->desc)
		return 0;

	ret = dir_for_each_scope(layer, pmu, user_dir_metricgroup_scope_cb, &ctx);
	return ret < 0 ? ret : 0;
}

static const struct pmu_layer_ops user_dir_layer_ops = {
	.find_event = user_dir_find_event,
	.for_each_event = user_dir_for_each_event,
	.find_metric = user_dir_find_metric,
	.for_each_metric = user_dir_for_each_metric,
	.load_metricgroup = user_dir_load_metricgroup,
};

static int sysfs_open_events_dir(struct perf_pmu *pmu)
{
	char path[PATH_MAX];
	size_t len;

	if (active_sysfs_override_fd >= 0) {
		scnprintf(path, sizeof(path), "%s/events", pmu->name);
		return openat(active_sysfs_override_fd, path, O_RDONLY | O_DIRECTORY);
	}

	if (pmu->sysfs_aliases_loaded)
		return -1;

	len = perf_pmu__event_source_devices_scnprintf(path, sizeof(path));
	if (!len)
		return -1;
	scnprintf(path + len, sizeof(path) - len, "%s/events", pmu->name);
	return open(path, O_RDONLY | O_DIRECTORY);
}

static int sysfs_apply_found_event(int fd, int dirfd,
				   const char *base_path,
				   const char *cand,
				   struct perf_pmu_alias *alias)
{
	static const struct {
		const char *suffix;
		enum pmu_event_file_kind kind;
	} sysfs_sidecars[] = {
		{ ".unit",	PMU_EVENT_FILE_UNIT },
		{ ".scale",	PMU_EVENT_FILE_SCALE },
		{ ".per-pkg",	PMU_EVENT_FILE_PER_PKG },
		{ ".snapshot",	PMU_EVENT_FILE_SNAPSHOT },
	};
	char filename[PATH_MAX];
	char *val = NULL;
	int ret;

	if (!alias->terms) {
		ret = dir_read_fd(fd, /*single_read=*/true, &val);
		if (ret == -EISDIR)
			return -EISDIR;
		if (ret == -ENOMEM)
			return -ENOMEM;
		if (ret)
			return 0;
	} else {
		struct stat st;

		if (fstat(fd, &st) < 0 || S_ISDIR(st.st_mode)) {
			close(fd);
			return -EISDIR;
		}
		close(fd);
	}

	pmu_layer_canon_alias_name(alias, cand);
	if (val)
		alias->terms = val;
	alias->from_sysfs = true;
	alias->info_loaded = true;

	for (size_t j = 0; j < ARRAY_SIZE(sysfs_sidecars); j++) {
		int n = snprintf(filename, sizeof(filename), "%s%s",
				 base_path, sysfs_sidecars[j].suffix);

		if (n < 0 || (size_t)n >= sizeof(filename))
			continue;
		ret = dir_apply_event_file(dirfd, filename,
					   sysfs_sidecars[j].kind, NULL,
					   /*is_sysfs=*/true, alias, NULL);
		if (ret)
			return ret;
	}
	return 0;
}

static int sysfs_layer_find_event(const struct pmu_layer *layer __maybe_unused,
				  struct perf_pmu *pmu, const char *name,
				  struct perf_pmu_alias *alias)
{
	char lower[NAME_MAX], upper[NAME_MAX];
	char dir_path[PATH_MAX], event_path[PATH_MAX];
	const char *cands[3];
	size_t nr_cands = 0, len = strlen(name), dir_len;

	if (active_sysfs_override_fd < 0 &&
	    (pmu->sysfs_aliases_loaded || pmu->eager_sysfs_loaded))
		return 0;

	if (len == 0 || len >= NAME_MAX || name[0] == '.' || strchr(name, '/') ||
	    pmu_event_file_kind(name, NULL) != PMU_EVENT_FILE_BASE)
		return 0;

	cands[nr_cands++] = name;
	for (size_t i = 0; i < len; i++) {
		lower[i] = tolower((unsigned char)name[i]);
		upper[i] = toupper((unsigned char)name[i]);
	}
	lower[len] = '\0';
	upper[len] = '\0';

	if (strcmp(lower, name) != 0)
		cands[nr_cands++] = lower;
	if (strcmp(upper, name) != 0 && strcmp(upper, lower) != 0)
		cands[nr_cands++] = upper;

	if (active_sysfs_override_fd >= 0) {
		int events_fd = sysfs_open_events_dir(pmu);
		int ret = 0;

		if (events_fd < 0)
			return 0;

		for (size_t i = 0; i < nr_cands; i++) {
			int fd = openat(events_fd, cands[i], O_RDONLY);

			if (fd < 0)
				continue;
			ret = sysfs_apply_found_event(fd, events_fd, cands[i],
						      cands[i], alias);
			if (ret == -EISDIR) {
				ret = 0;
				continue;
			}
			break;
		}

		close(events_fd);
		return ret;
	}

	dir_len = perf_pmu__event_source_devices_scnprintf(dir_path, sizeof(dir_path));
	if (!dir_len)
		return 0;
	scnprintf(dir_path + dir_len, sizeof(dir_path) - dir_len, "%s/events", pmu->name);

	for (size_t i = 0; i < nr_cands; i++) {
		int n = snprintf(event_path, sizeof(event_path), "%s/%s",
				 dir_path, cands[i]);
		int fd, ret;

		if (n < 0 || (size_t)n >= sizeof(event_path))
			continue;

		fd = open(event_path, O_RDONLY);
		if (fd < 0) {
			if ((errno == ENOENT || errno == ENOTDIR) &&
			    !pmu->sysfs_events_dir_checked) {
				pmu->sysfs_events_dir_checked = true;
				if (access(dir_path, F_OK) < 0) {
					if (errno == ENOENT || errno == ENOTDIR)
						pmu->sysfs_aliases_loaded = true;
					return 0;
				}
			}
			continue;
		}
		pmu->sysfs_events_dir_checked = true;
		ret = sysfs_apply_found_event(fd, AT_FDCWD, event_path,
					      cands[i], alias);
		if (ret == -EISDIR)
			continue;
		return ret;
	}

	return 0;
}

static int sysfs_layer_for_each_event(const struct pmu_layer *layer __maybe_unused,
				      struct perf_pmu *pmu)
{
	int events_fd, ret;

	if (pmu->eager_sysfs_loaded && active_sysfs_override_fd < 0)
		return 0;

	events_fd = sysfs_open_events_dir(pmu);
	if (events_fd < 0) {
		pmu->sysfs_aliases_loaded = true;
		return 0;
	}

	ret = dir_scan_events_fd(events_fd, NULL, /*is_sysfs=*/true, pmu);
	close(events_fd);
	if (!ret)
		pmu->sysfs_aliases_loaded = true;
	return ret;
}

static const struct pmu_layer_ops sysfs_layer_ops = {
	.find_event = sysfs_layer_find_event,
	.for_each_event = sysfs_layer_for_each_event,
};

static int pmu_layers_append(enum pmu_layer_kind kind,
			     const struct pmu_layer_ops *ops,
			     const char *root_path)
{
	struct pmu_layer *next;
	char *dup_path = NULL;

	if (root_path) {
		dup_path = strdup(root_path);
		if (!dup_path)
			return -ENOMEM;
	}

	next = realloc(pmu_layers, (nr_pmu_layers + 1) * sizeof(*pmu_layers));
	if (!next) {
		free(dup_path);
		return -ENOMEM;
	}
	pmu_layers = next;
	pmu_layers[nr_pmu_layers++] = (struct pmu_layer){
		.kind = kind,
		.ops = ops,
		.root_path = dup_path,
	};
	return 0;
}

void pmu_layers__exit(void)
{
	for (size_t i = 0; i < nr_pmu_layers; i++)
		zfree(&pmu_layers[i].root_path);
	zfree(&pmu_layers);
	nr_pmu_layers = 0;
	pmu_layers_initialized = false;
}

static int pmu_layers_add_user_dirs(const char *cfg)
{
	const char *p = cfg;

	if (!cfg || !cfg[0])
		return 0;

	while (*p) {
		const char *colon = strchr(p, ':');
		size_t seg_len = colon ? (size_t)(colon - p) : strlen(p);

		if (seg_len > 0 && seg_len < PATH_MAX) {
			char raw[PATH_MAX];
			char expanded[PATH_MAX];
			const char *use_path = raw;
			int ret;

			memcpy(raw, p, seg_len);
			raw[seg_len] = '\0';

			if (raw[0] == '~' && (raw[1] == '\0' || raw[1] == '/')) {
				const char *home = getenv("HOME");

				if (home && home[0]) {
					int n = snprintf(expanded, sizeof(expanded),
							 "%s%s", home, raw + 1);

					if (n < 0 || (size_t)n >= sizeof(expanded))
						return -ENAMETOOLONG;
					use_path = expanded;
				}
			}

			ret = pmu_layers_append(PMU_LAYER_USER_DIR,
						&user_dir_layer_ops, use_path);
			if (ret)
				return ret;
		}

		if (!colon)
			break;
		p = colon + 1;
	}
	return 0;
}

static int pmu_layers_ensure_init(void)
{
	const char *user_dirs;
	int ret;

	if (pmu_layers_initialized)
		return 0;

	user_dirs = perf_config_get("pmu-events.dir");
	ret = pmu_layers_add_user_dirs(user_dirs);
	if (ret)
		goto err;

	ret = pmu_layers_append(PMU_LAYER_BUILTIN_CPU, &builtin_cpu_layer_ops, NULL);
	if (ret)
		goto err;

	ret = pmu_layers_append(PMU_LAYER_SYSFS, &sysfs_layer_ops, NULL);
	if (ret)
		goto err;

	ret = pmu_layers_append(PMU_LAYER_BUILTIN_COMMON, &builtin_common_layer_ops, NULL);
	if (ret)
		goto err;

	pmu_layers_initialized = true;
	return 0;

err:
	pmu_layers__exit();
	return ret;
}

static void pmu_layer_finalize_aliases(struct perf_pmu *pmu, bool promote_legacy)
{
	struct hashmap_entry *cur, *tmp;
	size_t bkt;

	hashmap__for_each_entry_safe(pmu->aliases, cur, tmp, bkt) {
		struct perf_pmu_alias *alias = cur->pvalue;

		if (promote_legacy && !alias->terms && alias->legacy_terms) {
			alias->terms = alias->legacy_terms;
			alias->legacy_terms = NULL;
			alias->terms_from_legacy = true;
		}
		if (!alias->terms) {
			hashmap__delete(pmu->aliases, cur->pkey, NULL, NULL);
			perf_pmu_free_alias(alias);
		} else if (promote_legacy) {
			alias->resolved = true;
		}
	}
}

static void pmu_layer_prune_incomplete_metrics(struct perf_pmu *pmu)
{
	struct hashmap_entry *cur, *tmp;
	size_t bkt;

	hashmap__for_each_entry_safe(pmu->metrics, cur, tmp, bkt) {
		struct perf_pmu_metric *metric = cur->pvalue;

		if (!metric->metric_expr) {
			hashmap__delete(pmu->metrics, cur->pkey, NULL, NULL);
			perf_pmu_free_metric(metric);
		}
	}
}

struct perf_pmu_alias *pmu_layer__find_event(struct perf_pmu *pmu,
					     const char *name)
{
	struct perf_pmu_alias *alias = NULL, *old_alias = NULL;

	if (!pmu || !name || !name[0] || name[0] == '.' ||
	    pmu_event_file_kind(name, NULL) != PMU_EVENT_FILE_BASE)
		return NULL;

	if (hashmap__find(pmu->aliases, name, &alias))
		return alias->terms ? alias : NULL;

	if (pmu->aliases_loaded ||
	    (pmu->cpu_aliases_added && pmu->sysfs_aliases_loaded))
		return NULL;

	if (pmu_layers_ensure_init())
		return NULL;

	alias = pmu_layer_alloc_alias(name);
	if (!alias)
		return NULL;

	for (size_t i = 0; i < nr_pmu_layers; i++) {
		const struct pmu_layer *layer = &pmu_layers[i];

		if (!layer->ops->find_event)
			continue;
		if (layer->ops->find_event(layer, pmu, name, alias) < 0) {
			perf_pmu_free_alias(alias);
			return NULL;
		}
	}

	if (!alias->terms && alias->legacy_terms) {
		alias->terms = alias->legacy_terms;
		alias->legacy_terms = NULL;
		alias->terms_from_legacy = true;
	}

	if (!alias->terms) {
		perf_pmu_free_alias(alias);
		return NULL;
	}

	alias->resolved = true;
	if (hashmap__set(pmu->aliases, alias->name, alias,
			 /*old_key=*/NULL, &old_alias)) {
		perf_pmu_free_alias(alias);
		return NULL;
	}
	perf_pmu_free_alias(old_alias);
	return alias;
}

int pmu_layer__load_events_at(struct perf_pmu *pmu, int sysfs_fd)
{
	int ret;

	if (!pmu || pmu->aliases_loaded ||
	    (pmu->cpu_aliases_added && pmu->sysfs_aliases_loaded))
		return 0;

	ret = pmu_layers_ensure_init();
	if (ret)
		return ret;

	if (sysfs_fd >= 0)
		active_sysfs_override_fd = sysfs_fd;

	/*
	 * Any single-event entries cached before full enumeration remain in
	 * pmu->aliases; top-down iteration fills any missing events cleanly.
	 */
	for (size_t i = 0; i < nr_pmu_layers; i++) {
		const struct pmu_layer *layer = &pmu_layers[i];

		if (!layer->ops->for_each_event)
			continue;
		ret = layer->ops->for_each_event(layer, pmu);
		if (ret)
			break;
	}

	active_sysfs_override_fd = -1;
	if (ret) {
		pmu_layer_finalize_aliases(pmu, /*promote_legacy=*/false);
		return ret;
	}

	pmu_layer_finalize_aliases(pmu, /*promote_legacy=*/true);
	if (sysfs_fd >= 0)
		pmu->eager_sysfs_loaded = true;
	pmu->aliases_loaded = true;
	return 0;
}

int pmu_layer__load_events(struct perf_pmu *pmu)
{
	return pmu_layer__load_events_at(pmu, -1);
}

int pmu_layer__merge_event_table(struct perf_pmu *pmu,
				 const struct pmu_events_table *table)
{
	struct builtin_iter_event_ctx ctx = {
		.pmu = pmu,
		.is_common = false,
		.override_existing = true,
	};
	int ret;

	if (!pmu || !table)
		return 0;

	ret = pmu_events_table__for_each_event(table, pmu,
					       builtin_for_each_event_cb, &ctx);
	pmu_layer_finalize_aliases(pmu, /*promote_legacy=*/false);
	return ret;
}

int pmu_layer__merge_sys_events(struct perf_pmu *pmu)
{
	struct builtin_iter_event_ctx ctx = {
		.pmu = pmu,
		.is_common = false,
		.override_existing = true,
	};
	int ret;

	if (!pmu || !pmu->id)
		return 0;

	ret = pmu_for_each_sys_event(builtin_for_each_sys_event_cb, &ctx);
	pmu_layer_finalize_aliases(pmu, /*promote_legacy=*/false);
	return ret;
}

struct perf_pmu_metric *pmu_layer__find_metric(struct perf_pmu *pmu,
					       const char *name)
{
	struct perf_pmu_metric *metric = NULL, *old_metric = NULL;

	if (!pmu || !name || !name[0] || name[0] == '.' ||
	    pmu_metric_file_kind(name, NULL) != PMU_METRIC_FILE_BASE)
		return NULL;

	if (hashmap__find(pmu->metrics, name, &metric))
		return metric->metric_expr ? metric : NULL;

	if (pmu->metrics_loaded)
		return NULL;

	if (pmu_layers_ensure_init())
		return NULL;

	metric = pmu_layer_alloc_metric(name);
	if (!metric)
		return NULL;

	for (size_t i = 0; i < nr_pmu_layers; i++) {
		const struct pmu_layer *layer = &pmu_layers[i];

		if (!layer->ops->find_metric)
			continue;
		if (layer->ops->find_metric(layer, pmu, name, metric) < 0) {
			perf_pmu_free_metric(metric);
			return NULL;
		}
	}

	if (!metric->metric_expr) {
		perf_pmu_free_metric(metric);
		return NULL;
	}

	if (hashmap__set(pmu->metrics, metric->metric_name, metric,
			 /*old_key=*/NULL, &old_metric)) {
		perf_pmu_free_metric(metric);
		return NULL;
	}
	perf_pmu_free_metric(old_metric);
	return metric;
}

int pmu_layer__load_metrics(struct perf_pmu *pmu)
{
	int ret;

	if (!pmu || pmu->metrics_loaded)
		return 0;

	ret = pmu_layers_ensure_init();
	if (ret)
		return ret;

	for (size_t i = 0; i < nr_pmu_layers; i++) {
		const struct pmu_layer *layer = &pmu_layers[i];

		if (!layer->ops->for_each_metric)
			continue;
		ret = layer->ops->for_each_metric(layer, pmu);
		if (ret) {
			pmu_layer_prune_incomplete_metrics(pmu);
			return ret;
		}
	}

	pmu_layer_prune_incomplete_metrics(pmu);
	pmu->metrics_loaded = true;
	return 0;
}

const char *pmu_layer__describe_metricgroup(struct perf_pmu *pmu,
					    const char *group)
{
	struct perf_pmu_metricgroup *mg = NULL, *old_mg = NULL;

	if (!pmu || !group || !group[0] || group[0] == '.')
		return NULL;

	if (hashmap__find(pmu->metricgroups, group, &mg))
		return mg->desc;

	if (pmu_layers_ensure_init())
		return NULL;

	mg = zalloc(sizeof(*mg));
	if (!mg)
		return NULL;

	mg->name = strdup(group);
	if (!mg->name) {
		free(mg);
		return NULL;
	}

	for (size_t i = 0; i < nr_pmu_layers; i++) {
		const struct pmu_layer *layer = &pmu_layers[i];

		if (!layer->ops->load_metricgroup)
			continue;
		if (layer->ops->load_metricgroup(layer, pmu, group, mg) < 0) {
			perf_pmu_free_metricgroup(mg);
			return NULL;
		}
		if (mg->desc)
			break;
	}

	if (hashmap__set(pmu->metricgroups, mg->name, mg,
			 /*old_key=*/NULL, &old_mg)) {
		perf_pmu_free_metricgroup(mg);
		return NULL;
	}
	perf_pmu_free_metricgroup(old_mg);
	return mg->desc;
}

int pmu_layer__mkdir_p(const char *path)
{
	char tmp[PATH_MAX];
	size_t len;

	if (!path || !path[0])
		return -EINVAL;

	len = strlen(path);
	if (len >= sizeof(tmp))
		return -ENAMETOOLONG;

	memcpy(tmp, path, len + 1);
	while (len > 1 && tmp[len - 1] == '/')
		tmp[--len] = '\0';

	for (char *p = tmp + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
			return -errno;
		*p = '/';
	}
	if (mkdir(tmp, 0755) < 0) {
		struct stat st;

		if (errno != EEXIST || stat(tmp, &st) < 0 || !S_ISDIR(st.st_mode))
			return -errno;
	}
	return 0;
}

static int export_write_str_at(int dirfd, const char *filename, const char *content)
{
	size_t len = strlen(content);
	size_t off = 0;
	int fd;

	fd = openat(dirfd, filename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -errno;

	while (off < len) {
		ssize_t n = write(fd, content + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -errno;
		}
		off += (size_t)n;
	}
	for (;;) {
		ssize_t n = write(fd, "\n", 1);

		if (n < 0 && errno == EINTR)
			continue;
		if (n != 1) {
			int err = errno ? -errno : -EIO;

			close(fd);
			return err;
		}
		break;
	}
	close(fd);
	return 0;
}

static int export_write_sidecar(int dirfd, const char *enc_base,
				const char *suffix, const char *content)
{
	char filename[NAME_MAX + 32];
	int n;

	if (!content)
		return 0;

	n = snprintf(filename, sizeof(filename), "%s%s", enc_base, suffix);
	if (n < 0 || (size_t)n >= sizeof(filename))
		return -ENAMETOOLONG;

	return export_write_str_at(dirfd, filename, content);
}

static struct perf_pmu_alias *export_lookup_cached_alias(struct perf_pmu *pmu,
							 const char *name)
{
	struct perf_pmu_alias *alias = NULL;

	if (!pmu || !name || !pmu->aliases)
		return NULL;
	if (hashmap__find(pmu->aliases, name, &alias))
		return alias->terms ? alias : NULL;
	return NULL;
}

static struct perf_pmu_alias *export_find_alias(struct perf_pmu *pmu,
						const char *event_name)
{
	struct perf_pmu_alias *alias;
	const char *slash, *end, *comma;
	char buf[NAME_MAX];
	size_t len;

	alias = export_lookup_cached_alias(pmu, event_name);
	if (alias)
		return alias;

	slash = strchr(event_name, '/');
	if (!slash)
		return NULL;
	slash++;
	end = strrchr(slash, '/');
	if (!end || end <= slash)
		return NULL;

	len = (size_t)(end - slash);
	if (len < sizeof(buf)) {
		memcpy(buf, slash, len);
		buf[len] = '\0';
		alias = export_lookup_cached_alias(pmu, buf);
		if (alias)
			return alias;
	}

	comma = memchr(slash, ',', len);
	if (comma && comma > slash) {
		len = (size_t)(comma - slash);
		if (len < sizeof(buf)) {
			memcpy(buf, slash, len);
			buf[len] = '\0';
			alias = export_lookup_cached_alias(pmu, buf);
			if (alias)
				return alias;
		}
	}
	return NULL;
}

static struct perf_pmu_alias *export_find_pmu_and_alias(const char *pmu_name,
							const char *event_name,
							struct perf_pmu **out_pmu)
{
	struct perf_pmu *pmu = perf_pmus__find(pmu_name);
	struct perf_pmu *fallback_pmu = NULL;
	struct perf_pmu_alias *fallback_alias = NULL;
	struct perf_pmu_alias *alias;

	if (pmu) {
		enum pmu_kind kind = perf_pmu__kind(pmu);

		if (kind != PERF_PMU_KIND_DRM && kind != PERF_PMU_KIND_HWMON) {
			alias = export_find_alias(pmu, event_name);
			if (alias && alias->name && alias->terms) {
				const char *alias_pmu =
					(alias->pmu_name && alias->pmu_name[0])
					? alias->pmu_name : pmu->name;

				if (!strcmp(alias_pmu, pmu_name)) {
					*out_pmu = pmu;
					return alias;
				}
				fallback_pmu = pmu;
				fallback_alias = alias;
			}
		}
		pmu = NULL;
	}

	while ((pmu = perf_pmus__scan(pmu)) != NULL) {
		enum pmu_kind kind = perf_pmu__kind(pmu);
		const char *alias_pmu;

		if (kind == PERF_PMU_KIND_DRM || kind == PERF_PMU_KIND_HWMON)
			continue;
		if (!perf_pmu__name_wildcard_match(pmu, pmu_name) &&
		    !perf_pmu__wildcard_match(pmu, pmu_name))
			continue;
		alias = export_find_alias(pmu, event_name);
		if (!alias || !alias->name || !alias->terms)
			continue;
		alias_pmu = (alias->pmu_name && alias->pmu_name[0])
			? alias->pmu_name : pmu->name;
		if (!strcmp(alias_pmu, pmu_name)) {
			*out_pmu = pmu;
			return alias;
		}
		if (!fallback_alias) {
			fallback_pmu = pmu;
			fallback_alias = alias;
		}
	}
	if (fallback_alias) {
		*out_pmu = fallback_pmu;
		return fallback_alias;
	}
	return NULL;
}

static int export_write_alias_files(int events_fd, const char *enc_name,
				    const struct perf_pmu_alias *alias)
{
	char num_buf[64];
	int ret;

	if (!strncmp(alias->terms, "legacy-hardware-config=", 23) ||
	    !strncmp(alias->terms, "legacy-cache-config=", 20)) {
		ret = export_write_sidecar(events_fd, enc_name, ".legacy-terms",
					   alias->terms);
	} else {
		ret = export_write_sidecar(events_fd, enc_name, "", alias->terms);
		if (!ret && alias->legacy_terms && alias->legacy_terms[0])
			ret = export_write_sidecar(events_fd, enc_name,
						   ".legacy-terms",
						   alias->legacy_terms);
	}
	if (!ret && alias->unit[0] != '\0')
		ret = export_write_sidecar(events_fd, enc_name, ".unit", alias->unit);
	if (!ret && (alias->has_scale || alias->scale != 1.0)) {
		snprintf(num_buf, sizeof(num_buf), "%.17g", alias->scale);
		ret = export_write_sidecar(events_fd, enc_name, ".scale", num_buf);
	}
	if (!ret && (alias->has_per_pkg || alias->per_pkg))
		ret = export_write_sidecar(events_fd, enc_name, ".per-pkg",
					   alias->per_pkg ? "1" : "0");
	if (!ret && (alias->has_snapshot || alias->snapshot))
		ret = export_write_sidecar(events_fd, enc_name, ".snapshot",
					   alias->snapshot ? "1" : "0");
	if (!ret && (alias->has_deprecated || alias->deprecated))
		ret = export_write_sidecar(events_fd, enc_name, ".deprecated",
					   alias->deprecated ? "1" : "0");
	if (!ret && alias->desc && alias->desc[0])
		ret = export_write_sidecar(events_fd, enc_name, ".desc", alias->desc);
	if (!ret && alias->long_desc && alias->long_desc[0])
		ret = export_write_sidecar(events_fd, enc_name, ".long-desc",
					   alias->long_desc);
	if (!ret && alias->topic && alias->topic[0])
		ret = export_write_sidecar(events_fd, enc_name, ".topic", alias->topic);
	if (!ret && alias->compat && alias->compat[0])
		ret = export_write_sidecar(events_fd, enc_name, ".compat", alias->compat);
	if (!ret && alias->has_retire_lat_mean) {
		snprintf(num_buf, sizeof(num_buf), "%.17g",
			 alias->retirement_latency_mean);
		ret = export_write_sidecar(events_fd, enc_name, ".retire-lat-mean",
					   num_buf);
	}
	if (!ret && alias->has_retire_lat_min) {
		snprintf(num_buf, sizeof(num_buf), "%.17g",
			 alias->retirement_latency_min);
		ret = export_write_sidecar(events_fd, enc_name, ".retire-lat-min",
					   num_buf);
	}
	if (!ret && alias->has_retire_lat_max) {
		snprintf(num_buf, sizeof(num_buf), "%.17g",
			 alias->retirement_latency_max);
		ret = export_write_sidecar(events_fd, enc_name, ".retire-lat-max",
					   num_buf);
	}
	return ret;
}

int pmu_layer__export_event(const char *root_dir, const char *pmu_name,
			    const char *event_name)
{
	struct perf_pmu *pmu = NULL;
	struct perf_pmu_alias *alias;
	const char *target_pmu;
	char dir_path[PATH_MAX];
	char enc_name[NAME_MAX];
	int events_fd, n, ret;

	alias = export_find_pmu_and_alias(pmu_name, event_name, &pmu);
	if (!alias)
		return 0;

	if (pmu_layer__encode_filename(alias->name, enc_name, sizeof(enc_name)) != 0)
		return 0;

	target_pmu = (alias->pmu_name && alias->pmu_name[0]) ? alias->pmu_name : pmu->name;
	n = snprintf(dir_path, sizeof(dir_path), "%s/%s/events", root_dir, target_pmu);
	if (n < 0 || (size_t)n >= sizeof(dir_path))
		return -ENAMETOOLONG;

	ret = pmu_layer__mkdir_p(dir_path);
	if (ret < 0)
		return ret;

	events_fd = open(dir_path, O_RDONLY | O_DIRECTORY);
	if (events_fd < 0)
		return -errno;

	ret = export_write_alias_files(events_fd, enc_name, alias);
	close(events_fd);
	return ret;
}

static const char *export_aggr_mode_str(enum aggr_mode_class mode)
{
	switch (mode) {
	case PerChip:
		return "PerChip";
	case PerCore:
		return "PerCore";
	default:
		return NULL;
	}
}

static const char *export_constraint_str(enum metric_event_groups grouping)
{
	switch (grouping) {
	case MetricNoGroupEvents:
		return "NO_GROUP_EVENTS";
	case MetricNoGroupEventsNmi:
		return "NO_GROUP_EVENTS_NMI";
	case MetricNoGroupEventsSmt:
		return "NO_GROUP_EVENTS_SMT";
	case MetricNoGroupEventsThresholdAndNmi:
		return "NO_THRESHOLD_AND_NMI";
	case MetricGroupEvents:
	default:
		return NULL;
	}
}

static const struct perf_pmu_metric *
export_find_pmu_metric(const char *eff_pmu, const char *name,
		       const char *expr, const char *threshold)
{
	struct perf_pmu *pmu = NULL;
	const struct perf_pmu_metric *fallback = NULL;

	while ((pmu = perf_pmus__scan_for_metrics(pmu)) != NULL) {
		const struct perf_pmu_metric *m;
		const char *m_pmu;

		if (pmu->type == PERF_TYPE_TRACEPOINT)
			continue;

		m = pmu_layer__find_metric(pmu, name);
		if (!m)
			continue;

		m_pmu = (m->pmu && m->pmu[0]) ? m->pmu : "default_core";
		if (strcmp(m_pmu, eff_pmu) != 0)
			continue;

		if (!strcmp(m->metric_expr ?: "", expr ?: "") &&
		    !strcmp(m->metric_threshold ?: "", threshold ?: ""))
			return m;

		if (!fallback)
			fallback = m;
	}
	return fallback;
}

int pmu_layer__export_metricgroup(const char *root_dir, const char *group,
				  const char *desc)
{
	char dir_path[PATH_MAX];
	char enc_name[NAME_MAX];
	int fd, n, ret;

	if (!desc || !desc[0] ||
	    pmu_layer__encode_filename(group, enc_name, sizeof(enc_name)) != 0)
		return 0;

	n = snprintf(dir_path, sizeof(dir_path), "%s/metricgroups", root_dir);
	if (n < 0 || (size_t)n >= sizeof(dir_path))
		return -ENAMETOOLONG;

	ret = pmu_layer__mkdir_p(dir_path);
	if (ret < 0)
		return ret;

	fd = open(dir_path, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return -errno;

	ret = export_write_sidecar(fd, enc_name, ".desc", desc);
	close(fd);
	return ret;
}

static int export_write_pm_files(int fd, const char *enc_name,
				 const struct pmu_metric *pm,
				 bool has_aggr, bool has_grouping,
				 bool has_show, bool show_val)
{
	int ret = export_write_sidecar(fd, enc_name, "", pm->metric_expr);

	if (!ret && pm->unit && pm->unit[0])
		ret = export_write_sidecar(fd, enc_name, ".scale-unit", pm->unit);
	if (!ret && pm->desc && pm->desc[0])
		ret = export_write_sidecar(fd, enc_name, ".desc", pm->desc);
	if (!ret && pm->long_desc && pm->long_desc[0])
		ret = export_write_sidecar(fd, enc_name, ".long-desc", pm->long_desc);
	if (!ret && pm->metric_group && pm->metric_group[0])
		ret = export_write_sidecar(fd, enc_name, ".group", pm->metric_group);
	if (!ret && pm->metricgroup_no_group && pm->metricgroup_no_group[0])
		ret = export_write_sidecar(fd, enc_name, ".no-group",
					   pm->metricgroup_no_group);
	if (!ret && pm->default_metricgroup_name && pm->default_metricgroup_name[0])
		ret = export_write_sidecar(fd, enc_name, ".default-group",
					   pm->default_metricgroup_name);
	if (!ret && pm->metric_threshold && pm->metric_threshold[0])
		ret = export_write_sidecar(fd, enc_name, ".threshold",
					   pm->metric_threshold);
	if (!ret && pm->compat && pm->compat[0])
		ret = export_write_sidecar(fd, enc_name, ".compat", pm->compat);
	if (!ret && has_aggr) {
		const char *aggr = export_aggr_mode_str(pm->aggr_mode);

		if (aggr)
			ret = export_write_sidecar(fd, enc_name, ".aggr-mode", aggr);
	}
	if (!ret && has_grouping) {
		const char *cstr = export_constraint_str(pm->event_grouping);

		if (cstr)
			ret = export_write_sidecar(fd, enc_name, ".constraint", cstr);
	}
	if (!ret && has_show)
		ret = export_write_sidecar(fd, enc_name, ".show-events",
					   show_val ? "1" : "0");
	return ret;
}

int pmu_layer__export_metric(const char *root_dir, const char *eff_pmu,
			     const char *group, const char *name,
			     const char *desc, const char *long_desc,
			     const char *expr, const char *threshold,
			     const char *unit)
{
	const struct perf_pmu_metric *m;
	struct pmu_metric pm = {};
	char dir_path[PATH_MAX];
	char enc_name[NAME_MAX];
	int fd, n, ret;

	if (pmu_layer__encode_filename(name, enc_name, sizeof(enc_name)) != 0)
		return 0;

	m = export_find_pmu_metric(eff_pmu, name, expr, threshold);

	n = snprintf(dir_path, sizeof(dir_path), "%s/%s/metrics", root_dir, eff_pmu);
	if (n < 0 || (size_t)n >= sizeof(dir_path))
		return -ENAMETOOLONG;

	ret = pmu_layer__mkdir_p(dir_path);
	if (ret < 0)
		return ret;

	fd = open(dir_path, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return -errno;

	if (m) {
		perf_pmu_metric__to_pmu_metric(m, &pm);
		if (!pm.metric_expr)
			pm.metric_expr = expr;
		ret = export_write_pm_files(fd, enc_name, &pm,
					    m->has_aggr_mode,
					    m->has_event_grouping,
					    m->has_default_show_events,
					    m->default_show_events);
	} else {
		pm.metric_expr = expr;
		pm.unit = unit;
		pm.desc = desc;
		pm.long_desc = long_desc;
		pm.metric_group = group;
		pm.metric_threshold = threshold;
		ret = export_write_pm_files(fd, enc_name, &pm,
					    false, false, false, false);
	}

	close(fd);
	return ret;
}

struct export_str_vec {
	char **items;
	size_t nr;
	size_t cap;
};

static void export_str_vec__clear(struct export_str_vec *v)
{
	for (size_t i = 0; i < v->nr; i++)
		free(v->items[i]);
	zfree(&v->items);
	v->nr = 0;
	v->cap = 0;
}

static bool export_str_vec__contains(const struct export_str_vec *v, const char *s)
{
	for (size_t i = 0; i < v->nr; i++) {
		if (!strcmp(v->items[i], s))
			return true;
	}
	return false;
}

static int export_str_vec__add(struct export_str_vec *v, const char *s)
{
	char *dup_s;

	if (v->nr == v->cap) {
		size_t new_cap = v->cap ? v->cap * 2 : 16;
		char **new_items = realloc(v->items, new_cap * sizeof(*new_items));

		if (!new_items)
			return -ENOMEM;
		v->items = new_items;
		v->cap = new_cap;
	}
	dup_s = strdup(s);
	if (!dup_s)
		return -ENOMEM;
	v->items[v->nr++] = dup_s;
	return 0;
}

static int export_str_vec__add_concat3(struct export_str_vec *v,
				       const char *p1, size_t l1,
				       const char *p2, size_t l2,
				       const char *p3, size_t l3)
{
	char buf[256];

	if (l1 + l2 + l3 >= sizeof(buf))
		return 0;
	memcpy(buf, p1, l1);
	memcpy(buf + l1, p2, l2);
	memcpy(buf + l1 + l2, p3, l3);
	buf[l1 + l2 + l3] = '\0';
	return export_str_vec__add(v, buf);
}

static int expand_regex_fragment(const char *pat, struct export_str_vec *out);

static int expand_alt_slice(const char *prefix, size_t plen,
			    const char *slice, size_t slen,
			    const struct export_str_vec *suf_vec,
			    struct export_str_vec *out)
{
	struct export_str_vec alt_vec = {};
	char alt_buf[256];
	int ret;

	if (slen >= sizeof(alt_buf))
		return 0;
	memcpy(alt_buf, slice, slen);
	alt_buf[slen] = '\0';

	ret = expand_regex_fragment(alt_buf, &alt_vec);
	for (size_t a = 0; !ret && a < alt_vec.nr; a++) {
		const char *as = alt_vec.items[a];
		size_t al = strlen(as);

		for (size_t s = 0; !ret && s < suf_vec->nr; s++) {
			const char *ss = suf_vec->items[s];

			ret = export_str_vec__add_concat3(out, prefix, plen,
							  as, al,
							  ss, strlen(ss));
		}
	}
	export_str_vec__clear(&alt_vec);
	return ret;
}

static int expand_paren_group(const char *pat, size_t idx, size_t close_idx,
			      struct export_str_vec *out)
{
	struct export_str_vec suf_vec = {};
	size_t start = idx + 1, depth = 0;
	int ret;

	ret = expand_regex_fragment(pat + close_idx + 1, &suf_vec);
	if (ret)
		goto out;

	for (size_t j = idx + 1; j <= close_idx; j++) {
		if (j < close_idx && pat[j] == '(') {
			depth++;
		} else if (j < close_idx && pat[j] == ')') {
			depth--;
		} else if (j == close_idx || (pat[j] == '|' && depth == 0)) {
			ret = expand_alt_slice(pat, idx, pat + start, j - start,
					       &suf_vec, out);
			if (ret)
				goto out;
			start = j + 1;
		}
	}

out:
	export_str_vec__clear(&suf_vec);
	return ret;
}

static int expand_bracket_group(const char *pat, size_t idx,
				const char *close_p, struct export_str_vec *out)
{
	struct export_str_vec suf_vec = {};
	const char *p = pat + idx + 1;
	int ret;

	ret = expand_regex_fragment(close_p + 1, &suf_vec);
	if (ret)
		goto out;

	while (p < close_p) {
		unsigned int c_lo, c_hi;

		if (p + 2 < close_p && p[1] == '-' &&
		    (unsigned char)p[0] <= (unsigned char)p[2]) {
			c_lo = (unsigned char)p[0];
			c_hi = (unsigned char)p[2];
			p += 3;
		} else {
			c_lo = (unsigned char)p[0];
			c_hi = c_lo;
			p += 1;
		}
		for (unsigned int ch = c_lo; ch <= c_hi; ch++) {
			char one = (char)ch;

			for (size_t s = 0; s < suf_vec.nr; s++) {
				const char *ss = suf_vec.items[s];

				ret = export_str_vec__add_concat3(out, pat, idx,
								  &one, 1,
								  ss, strlen(ss));
				if (ret)
					goto out;
			}
		}
	}

out:
	export_str_vec__clear(&suf_vec);
	return ret;
}

static int expand_regex_fragment(const char *pat, struct export_str_vec *out)
{
	for (size_t idx = 0; pat[idx]; idx++) {
		if (pat[idx] == '(') {
			size_t depth = 0;

			for (size_t j = idx; pat[j]; j++) {
				if (pat[j] == '(') {
					depth++;
				} else if (pat[j] == ')') {
					depth--;
					if (depth == 0)
						return expand_paren_group(pat, idx,
									  j, out);
				}
			}
		} else if (pat[idx] == '[') {
			const char *close_p = strchr(pat + idx + 1, ']');

			if (close_p)
				return expand_bracket_group(pat, idx, close_p, out);
		}
	}
	return export_str_vec__add(out, pat);
}

static bool replace_substr_all(const char *src, const char *needle,
			       const char *repl, char *dst, size_t dst_size)
{
	size_t nlen = strlen(needle), rlen = strlen(repl), out_pos = 0;
	const char *p = src;

	while (*p) {
		const char *hit = strstr(p, needle);

		if (!hit) {
			size_t tail = strlen(p);

			if (out_pos + tail >= dst_size)
				return false;
			memcpy(dst + out_pos, p, tail + 1);
			return true;
		}
		if (out_pos + (size_t)(hit - p) + rlen >= dst_size)
			return false;
		memcpy(dst + out_pos, p, (size_t)(hit - p));
		out_pos += (size_t)(hit - p);
		memcpy(dst + out_pos, repl, rlen);
		out_pos += rlen;
		p = hit + nlen;
	}
	if (out_pos >= dst_size)
		return false;
	dst[out_pos] = '\0';
	return true;
}

static int expand_cpuid_pattern(const char *arch, const char *pattern,
				struct export_str_vec *out)
{
	struct export_str_vec tmp = {};
	char work[256], pat_buf[256];
	int ret = 0;

	if (!arch || !pattern || !pattern[0])
		return 0;

	if (!strcmp(arch, "s390")) {
		size_t flen = 0;

		if (strncmp(pattern, "^IBM.", 5) != 0)
			return 0;
		while (pattern[5 + flen] && pattern[5 + flen] != '.' &&
		       pattern[5 + flen] != '*')
			flen++;
		if (flen == 0 || flen >= sizeof(work))
			return 0;
		memcpy(work, pattern + 5, flen);
		work[flen] = '\0';
		ret = expand_regex_fragment(work, &tmp);
		for (size_t i = 0; !ret && i < tmp.nr; i++) {
			if (!strchr(tmp.items[i], '/'))
				ret = export_str_vec__add_concat3(
					out, "IBM,", 4,
					tmp.items[i], strlen(tmp.items[i]),
					"", 0);
		}
		export_str_vec__clear(&tmp);
		return ret;
	}

	if (!strcmp(arch, "powerpc")) {
		if (!replace_substr_all(pattern, "[[:xdigit:]]{4}", "0000",
					pat_buf, sizeof(pat_buf)))
			return 0;
		ret = expand_regex_fragment(pat_buf, &tmp);
	} else {
		const char *xdigit_cls = !strcmp(arch, "x86") ? "[0-9A-F]" : "[0-9a-f]";
		const char *opt_xdigit = !strcmp(arch, "x86") ? "([0-9A-F]|)" : "([0-9a-f]|)";
		size_t plen = strlen(pattern);

		if (plen >= sizeof(work))
			return 0;
		memcpy(work, pattern, plen + 1);

		if (plen >= 14 && !strcmp(work + plen - 14, "-[[:xdigit:]]+")) {
			work[plen - 14] = '\0';
		} else if (plen >= 16 && !strcmp(work + plen - 16, "-0x[[:xdigit:]]+")) {
			work[plen - 16] = '\0';
		} else if (plen >= 13 && !strcmp(work + plen - 13, "[[:xdigit:]]+")) {
			if (plen - 13 + strlen(opt_xdigit) >= sizeof(work))
				return 0;
			strcpy(work + plen - 13, opt_xdigit);
		}

		if (!replace_substr_all(work, "[[:xdigit:]]", xdigit_cls,
					pat_buf, sizeof(pat_buf)))
			return 0;
		ret = expand_regex_fragment(pat_buf, &tmp);
	}

	for (size_t i = 0; !ret && i < tmp.nr; i++) {
		if (!strchr(tmp.items[i], '/'))
			ret = export_str_vec__add(out, tmp.items[i]);
	}
	export_str_vec__clear(&tmp);
	return ret;
}

static bool is_literal_compat(const char *compat)
{
	if (!compat || !compat[0] || strchr(compat, '/'))
		return false;
	return strpbrk(compat, "*+?[]()|^$\\") == NULL;
}

static bool is_known_core_pmu_glob(const char *glob)
{
	return !strcmp(glob, "cpu") || !strcmp(glob, "cpum_cf") ||
	       !strcmp(glob, "default_core") || !strncmp(glob, "armv8_pmuv3", 11);
}

static bool export_cpuid_pmu_matches(const char *eff_pmu, const char *pmu_glob)
{
	if (!pmu_glob)
		return true;
	if (strglobmatch(eff_pmu, pmu_glob))
		return true;
	if (!strcmp(eff_pmu, "default_core") && is_known_core_pmu_glob(pmu_glob))
		return true;
	return false;
}

static int ensure_rel_symlink(const char *root_dir, const char *subdir,
			      const char *link_name, const char *arch,
			      const char *model)
{
	char target_dir[PATH_MAX], sub_path[PATH_MAX], link_path[PATH_MAX];
	char rel_target[PATH_MAX];
	struct stat st;
	int n, ret;

	if (!link_name || !link_name[0] || strchr(link_name, '/'))
		return 0;

	n = snprintf(target_dir, sizeof(target_dir), "%s/models/%s/%s",
		     root_dir, arch, model);
	if (n < 0 || (size_t)n >= sizeof(target_dir))
		return -ENAMETOOLONG;
	if (stat(target_dir, &st) < 0 || !S_ISDIR(st.st_mode))
		return 0;

	n = snprintf(sub_path, sizeof(sub_path), "%s/%s", root_dir, subdir);
	if (n < 0 || (size_t)n >= sizeof(sub_path))
		return -ENAMETOOLONG;

	n = snprintf(link_path, sizeof(link_path), "%s/%s", sub_path, link_name);
	if (n < 0 || (size_t)n >= sizeof(link_path))
		return -ENAMETOOLONG;
	if (lstat(link_path, &st) == 0)
		return 0;

	ret = pmu_layer__mkdir_p(sub_path);
	if (ret < 0)
		return ret;

	n = snprintf(rel_target, sizeof(rel_target), "../models/%s/%s", arch, model);
	if (n < 0 || (size_t)n >= sizeof(rel_target))
		return -ENAMETOOLONG;

	if (symlink(rel_target, link_path) < 0 && errno != EEXIST)
		return -errno;
	return 0;
}

static int export_builtin_pe_to_dir(const char *target_root,
				    const struct pmu_event *pe)
{
	const char *eff_pmu = (pe->pmu && pe->pmu[0]) ? pe->pmu : "default_core";
	struct perf_pmu_alias *alias;
	char dir_path[PATH_MAX];
	char enc_name[NAME_MAX];
	int fd, n, ret;

	if (!pe->name || !pe->event)
		return 0;
	if (pmu_layer__encode_filename(pe->name, enc_name, sizeof(enc_name)) != 0)
		return 0;

	alias = pmu_layer_alloc_alias(pe->name);
	if (!alias)
		return -ENOMEM;

	ret = pmu_layer_merge_pe(alias, pe, /*is_common=*/false);
	if (ret) {
		perf_pmu_free_alias(alias);
		return ret;
	}

	n = snprintf(dir_path, sizeof(dir_path), "%s/%s/events", target_root, eff_pmu);
	if (n < 0 || (size_t)n >= sizeof(dir_path)) {
		perf_pmu_free_alias(alias);
		return -ENAMETOOLONG;
	}

	ret = pmu_layer__mkdir_p(dir_path);
	if (ret == 0) {
		fd = open(dir_path, O_RDONLY | O_DIRECTORY);
		if (fd < 0) {
			ret = -errno;
		} else {
			ret = export_write_alias_files(fd, enc_name, alias);
			close(fd);
		}
	}
	perf_pmu_free_alias(alias);
	return ret;
}

static int export_builtin_pm_to_dir(const char *target_root,
				    const struct pmu_metric *pm)
{
	const char *eff_pmu = (pm->pmu && pm->pmu[0]) ? pm->pmu : "default_core";
	char dir_path[PATH_MAX];
	char enc_name[NAME_MAX];
	int fd, n, ret;

	if (!pm->metric_name || !pm->metric_expr)
		return 0;
	if (pmu_layer__encode_filename(pm->metric_name, enc_name, sizeof(enc_name)) != 0)
		return 0;

	n = snprintf(dir_path, sizeof(dir_path), "%s/%s/metrics", target_root, eff_pmu);
	if (n < 0 || (size_t)n >= sizeof(dir_path))
		return -ENAMETOOLONG;

	ret = pmu_layer__mkdir_p(dir_path);
	if (ret < 0)
		return ret;

	fd = open(dir_path, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return -errno;

	ret = export_write_pm_files(fd, enc_name, pm, true, true,
				    pm->default_show_events, true);
	close(fd);
	return ret;
}

struct export_compat_entry {
	char *compat;
	const char *arch;
	const char *model;
	bool ambiguous;
};

struct export_table_walk_ctx {
	const char *root_dir;
	const char *target_root;
	const char *arch;
	const char *model;
	const struct pmu_layer_export_opts *opts;
	bool is_sys;
	struct export_compat_entry **compats;
	size_t *nr_compats;
	size_t *cap_compats;
};

static int record_sys_compat(struct export_table_walk_ctx *ctx, const char *compat)
{
	struct export_compat_entry *arr;

	if (!ctx->is_sys || !is_literal_compat(compat))
		return 0;

	arr = *ctx->compats;
	for (size_t i = 0; i < *ctx->nr_compats; i++) {
		if (!strcmp(arr[i].compat, compat)) {
			if (strcmp(arr[i].arch, ctx->arch) != 0 ||
			    strcmp(arr[i].model, ctx->model) != 0)
				arr[i].ambiguous = true;
			return 0;
		}
	}
	if (*ctx->nr_compats == *ctx->cap_compats) {
		size_t new_cap = *ctx->cap_compats ? *ctx->cap_compats * 2 : 16;
		struct export_compat_entry *new_arr =
			realloc(arr, new_cap * sizeof(*new_arr));

		if (!new_arr)
			return -ENOMEM;
		*ctx->compats = new_arr;
		*ctx->cap_compats = new_cap;
		arr = new_arr;
	}
	arr[*ctx->nr_compats].compat = strdup(compat);
	if (!arr[*ctx->nr_compats].compat)
		return -ENOMEM;
	arr[*ctx->nr_compats].arch = ctx->arch;
	arr[*ctx->nr_compats].model = ctx->model;
	arr[*ctx->nr_compats].ambiguous = false;
	(*ctx->nr_compats)++;
	return 0;
}

static int export_cpuid_event_cb(const struct pmu_event *pe,
				 const struct pmu_events_table *table __maybe_unused,
				 void *vdata)
{
	struct export_table_walk_ctx *ctx = vdata;
	const char *eff_pmu = (pe->pmu && pe->pmu[0]) ? pe->pmu : "default_core";
	int ret;

	if (!pe->name || !pe->event)
		return 0;
	if (pe->deprecated && !ctx->opts->deprecated)
		return 0;
	if (ctx->opts->exclude_abi && !strcmp(eff_pmu, "software"))
		return 0;
	if (!export_cpuid_pmu_matches(eff_pmu, ctx->opts->pmu_glob))
		return 0;
	if (ctx->opts->event_glob &&
	    !strglobmatch(pe->name, ctx->opts->event_glob) &&
	    (!pe->topic || !strglobmatch_nocase(pe->topic, ctx->opts->event_glob)))
		return 0;

	ret = export_builtin_pe_to_dir(ctx->target_root, pe);
	if (ret)
		return ret;
	return record_sys_compat(ctx, pe->compat);
}

static bool metric_groups_match_glob(const char *groups, const char *glob)
{
	const char *p = groups;

	if (!groups || !glob)
		return false;

	while (*p) {
		const char *semi = strchr(p, ';');
		size_t len = semi ? (size_t)(semi - p) : strlen(p);
		char gbuf[NAME_MAX];

		while (len > 0 && isspace((unsigned char)*p)) {
			p++;
			len--;
		}
		while (len > 0 && isspace((unsigned char)p[len - 1]))
			len--;

		if (len > 0 && len < sizeof(gbuf)) {
			memcpy(gbuf, p, len);
			gbuf[len] = '\0';
			if (strglobmatch(gbuf, glob))
				return true;
		}
		if (!semi)
			break;
		p = semi + 1;
	}
	return false;
}

static int export_metric_groups_for_pm(struct export_table_walk_ctx *ctx,
				       const struct pmu_metrics_table *table,
				       const struct pmu_metric *pm)
{
	const char *p = pm->metric_group;

	if (!p || !p[0])
		return 0;

	while (*p) {
		const char *semi = strchr(p, ';');
		size_t len = semi ? (size_t)(semi - p) : strlen(p);
		char gbuf[NAME_MAX];

		while (len > 0 && isspace((unsigned char)*p)) {
			p++;
			len--;
		}
		while (len > 0 && isspace((unsigned char)p[len - 1]))
			len--;

		if (len > 0 && len < sizeof(gbuf)) {
			const char *gdesc;
			int ret;

			memcpy(gbuf, p, len);
			gbuf[len] = '\0';
			if (!ctx->opts->event_glob ||
			    (ctx->opts->metrics && pm->metric_name &&
			     strglobmatch(pm->metric_name, ctx->opts->event_glob)) ||
			    strglobmatch(gbuf, ctx->opts->event_glob)) {
				gdesc = pmu_metrics_table__describe_metricgroup(table, gbuf);
				if (!gdesc)
					gdesc = pmu_metrics_table__describe_metricgroup(
						pmu_metrics_table__default(), gbuf);
				ret = pmu_layer__export_metricgroup(ctx->target_root,
								    gbuf, gdesc);
				if (ret)
					return ret;
			}
		}
		if (!semi)
			break;
		p = semi + 1;
	}
	return 0;
}

static int export_cpuid_metric_cb(const struct pmu_metric *pm,
				  const struct pmu_metrics_table *table,
				  void *vdata)
{
	struct export_table_walk_ctx *ctx = vdata;
	const char *eff_pmu = (pm->pmu && pm->pmu[0]) ? pm->pmu : "default_core";
	int ret;

	if (!pm->metric_name || !pm->metric_expr)
		return 0;
	if (!export_cpuid_pmu_matches(eff_pmu, ctx->opts->pmu_glob))
		return 0;
	if (ctx->opts->event_glob &&
	    (!ctx->opts->metrics || !strglobmatch(pm->metric_name, ctx->opts->event_glob)) &&
	    (!ctx->opts->metricgroups || !metric_groups_match_glob(pm->metric_group,
								   ctx->opts->event_glob)))
		return 0;

	if (ctx->opts->metricgroups) {
		ret = export_metric_groups_for_pm(ctx, table, pm);
		if (ret)
			return ret;
	}
	if (!ctx->opts->metrics)
		return 0;

	ret = export_builtin_pm_to_dir(ctx->target_root, pm);
	if (ret)
		return ret;
	return record_sys_compat(ctx, pm->compat);
}

struct export_map_row {
	const char *arch;
	const char *cpuid;
	const char *model;
	const struct pmu_events_table *events_table;
	const struct pmu_metrics_table *metrics_table;
	struct export_str_vec cpuids;
	bool selected;
};

struct export_sys_row {
	const char *arch;
	const char *model;
	const struct pmu_events_table *events_table;
	const struct pmu_metrics_table *metrics_table;
	bool selected;
};

struct collect_rows_ctx {
	struct export_map_row *map_rows;
	size_t nr_map_rows;
	size_t cap_map_rows;
	struct export_sys_row *sys_rows;
	size_t nr_sys_rows;
	size_t cap_sys_rows;
};

static int collect_map_row_cb(const char *arch, const char *cpuid,
			      const char *model,
			      const struct pmu_events_table *events_table,
			      const struct pmu_metrics_table *metrics_table,
			      void *vdata)
{
	struct collect_rows_ctx *ctx = vdata;

	if (ctx->nr_map_rows == ctx->cap_map_rows) {
		size_t new_cap = ctx->cap_map_rows ? ctx->cap_map_rows * 2 : 32;
		struct export_map_row *new_arr =
			realloc(ctx->map_rows, new_cap * sizeof(*new_arr));

		if (!new_arr)
			return -ENOMEM;
		ctx->map_rows = new_arr;
		ctx->cap_map_rows = new_cap;
	}
	ctx->map_rows[ctx->nr_map_rows++] = (struct export_map_row){
		.arch = arch,
		.cpuid = cpuid,
		.model = model,
		.events_table = events_table,
		.metrics_table = metrics_table,
	};
	return 0;
}

static int collect_sys_row_cb(const char *arch, const char *model,
			      const struct pmu_events_table *events_table,
			      const struct pmu_metrics_table *metrics_table,
			      void *vdata)
{
	struct collect_rows_ctx *ctx = vdata;

	if (ctx->nr_sys_rows == ctx->cap_sys_rows) {
		size_t new_cap = ctx->cap_sys_rows ? ctx->cap_sys_rows * 2 : 16;
		struct export_sys_row *new_arr =
			realloc(ctx->sys_rows, new_cap * sizeof(*new_arr));

		if (!new_arr)
			return -ENOMEM;
		ctx->sys_rows = new_arr;
		ctx->cap_sys_rows = new_cap;
	}
	ctx->sys_rows[ctx->nr_sys_rows++] = (struct export_sys_row){
		.arch = arch,
		.model = model,
		.events_table = events_table,
		.metrics_table = metrics_table,
	};
	return 0;
}

struct sys_compat_match_ctx {
	const char *selector;
	bool matched;
};

static int check_sys_event_compat_cb(const struct pmu_event *pe,
				     const struct pmu_events_table *table __maybe_unused,
				     void *vdata)
{
	struct sys_compat_match_ctx *ctx = vdata;

	if (pe->compat && is_literal_compat(pe->compat) &&
	    strglobmatch(pe->compat, ctx->selector)) {
		ctx->matched = true;
		return 1;
	}
	return 0;
}

static int check_sys_metric_compat_cb(const struct pmu_metric *pm,
				      const struct pmu_metrics_table *table __maybe_unused,
				      void *vdata)
{
	struct sys_compat_match_ctx *ctx = vdata;

	if (pm->compat && is_literal_compat(pm->compat) &&
	    strglobmatch(pm->compat, ctx->selector)) {
		ctx->matched = true;
		return 1;
	}
	return 0;
}

static bool arch_or_model_matches(const char *arch, const char *model,
				  const char *selector)
{
	char full_model[256];

	if (!arch || !model)
		return false;
	if (!strcmp(arch, selector) ||
	    (!strcmp(selector, "test") && !strcmp(arch, "testarch")))
		return true;
	if (!strcmp(arch, "common"))
		return !strcmp(selector, "common/common");

	snprintf(full_model, sizeof(full_model), "%s/%s", arch, model);
	return strglobmatch(full_model, selector) || strglobmatch(model, selector);
}

static bool row_cpuids_match_cand(const struct export_str_vec *cpuids,
				  const char *cand)
{
	for (size_t j = 0; j < cpuids->nr; j++) {
		if (strglobmatch(cpuids->items[j], cand))
			return true;
	}
	return false;
}

int pmu_layer__export_cpuid(const char *root_dir, const char *selector,
			    const struct pmu_layer_export_opts *opts)
{
	struct collect_rows_ctx rows = {};
	struct export_str_vec exported_models = {};
	struct export_compat_entry *compats = NULL;
	size_t nr_compats = 0, cap_compats = 0;
	bool any_selected = false;
	int ret;

	if (!root_dir || !root_dir[0] || !selector || !selector[0] || !opts)
		return -EINVAL;

	ret = pmu_events_map__for_each(collect_map_row_cb, &rows);
	if (ret)
		goto out;
	ret = pmu_sys_events__for_each(collect_sys_row_cb, &rows);
	if (ret)
		goto out;

	for (size_t i = 0; i < rows.nr_map_rows; i++) {
		struct export_map_row *r = &rows.map_rows[i];

		if (r->arch && strcmp(r->arch, "common") != 0) {
			ret = expand_cpuid_pattern(r->arch, r->cpuid, &r->cpuids);
			if (ret)
				goto out;
		}
	}

	if (!strcmp(selector, "all")) {
		for (size_t i = 0; i < rows.nr_map_rows; i++)
			rows.map_rows[i].selected = true;
		for (size_t i = 0; i < rows.nr_sys_rows; i++)
			rows.sys_rows[i].selected = true;
		any_selected = rows.nr_map_rows > 0 || rows.nr_sys_rows > 0;
	} else {
		for (size_t i = 0; i < rows.nr_map_rows; i++) {
			struct export_map_row *r = &rows.map_rows[i];

			if (arch_or_model_matches(r->arch, r->model, selector)) {
				r->selected = true;
				any_selected = true;
			}
		}
		for (size_t i = 0; i < rows.nr_sys_rows; i++) {
			struct export_sys_row *r = &rows.sys_rows[i];

			if (arch_or_model_matches(r->arch, r->model, selector)) {
				r->selected = true;
				any_selected = true;
			}
		}

		if (!any_selected) {
			char cands[6][128];
			size_t nr_cands = build_cpuid_candidates(selector, cands,
								 ARRAY_SIZE(cands));

			for (size_t c = 0; c < nr_cands && !any_selected; c++) {
				for (size_t i = 0; i < rows.nr_map_rows; i++) {
					struct export_map_row *r = &rows.map_rows[i];

					if (row_cpuids_match_cand(&r->cpuids, cands[c])) {
						r->selected = true;
						any_selected = true;
					}
				}
			}

			for (size_t i = 0; i < rows.nr_sys_rows; i++) {
				struct export_sys_row *r = &rows.sys_rows[i];
				struct sys_compat_match_ctx mctx = {
					.selector = selector,
				};

				if (r->events_table)
					pmu_events_table__for_each_event(
						r->events_table, NULL,
						check_sys_event_compat_cb, &mctx);
				if (!mctx.matched && r->metrics_table)
					pmu_metrics_table__for_each_metric(
						r->metrics_table,
						check_sys_metric_compat_cb, &mctx);
				if (mctx.matched) {
					r->selected = true;
					any_selected = true;
				}
			}
		}
	}

	if (!any_selected) {
		ret = -ENOENT;
		goto out;
	}

	ret = pmu_layer__mkdir_p(root_dir);
	if (ret)
		goto out;

	for (size_t i = 0; i < rows.nr_map_rows; i++) {
		struct export_map_row *r = &rows.map_rows[i];
		char target_root[PATH_MAX];
		char model_key[256];

		if (!r->selected)
			continue;

		if (!strcmp(r->arch, "common")) {
			snprintf(target_root, sizeof(target_root), "%s", root_dir);
			snprintf(model_key, sizeof(model_key), "common");
		} else {
			int n = snprintf(target_root, sizeof(target_root),
					 "%s/models/%s/%s",
					 root_dir, r->arch, r->model);

			if (n < 0 || (size_t)n >= sizeof(target_root)) {
				ret = -ENAMETOOLONG;
				goto out;
			}
			snprintf(model_key, sizeof(model_key), "%s/%s",
				 r->arch, r->model);
		}

		if (!export_str_vec__contains(&exported_models, model_key)) {
			struct export_table_walk_ctx wctx = {
				.root_dir = root_dir,
				.target_root = target_root,
				.arch = r->arch,
				.model = r->model,
				.opts = opts,
				.is_sys = false,
				.compats = &compats,
				.nr_compats = &nr_compats,
				.cap_compats = &cap_compats,
			};

			ret = export_str_vec__add(&exported_models, model_key);
			if (ret)
				goto out;
			if (opts->events && r->events_table) {
				ret = pmu_events_table__for_each_event(
					r->events_table, NULL,
					export_cpuid_event_cb, &wctx);
				if (ret)
					goto out;
			}
			if ((opts->metrics || opts->metricgroups) && r->metrics_table) {
				ret = pmu_metrics_table__for_each_metric(
					r->metrics_table,
					export_cpuid_metric_cb, &wctx);
				if (ret)
					goto out;
			}
		}

		if (strcmp(r->arch, "common") != 0) {
			for (size_t j = 0; j < r->cpuids.nr; j++) {
				ret = ensure_rel_symlink(root_dir, "cpus",
							 r->cpuids.items[j],
							 r->arch, r->model);
				if (ret)
					goto out;
			}
		}
	}

	for (size_t i = 0; i < rows.nr_sys_rows; i++) {
		struct export_sys_row *r = &rows.sys_rows[i];
		char target_root[PATH_MAX];
		char model_key[256];
		struct export_table_walk_ctx wctx;
		int n;

		if (!r->selected)
			continue;

		n = snprintf(target_root, sizeof(target_root), "%s/models/%s/%s",
			     root_dir, r->arch, r->model);
		if (n < 0 || (size_t)n >= sizeof(target_root)) {
			ret = -ENAMETOOLONG;
			goto out;
		}
		snprintf(model_key, sizeof(model_key), "sys:%s/%s", r->arch, r->model);
		if (export_str_vec__contains(&exported_models, model_key))
			continue;

		ret = export_str_vec__add(&exported_models, model_key);
		if (ret)
			goto out;

		wctx = (struct export_table_walk_ctx){
			.root_dir = root_dir,
			.target_root = target_root,
			.arch = r->arch,
			.model = r->model,
			.opts = opts,
			.is_sys = true,
			.compats = &compats,
			.nr_compats = &nr_compats,
			.cap_compats = &cap_compats,
		};
		if (opts->events && r->events_table) {
			ret = pmu_events_table__for_each_event(
				r->events_table, NULL,
				export_cpuid_event_cb, &wctx);
			if (ret)
				goto out;
		}
		if ((opts->metrics || opts->metricgroups) && r->metrics_table) {
			ret = pmu_metrics_table__for_each_metric(
				r->metrics_table,
				export_cpuid_metric_cb, &wctx);
			if (ret)
				goto out;
		}
	}

	for (size_t i = 0; i < nr_compats; i++) {
		if (compats[i].ambiguous)
			continue;
		ret = ensure_rel_symlink(root_dir, "sys", compats[i].compat,
					 compats[i].arch, compats[i].model);
		if (ret)
			goto out;
	}

out:
	for (size_t i = 0; i < rows.nr_map_rows; i++)
		export_str_vec__clear(&rows.map_rows[i].cpuids);
	free(rows.map_rows);
	free(rows.sys_rows);
	export_str_vec__clear(&exported_models);
	for (size_t i = 0; i < nr_compats; i++)
		free(compats[i].compat);
	free(compats);
	return ret;
}
