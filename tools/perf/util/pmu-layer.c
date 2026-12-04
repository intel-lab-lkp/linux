// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/zalloc.h>
#include "debug.h"
#include "hashmap.h"
#include "pmu.h"
#include "pmu-layer.h"
#include "pmu-events/pmu-events.h"

static struct pmu_layer *pmu_layers;
static size_t nr_pmu_layers;
static bool pmu_layers_initialized;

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

static int builtin_find_event_cb(const struct pmu_event *pe,
				 const struct pmu_events_table *table __maybe_unused,
				 void *vdata)
{
	struct builtin_find_event_ctx *ctx = vdata;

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

static int pmu_layers_ensure_init(void)
{
	int ret;

	if (pmu_layers_initialized)
		return 0;

	ret = pmu_layers_append(PMU_LAYER_BUILTIN_CPU, &builtin_cpu_layer_ops, NULL);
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

	if (pmu->aliases_loaded)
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

int pmu_layer__load_events(struct perf_pmu *pmu)
{
	int ret;

	if (!pmu || pmu->aliases_loaded)
		return 0;

	ret = pmu_layers_ensure_init();
	if (ret)
		return ret;

	/*
	 * Any single-event entries cached before full enumeration remain in
	 * pmu->aliases; top-down iteration fills any missing events cleanly.
	 */
	for (size_t i = 0; i < nr_pmu_layers; i++) {
		const struct pmu_layer *layer = &pmu_layers[i];

		if (!layer->ops->for_each_event)
			continue;
		ret = layer->ops->for_each_event(layer, pmu);
		if (ret) {
			pmu_layer_finalize_aliases(pmu, /*promote_legacy=*/false);
			return ret;
		}
	}

	pmu_layer_finalize_aliases(pmu, /*promote_legacy=*/true);
	pmu->aliases_loaded = true;
	return 0;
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
