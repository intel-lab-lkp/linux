// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017, Intel Corporation.
 */

/* Manage metrics and groups of metrics from JSON files */

#include "metricgroup.h"
#include "debug.h"
#include "evlist.h"
#include "env.h"
#include "evsel.h"
#include "evsel_config.h"
#include "cpumap.h"
#include "counts.h"
#include "strbuf.h"
#include "pmu.h"
#include "pmus.h"
#include "parse-events.h"
#include "print-events.h"
#include "smt.h"
#include "tool_pmu.h"
#include "expr.h"
#include "rblist.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <errno.h>
#include "strlist.h"
#include <assert.h>
#include <linux/ctype.h>
#include <linux/list_sort.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <internal/cpumap.h>
#include <perf/cpumap.h>
#include <subcmd/parse-options.h>
#include <api/fs/fs.h>
#include "util.h"
#include <asm/bug.h>
#include "cgroup.h"
#include "util/hashmap.h"

struct metric_event *metricgroup__lookup(struct rblist *metric_events,
					 struct evsel *evsel,
					 bool create)
{
	struct rb_node *nd;
	struct metric_event me = {
		.evsel = evsel
	};

	if (!metric_events)
		return NULL;

	if (evsel && evsel->metric_leader)
		me.evsel = evsel->metric_leader;
	nd = rblist__find(metric_events, &me);
	if (nd)
		return container_of(nd, struct metric_event, nd);
	if (create) {
		rblist__add_node(metric_events, &me);
		nd = rblist__find(metric_events, &me);
		if (nd)
			return container_of(nd, struct metric_event, nd);
	}
	return NULL;
}

static int metric_event_cmp(struct rb_node *rb_node, const void *entry)
{
	struct metric_event *a = container_of(rb_node,
					      struct metric_event,
					      nd);
	const struct metric_event *b = entry;

	if (a->evsel == b->evsel)
		return 0;
	if ((char *)a->evsel < (char *)b->evsel)
		return -1;
	return +1;
}

static struct rb_node *metric_event_new(struct rblist *rblist __maybe_unused,
					const void *entry)
{
	struct metric_event *me = malloc(sizeof(struct metric_event));

	if (!me)
		return NULL;
	memcpy(me, entry, sizeof(struct metric_event));
	me->evsel = ((struct metric_event *)entry)->evsel;
	me->is_default = false;
	INIT_LIST_HEAD(&me->head);
	return &me->nd;
}

static void metric_expr__delete(struct metric_expr *expr)
{
	if (!expr)
		return;
	zfree(&expr->metric_name);
	zfree(&expr->metric_refs);
	zfree(&expr->metric_events);
	free(expr);
}

static void metric_event_delete(struct rblist *rblist __maybe_unused,
				struct rb_node *rb_node)
{
	struct metric_event *me = container_of(rb_node, struct metric_event, nd);
	struct metric_expr *expr, *tmp;

	list_for_each_entry_safe(expr, tmp, &me->head, nd)
		metric_expr__delete(expr);

	free(me);
}

void metricgroup__rblist_init(struct rblist *metric_events)
{
	rblist__init(metric_events);
	metric_events->node_cmp = metric_event_cmp;
	metric_events->node_new = metric_event_new;
	metric_events->node_delete = metric_event_delete;
}

void metricgroup__rblist_exit(struct rblist *metric_events)
{
	rblist__exit(metric_events);
}

/**
 * The metric under construction. The data held here will be placed in a
 * metric_expr.
 */
struct metric {
	struct list_head nd;
	/**
	 * The expression parse context importantly holding the IDs contained
	 * within the expression.
	 */
	struct expr_parse_ctx *pctx;
	const char *pmu;
	/** The name of the metric such as "IPC". */
	const char *metric_name;
	/** Modifier on the metric such as "u" or NULL for none. */
	const char *modifier;
	/** The expression to parse, for example, "instructions/cycles". */
	const char *metric_expr;
	/** Optional threshold expression where zero value is green, otherwise red. */
	const char *metric_threshold;
	/**
	 * The "ScaleUnit" that scales and adds a unit to the metric during
	 * output.
	 */
	const char *metric_unit;
	/**
	 * Optional name of the metric group reported
	 * if the Default metric group is being processed.
	 */
	const char *default_metricgroup_name;
	/** Optional null terminated array of referenced metrics. */
	struct metric_ref *metric_refs;
	/**
	 * Should events of the metric be grouped?
	 */
	bool group_events;
	/** Show events even if in the Default metric group. */
	bool default_show_events;
	/**
	 * Events parsed for the metric before they are moved to, or replaced by
	 * equivalent events in, the evlist the metrics are added to.
	 */
	struct evlist *evlist;
	/**
	 * The NULL terminated events of the metric's expression, placed in a
	 * metric_expr.
	 */
	struct evsel **metric_events;
};

static void metric__watchdog_constraint_hint(const char *name, bool foot)
{
	static bool violate_nmi_constraint;

	if (!foot) {
		pr_warning("Not grouping metric %s's events.\n", name);
		violate_nmi_constraint = true;
		return;
	}

	if (!violate_nmi_constraint)
		return;

	pr_warning("Try disabling the NMI watchdog to comply NO_NMI_WATCHDOG metric constraint:\n"
		   "    echo 0 > /proc/sys/kernel/nmi_watchdog\n"
		   "    perf stat ...\n"
		   "    echo 1 > /proc/sys/kernel/nmi_watchdog\n");
}

static bool metric__group_events(const struct pmu_metric *pm, bool metric_no_threshold)
{
	switch (pm->event_grouping) {
	case MetricNoGroupEvents:
		return false;
	case MetricNoGroupEventsNmi:
		if (!sysctl__nmi_watchdog_enabled())
			return true;
		metric__watchdog_constraint_hint(pm->metric_name, /*foot=*/false);
		return false;
	case MetricNoGroupEventsSmt:
		return !smt_on();
	case MetricNoGroupEventsThresholdAndNmi:
		if (metric_no_threshold)
			return true;
		if (!sysctl__nmi_watchdog_enabled())
			return true;
		metric__watchdog_constraint_hint(pm->metric_name, /*foot=*/false);
		return false;
	case MetricGroupEvents:
	default:
		return true;
	}
}

static void metric__free(struct metric *m)
{
	if (!m)
		return;

	zfree(&m->metric_refs);
	expr__ctx_free(m->pctx);
	zfree(&m->modifier);
	evlist__put(m->evlist);
	free(m->metric_events);
	free(m);
}

static struct metric *metric__new(const struct pmu_metric *pm,
				  struct perf_env *env,
				  const char *modifier,
				  bool metric_no_group,
				  bool metric_no_threshold,
				  int runtime,
				  const char *user_requested_cpu_list,
				  bool system_wide,
				  bool fake_pmu)
{
	struct metric *m;

	m = zalloc(sizeof(*m));
	if (!m)
		return NULL;

	m->pctx = expr__ctx_new();
	if (!m->pctx)
		goto out_err;

	m->pctx->sctx.env = env;

	m->pmu = pm->pmu ?: "cpu";
	m->metric_name = pm->metric_name;
	m->default_metricgroup_name = pm->default_metricgroup_name ?: "";
	m->modifier = NULL;
	if (modifier) {
		m->modifier = strdup(modifier);
		if (!m->modifier)
			goto out_err;
	}
	m->metric_expr = pm->metric_expr;
	m->metric_threshold = pm->metric_threshold;
	m->metric_unit = pm->unit;
	m->pctx->sctx.user_requested_cpu_list = NULL;
	if (user_requested_cpu_list) {
		m->pctx->sctx.user_requested_cpu_list = strdup(user_requested_cpu_list);
		if (!m->pctx->sctx.user_requested_cpu_list)
			goto out_err;
	}
	m->pctx->sctx.runtime = runtime;
	m->pctx->sctx.system_wide = system_wide;
	m->pctx->sctx.is_test = fake_pmu;
	m->group_events = !metric_no_group && metric__group_events(pm, metric_no_threshold);
	m->default_show_events = pm->default_show_events;
	m->metric_refs = NULL;
	m->evlist = NULL;

	return m;
out_err:
	metric__free(m);
	return NULL;
}

static bool contains_metric_id(struct evsel **metric_events, int num_events,
			       const char *metric_id)
{
	int i;

	for (i = 0; i < num_events; i++) {
		if (evsel__has_metric_id(metric_events[i], metric_id))
			return true;
	}
	return false;
}

struct match_metric_id_args {
	/* The events already matched to IDs of the metric. */
	struct evsel **metric_events;
	size_t num_events;
	/* The metric IDs to match. */
	struct hashmap *ids;
	/* The newly matched ID. */
	const char *matched_id;
};

static int match_metric_id_cb(const char *metric_id, void *data)
{
	struct match_metric_id_args *args = data;

	if (contains_metric_id(args->metric_events, args->num_events, metric_id))
		return 0;
	if (!hashmap__find(args->ids, metric_id, NULL))
		return 0;
	args->matched_id = metric_id;
	return 1;
}

/**
 * setup_metric_events - Find a group of events in metric_evlist that correspond
 *                       to the IDs from a parsed metric expression.
 * @pmu: The PMU for the IDs.
 * @ids: the metric IDs to match.
 * @metric_evlist: the list of perf events.
 * @out_metric_events: holds the created metric events array.
 */
static int setup_metric_events(const char *pmu, struct hashmap *ids,
			       struct evlist *metric_evlist,
			       struct evsel ***out_metric_events)
{
	struct match_metric_id_args args = { .ids = ids, };
	struct evsel **metric_events;
	struct evsel *ev;
	size_t ids_size, matched_events, i;
	struct perf_pmus *pmus = perf_env__pmus(evlist__env(metric_evlist) ?: host_env());
	bool all_pmus = !strcmp(pmu, "all") || !strcmp(pmu, "default_core") ||
			perf_pmus__num_core_pmus(pmus) == 1;

	if (!all_pmus) {
		struct perf_pmu *core_pmu = NULL;
		bool is_core = false;

		while ((core_pmu = perf_pmus__scan_core(pmus, core_pmu)) != NULL) {
			if (!strcmp(core_pmu->name, pmu) ||
			    (core_pmu->alias_name && !strcmp(core_pmu->alias_name, pmu))) {
				is_core = true;
				break;
			}
		}
		all_pmus = !is_core;
	}

	*out_metric_events = NULL;
	ids_size = hashmap__size(ids);

	metric_events = calloc(ids_size + 1, sizeof(void *));
	if (!metric_events)
		return -ENOMEM;

	matched_events = 0;
	args.metric_events = metric_events;
	evlist__for_each_entry(metric_evlist, ev) {
		/* Don't match events for the wrong hybrid PMU. */
		if (!all_pmus && ev->pmu && evsel__is_hybrid(ev) &&
		    strcmp(ev->pmu->name, pmu))
			continue;
		/*
		 * Check for duplicate events with the same name. For
		 * example, uncore_imc/cas_count_read/ will turn into 6
		 * events per socket on skylakex. Only the first such
		 * event is placed in metric_events.
		 */
		/*
		 * Does this event belong to the parse context? For
		 * combined or shared groups, this metric may not care
		 * about this event.
		 */
		args.num_events = matched_events;
		if (evsel__for_each_metric_id(ev, match_metric_id_cb, &args)) {
			pr_debug("Matched metric-id %s to %s\n",
				 args.matched_id, evsel__name(ev));
			metric_events[matched_events++] = ev;
		}
		if (matched_events >= ids_size)
			break;
	}
	if (matched_events < ids_size) {
		free(metric_events);
		return -EINVAL;
	}
	for (i = 0; i < ids_size; i++) {
		ev = metric_events[i];
		ev->collect_stat = true;

		/*
		 * The metric leader points to the identically named
		 * event in metric_events.
		 */
		ev->metric_leader = ev;
		/*
		 * Mark two events with identical names in the same
		 * group (or globally) as being in use as uncore events
		 * may be duplicated for each pmu. Set the metric leader
		 * of such events to be the event that appears in
		 * metric_events.
		 */
		evlist__for_each_entry_continue(metric_evlist, ev) {
			if (!all_pmus && ev->pmu && evsel__is_hybrid(ev) &&
			    strcmp(ev->pmu->name, pmu))
				continue;
			if (evsel__shares_metric_id(ev, metric_events[i]))
				ev->metric_leader = metric_events[i];
		}
	}
	*out_metric_events = metric_events;
	return 0;
}

static bool match_metric_or_groups(const char *metric_or_groups, const char *sought)
{
	int len;
	const char *m;

	if (!sought)
		return false;
	if (!strcmp(sought, "all"))
		return true;
	if (!metric_or_groups)
		return !strcasecmp(sought, "No_group");
	len = strlen(sought);
	if (!strncasecmp(metric_or_groups, sought, len) &&
	    (metric_or_groups[len] == 0 || metric_or_groups[len] == ';'))
		return true;
	m = strchr(metric_or_groups, ';');
	return m && match_metric_or_groups(m + 1, sought);
}

static bool match_pm_metric_or_groups(struct perf_pmus *pmus, const struct pmu_metric *pm,
				      const char *pmu, const char *metric_or_groups)
{
	const char *pm_pmu = pm->pmu ?: "cpu";
	struct perf_pmu *perf_pmu = NULL;

	if (pm->pmu)
		perf_pmu = perf_pmus__find(pmus, pm->pmu);

	if (strcmp(pmu, "all") && strcmp(pm_pmu, pmu) &&
	   (perf_pmu && !perf_pmu__name_wildcard_match(perf_pmu, pmu)))
		return false;

	return match_metric_or_groups(pm->metric_group, metric_or_groups) ||
	       match_metric_or_groups(pm->metric_name, metric_or_groups);
}

struct metricgroup_iter_data {
	struct perf_pmus *pmus;
	pmu_metric_iter_fn fn;
	void *data;
};

static int metricgroup__sys_event_iter(const struct pmu_metric *pm,
				       const struct pmu_metrics_table *table,
				       void *data)
{
	struct metricgroup_iter_data *d = data;
	struct perf_pmu *pmu = NULL;

	if (!pm->metric_expr || !pm->compat)
		return 0;

	/* Only process with the iterator if there is a a PMU that matches the ID. */
	pmu = perf_pmus__scan_for_uncore_id(d->pmus, pmu, pm->compat);
	return pmu ? d->fn(pm, table, d->data) : 0;
}

int metricgroup__for_each_metric(struct perf_pmus *pmus, const struct pmu_metrics_table *table,
				 pmu_metric_iter_fn fn, void *data)
{
	struct metricgroup_iter_data sys_data = {
		.pmus = pmus,
		.fn = fn,
		.data = data,
	};
	const struct pmu_metrics_table *tables[2] = {
		table,
		pmu_metrics_table__default(),
	};

	for (size_t i = 0; i < ARRAY_SIZE(tables); i++) {
		int ret;

		if (!tables[i])
			continue;

		ret = pmu_metrics_table__for_each_metric(tables[i], fn, data);
		if (ret)
			return ret;
	}

	return pmu_for_each_sys_metric(metricgroup__sys_event_iter, &sys_data);
}

/*
 * A key identifying the counter an evsel programs, used to find evsels counting
 * the same thing, such as when metrics share events or when matching evsels
 * parsed from a metric with those read from a perf.data file.
 */
struct counter_key {
	/** @pmu_name: Name of the evsel's PMU, or NULL if unknown. */
	const char *pmu_name;
	/** @cpus: CPUs the evsel counts. */
	const struct perf_cpu_map *cpus;
	/** @owned_cpus: Reference-counted CPU map owned by this key, or NULL. */
	struct perf_cpu_map *owned_cpus;
	/** @cgrp: The cgroup the evsel counts, compared by EVSEL_MATCH_LIVE. */
	const struct cgroup *cgrp;
	/** @filter: Tracepoint/address filter attached to the evsel, or NULL. */
	const char *filter;
	/** @type: perf_event_attr type, PERF_TYPE_RAW for any dynamic PMU type. */
	__u32 type;
	/** @config: perf_event_attr config without legacy extended type bits. */
	__u64 config;
	/** @config1: perf_event_attr config1. */
	__u64 config1;
	/** @config2: perf_event_attr config2. */
	__u64 config2;
	/** @config3: perf_event_attr config3. */
	__u64 config3;
	/** @config4: perf_event_attr config4. */
	__u64 config4;
	/** @exclude: perf_event_attr exclude bits, a mask of COUNTER_KEY_EXCLUDE_*. */
	unsigned int exclude;
	/**
	 * @modifiers: Other perf_event_attr and evsel modifiers affecting what
	 * is counted, a mask of COUNTER_KEY_MOD_*.
	 */
	unsigned int modifiers;
	/** @precise_ip: perf_event_attr precise_ip, compared by EVSEL_MATCH_LIVE. */
	unsigned int precise_ip;
	/** @has_user_cpus: Were @cpus restricted by an explicit cpu= term? */
	bool has_user_cpus;
	/**
	 * @formatless_config: True when parsed against a from_env PMU lacking
	 * format definitions, so attr.config fields cannot be compared.
	 */
	bool formatless_config;
};

#define COUNTER_KEY_EXCLUDE_USER	BIT(0)
#define COUNTER_KEY_EXCLUDE_KERNEL	BIT(1)
#define COUNTER_KEY_EXCLUDE_HV		BIT(2)
#define COUNTER_KEY_EXCLUDE_HOST	BIT(3)
#define COUNTER_KEY_EXCLUDE_GUEST	BIT(4)
#define COUNTER_KEY_EXCLUDE_IDLE	BIT(5)
#define COUNTER_KEY_EXCLUDE_PRIV	(COUNTER_KEY_EXCLUDE_USER | COUNTER_KEY_EXCLUDE_KERNEL | \
					 COUNTER_KEY_EXCLUDE_HV)

#define COUNTER_KEY_MOD_PINNED		BIT(0)
#define COUNTER_KEY_MOD_EXCLUSIVE	BIT(1)
#define COUNTER_KEY_MOD_PERCORE		BIT(2)
#define COUNTER_KEY_MOD_RETIRE_LAT	BIT(3)
#define COUNTER_KEY_MOD_PRECISE_MAX	BIT(4)
#define COUNTER_KEY_MOD_BPF		BIT(5)
#define COUNTER_KEY_MOD_INHERIT		BIT(6)
#define COUNTER_KEY_MOD_TERM_INHERIT	BIT(7)
#define COUNTER_KEY_MOD_TERM_NOINHERIT	BIT(8)
#define COUNTER_KEY_MOD_BPF_FILTER	BIT(9)
#define COUNTER_KEY_MOD_PER_PKG		BIT(10)
#define COUNTER_KEY_MOD_SNAPSHOT	BIT(11)

/* Cached sysfs encodings of legacy hardware events on a PMU. */
struct legacy_hw_key {
	struct list_head list;
	char *pmu_name;
	__u64 hw_config;
	struct counter_key key;
};

/** enum evsel_match_mode - How strictly evsels must agree to be matched. */
enum evsel_match_mode {
	/**
	 * @EVSEL_MATCH_LIVE: Evsels parsed by this perf command, such as for
	 * metrics sharing events, must agree on all modifiers.
	 */
	EVSEL_MATCH_LIVE,
	/**
	 * @EVSEL_MATCH_RECORDED: Evsels read from a perf.data file may have had
	 * modifiers changed by evsel__fallback() and the counts of the evsels
	 * are preferred.
	 */
	EVSEL_MATCH_RECORDED,
};

struct evsel_matcher_entry {
	struct evsel *evsel;
	struct counter_key key;
	int source_count;
	int count_score;
	ssize_t key_next;
	ssize_t group_next;
};

/**
 * struct evsel_matcher - Find the evsel, in a set of evsels, counting the same
 * thing as another evsel.
 */
struct evsel_matcher {
	/** @evlist: Target evlist whose events are being matched. */
	struct evlist *evlist;
	/** @entries: The evsels that may be matched and their counter keys. */
	struct evsel_matcher_entry *entries;
	/** @nr_entries: Number of entries in use. */
	size_t nr_entries;
	/** @max_entries: Number of entries allocated. */
	size_t max_entries;
	/** @by_key: Maps counter bucket to head index + 1 in @entries. */
	struct hashmap by_key;
	/** @by_evsel: Maps struct evsel * to index + 1 in @entries. */
	struct hashmap by_evsel;
	/** @query_key: Temporary lookup key for @by_key sentinel key 0. */
	const struct counter_key *query_key;
	/** @legacy_hw_keys: Cache of legacy_hw_key. */
	struct list_head legacy_hw_keys;
	/** @mode: How strictly evsels must agree to be matched. */
	enum evsel_match_mode mode;
	/**
	 * @match_grouping: Prefer evsels whose group membership is the same
	 * as the evsel being matched.
	 */
	bool match_grouping;
	/** @has_formatless: Whether any entry has formatless_config set. */
	bool has_formatless;
};

static void counter_key__exit(struct counter_key *key)
{
	perf_cpu_map__put(key->owned_cpus);
	key->owned_cpus = NULL;
}

static void counter_key__init_attr(struct counter_key *key, const char *pmu_name,
				   const struct perf_event_attr *attr)
{
	memset(key, 0, sizeof(*key));
	key->pmu_name = pmu_name;
	key->type = attr->type;
	key->config = attr->config;
	key->config1 = attr->config1;
	key->config2 = attr->config2;
	key->config3 = attr->config3;
	key->config4 = attr->config4;
	key->exclude = (attr->exclude_user ? COUNTER_KEY_EXCLUDE_USER : 0) |
		       (attr->exclude_kernel ? COUNTER_KEY_EXCLUDE_KERNEL : 0) |
		       (attr->exclude_hv ? COUNTER_KEY_EXCLUDE_HV : 0) |
		       (attr->exclude_host ? COUNTER_KEY_EXCLUDE_HOST : 0) |
		       (attr->exclude_guest ? COUNTER_KEY_EXCLUDE_GUEST : 0) |
		       (attr->exclude_idle ? COUNTER_KEY_EXCLUDE_IDLE : 0);
	key->modifiers = (attr->pinned ? COUNTER_KEY_MOD_PINNED : 0) |
			 (attr->exclusive ? COUNTER_KEY_MOD_EXCLUSIVE : 0) |
			 (attr->inherit ? COUNTER_KEY_MOD_INHERIT : 0);
	key->precise_ip = attr->precise_ip;
	if (attr->type == PERF_TYPE_HARDWARE || attr->type == PERF_TYPE_HW_CACHE) {
		key->config &= PERF_HW_EVENT_MASK;
	} else if (attr->type >= PERF_TYPE_MAX && pmu_name) {
		/*
		 * Dynamic PMU type numbers may differ between machines, compare
		 * the PMU name instead. Without a PMU name keep the type so
		 * that the event doesn't match the same config on any PMU.
		 */
		key->type = PERF_TYPE_RAW;
	}
}

/* Copy the counter encoding, but not the PMU name or modifiers, of @src. */
static void counter_key__set_counter(struct counter_key *key, const struct counter_key *src)
{
	key->type = src->type;
	key->config = src->config;
	key->config1 = src->config1;
	key->config2 = src->config2;
	key->config3 = src->config3;
	key->config4 = src->config4;
}

/*
 * Parse "<pmu_name>/<name>/" and, if the encoding isn't a legacy hardware
 * event, such as because sysfs or json provide an encoding that is preferred
 * by the perf tool, set @key to the encoding.
 */
static bool core_event_key(struct perf_env *env, const char *pmu_name,
			   const char *name, struct counter_key *key)
{
	struct parse_events_error err;
	struct evlist *evlist;
	struct evsel *evsel;
	char *str;
	bool found = false;

	if (asprintf(&str, "%s/%s/", pmu_name, name) < 0)
		return false;

	evlist = evlist__new();
	if (!evlist) {
		free(str);
		return false;
	}
	evlist__set_env(evlist, env);
	parse_events_error__init(&err);
	if (!parse_events(evlist, str, &err) && evlist__nr_entries(evlist) == 1) {
		evsel = evlist__first(evlist);
		if (evsel->core.attr.type != PERF_TYPE_HARDWARE && !evsel->formatless_config) {
			counter_key__init_attr(key, pmu_name, &evsel->core.attr);
			found = true;
		}
	}
	parse_events_error__exit(&err);
	evlist__put(evlist);
	free(str);
	return found;
}

static void evsel_base_event_name(const char *name, const char **start, size_t *len)
{
	const char *slash = strchr(name, '/');
	const char *end;

	if (slash) {
		*start = slash + 1;
		end = strchr(*start, '/');
	} else {
		*start = name;
		end = strchr(*start, ':');
	}
	*len = end ? (size_t)(end - *start) : strlen(*start);
}

static bool base_names_equal(const char *a, const char *b)
{
	const char *a_start, *b_start;
	size_t a_len, b_len;

	if (!a || !b)
		return false;

	evsel_base_event_name(a, &a_start, &a_len);
	evsel_base_event_name(b, &b_start, &b_len);
	return a_len > 0 && a_len == b_len && !strncasecmp(a_start, b_start, a_len);
}

struct legacy_hw_name_args {
	struct evsel_matcher *matcher;
	struct perf_env *env;
	const char *pmu_name;
	struct counter_key *key;
};

/* Is there a non-legacy encoding of the legacy hardware event @name? */
static int legacy_hw_name_cb(const char *name, void *data)
{
	struct legacy_hw_name_args *args = data;

	return core_event_key(args->env, args->pmu_name, name, args->key) ? 1 : 0;
}

/*
 * For cross-architecture perf.data files where the host lacks sysfs aliases
 * for @pmu_name, check whether a recorded non-legacy event on @pmu_name has
 * the legacy event's name (e.g. "cpu_core/cpu-cycles/u").
 */
static int legacy_hw_recorded_name_cb(const char *name, void *data)
{
	struct legacy_hw_name_args *args = data;
	struct evsel_matcher *matcher = args->matcher;

	for (size_t i = 0; i < matcher->nr_entries; i++) {
		struct evsel_matcher_entry *entry = &matcher->entries[i];

		if (entry->key.type != PERF_TYPE_RAW || !entry->key.pmu_name ||
		    strcmp(entry->key.pmu_name, args->pmu_name))
			continue;
		if (base_names_equal(evsel__name(entry->evsel), name)) {
			counter_key__set_counter(args->key, &entry->key);
			return 1;
		}
	}
	return 0;
}

/*
 * Legacy hardware events, such as "cycles" in "perf record -e cycles", are
 * commonly also available as a sysfs or json event of the core PMU, such as
 * "cpu_core/cpu-cycles/", whose encoding is preferred by the perf tool and is
 * the encoding metrics use. Find the names of the legacy hardware event and
 * compute the key of the preferred encoding using the PMU of the same name so
 * that the two encodings match.
 */
static bool legacy_hw_key(struct evsel_matcher *matcher, const char *pmu_name,
			  __u64 hw_config, struct counter_key *key)
{
	struct perf_env *env = evlist__env(matcher->evlist) ?: host_env();
	struct legacy_hw_key *pos;
	struct legacy_hw_name_args name_args;
	struct perf_pmu *pmu;
	int found;

	list_for_each_entry(pos, &matcher->legacy_hw_keys, list) {
		if (pos->hw_config == hw_config && !strcmp(pos->pmu_name, pmu_name)) {
			if (pos->key.type == PERF_TYPE_HARDWARE)
				return false;
			counter_key__set_counter(key, &pos->key);
			return true;
		}
	}
	pos = zalloc(sizeof(*pos));
	if (!pos)
		return false;
	pos->pmu_name = strdup(pmu_name);
	if (!pos->pmu_name) {
		free(pos);
		return false;
	}
	pos->hw_config = hw_config;
	pos->key.type = PERF_TYPE_HARDWARE;
	list_add(&pos->list, &matcher->legacy_hw_keys);

	pmu = perf_pmus__find(perf_env__pmus(env), pmu_name);
	if (!pmu || !pmu->is_core)
		return false;

	name_args.matcher = matcher;
	name_args.env = env;
	name_args.pmu_name = pos->pmu_name;
	name_args.key = &pos->key;
	found = perf_pmu__for_each_name_from_config(pmu, PERF_TYPE_HARDWARE, hw_config,
						    legacy_hw_name_cb, &name_args);
	/*
	 * PMUs reconstructed from perf.data headers do not have sysfs event
	 * aliases (such as "cpu-cycles" -> event=0x3c on x86). Delegate to the
	 * matching live host PMU when available, and otherwise infer the raw
	 * encoding from recorded events on the same PMU.
	 */
	if (found != 1 && pmu->from_env) {
		struct perf_pmu *host_pmu =
			perf_pmus__find(perf_env__pmus(host_env()), pmu_name);

		if (host_pmu && !host_pmu->from_env &&
		    host_pmu->events_table == pmu->events_table &&
		    (pmu->events_table || !pmu->is_core)) {
			name_args.env = host_env();
			found = perf_pmu__for_each_name_from_config(host_pmu, PERF_TYPE_HARDWARE,
								    hw_config, legacy_hw_name_cb,
								    &name_args);
		}
	}
	if (found != 1 && pmu->from_env && matcher->mode == EVSEL_MATCH_RECORDED) {
		found = perf_pmu__for_each_name_from_config(pmu, PERF_TYPE_HARDWARE, hw_config,
							    legacy_hw_recorded_name_cb,
							    &name_args);
	}
	if (found != 1) {
		pos->key.type = PERF_TYPE_HARDWARE;
		return false;
	}
	pos->key.pmu_name = pos->pmu_name;
	counter_key__set_counter(key, &pos->key);
	return true;
}

static size_t evsel_ptr_hash(long key, void *ctx __maybe_unused)
{
	return hash_bits((size_t)key, 32);
}

static bool evsel_ptr_equal(long k1, long k2, void *ctx __maybe_unused)
{
	return k1 == k2;
}

static const struct counter_key *matcher_bucket_key(const struct evsel_matcher *matcher,
						    long key)
{
	return key == 0 ? matcher->query_key : &matcher->entries[(size_t)key - 1].key;
}

static size_t counter_bucket_hash(long key, void *ctx)
{
	const struct counter_key *ck = matcher_bucket_key(ctx, key);
	size_t h = hash_bits(ck->type, 32) ^ (size_t)ck->config ^
		   ((size_t)(ck->config >> 32) * 31);

	if ((ck->type == PERF_TYPE_RAW || ck->type >= PERF_TYPE_MAX) && ck->pmu_name)
		h ^= str_hash(ck->pmu_name);
	return h;
}

static bool counter_bucket_equal(long k1, long k2, void *ctx)
{
	const struct counter_key *a = matcher_bucket_key(ctx, k1);
	const struct counter_key *b = matcher_bucket_key(ctx, k2);

	if (a->type != b->type || a->config != b->config)
		return false;
	if (a->type == PERF_TYPE_RAW || a->type >= PERF_TYPE_MAX) {
		if (!a->pmu_name != !b->pmu_name)
			return false;
		return !a->pmu_name || !strcmp(a->pmu_name, b->pmu_name);
	}
	return true;
}

/*
 * Recorded evsels read from perf.data do not set evsel->has_user_cpus, and for
 * PMUs without a sysfs cpumask (such as "msr") PERF_EVENT_UPDATE__CPUS records
 * all online CPUs rather than an event's cpu= term. Recover any cpu= terms
 * from the recorded event's name so per-PMU events like "msr/tsc,cpu=cpu_core/"
 * and "msr/tsc,cpu=cpu_atom/" match only their corresponding CPU subsets.
 */
static struct perf_cpu_map *recorded_evsel_user_cpus(struct evsel *evsel)
{
	const char *name = evsel->name;
	const char *slash = name ? strchr(name, '/') : NULL;
	const char *end, *tok;
	struct perf_env *env = evsel__env(evsel) ?: host_env();
	struct perf_pmus *pmus = perf_env__pmus(env);
	struct perf_cpu_map *cpus = NULL;

	if (!slash)
		return NULL;

	end = strchr(slash + 1, '/');
	if (!end)
		end = slash + strlen(slash);

	for (tok = slash + 1; tok < end; ) {
		const char *comma = memchr(tok, ',', end - tok);
		const char *tok_end = comma ?: end;

		if (tok_end - tok > 4 && strstarts(tok, "cpu=")) {
			char *val = strndup(tok + 4, tok_end - (tok + 4));
			struct perf_cpu_map *term_cpus = NULL;
			struct perf_pmu *pmu;

			if (!val) {
				perf_cpu_map__put(cpus);
				return NULL;
			}
			pmu = perf_pmus__find(pmus, val);
			if (pmu) {
				term_cpus = pmu->is_core && perf_cpu_map__is_empty(pmu->cpus)
					    ? perf_pmus__online_cpus(pmus)
					    : perf_cpu_map__get(pmu->cpus);
			} else {
				term_cpus = perf_cpu_map__new(val);
			}
			free(val);
			perf_cpu_map__merge(&cpus, term_cpus);
			perf_cpu_map__put(term_cpus);
		}
		tok = comma ? comma + 1 : end;
	}
	return cpus;
}

static void __evsel_matcher__key(struct evsel_matcher *matcher, struct evsel *evsel,
				 struct counter_key *key, bool resolve_legacy)
{
	struct perf_pmu *pmu = evsel__find_pmu(evsel);
	struct evsel_config_term *inherit_term = evsel__get_config_term(evsel, INHERIT);

	counter_key__init_attr(key, pmu ? pmu->name : NULL, &evsel->core.attr);
	if (matcher->mode == EVSEL_MATCH_LIVE && matcher->evlist &&
	    evlist__core(matcher->evlist)->needs_map_propagation &&
	    evsel->evlist != matcher->evlist) {
		key->owned_cpus = perf_evlist__propagated_cpus(evlist__core(matcher->evlist),
							       &evsel->core);
		key->cpus = key->owned_cpus;
	} else {
		key->cpus = !perf_cpu_map__is_empty(evsel->core.cpus)
			    ? evsel->core.cpus : evsel->core.pmu_cpus;
	}
	key->has_user_cpus = evsel->has_user_cpus;
	key->formatless_config = evsel->formatless_config;
	key->cgrp = evsel->cgrp;
	key->filter = evsel->filter;
	if (evsel->percore)
		key->modifiers |= COUNTER_KEY_MOD_PERCORE;
	if (evsel->per_pkg)
		key->modifiers |= COUNTER_KEY_MOD_PER_PKG;
	if (evsel->snapshot)
		key->modifiers |= COUNTER_KEY_MOD_SNAPSHOT;
	if (evsel__is_retire_lat(evsel))
		key->modifiers |= COUNTER_KEY_MOD_RETIRE_LAT;
	if (evsel->precise_max)
		key->modifiers |= COUNTER_KEY_MOD_PRECISE_MAX;
	if (evsel->bpf_counter)
		key->modifiers |= COUNTER_KEY_MOD_BPF;
	if (!list_empty(&evsel->bpf_filters))
		key->modifiers |= COUNTER_KEY_MOD_BPF_FILTER;
	if (inherit_term) {
		key->modifiers |= inherit_term->val.inherit ? COUNTER_KEY_MOD_TERM_INHERIT
							    : COUNTER_KEY_MOD_TERM_NOINHERIT;
	}
	if (resolve_legacy && key->type == PERF_TYPE_HARDWARE && pmu && pmu->is_core)
		legacy_hw_key(matcher, pmu->name, key->config, key);
}

static void evsel_matcher__key(struct evsel_matcher *matcher, struct evsel *evsel,
			       struct counter_key *key)
{
	__evsel_matcher__key(matcher, evsel, key, /*resolve_legacy=*/true);
}

/* Do @a, from the evsel being matched, and @b count the same thing? */
static bool counter_key__equal(const struct counter_key *a, const struct counter_key *b,
			       enum evsel_match_mode mode)
{
	unsigned int a_priv, b_priv;

	if (a->type != b->type)
		return false;

	if (!a->formatless_config && !b->formatless_config &&
	    (a->config != b->config ||
	     a->config1 != b->config1 || a->config2 != b->config2 ||
	     a->config3 != b->config3 || a->config4 != b->config4))
		return false;

	if ((a->type == PERF_TYPE_RAW || a->type >= PERF_TYPE_MAX) &&
	    !a->pmu_name != !b->pmu_name)
		return false;

	if (a->pmu_name && b->pmu_name && strcmp(a->pmu_name, b->pmu_name))
		return false;

	if ((a->modifiers | b->modifiers) & COUNTER_KEY_MOD_BPF_FILTER)
		return false;

	if (!a->filter != !b->filter || (a->filter && strcmp(a->filter, b->filter)))
		return false;

	if ((a->modifiers ^ b->modifiers) & COUNTER_KEY_MOD_RETIRE_LAT)
		return false;

	if (mode == EVSEL_MATCH_LIVE) {
		return a->exclude == b->exclude && a->modifiers == b->modifiers &&
		       a->precise_ip == b->precise_ip && a->cgrp == b->cgrp &&
		       perf_cpu_map__equal(a->cpus, b->cpus);
	}

	if ((a->has_user_cpus || b->has_user_cpus) &&
	    !perf_cpu_map__equal(a->cpus, b->cpus))
		return false;

	/*
	 * If the metric event specified privilege exclusion bits (e.g. :k or
	 * :u), require the recorded event to match. Otherwise allow matching a
	 * recorded event whose exclude_kernel/exclude_hv bits were set by
	 * evsel__fallback() when perf_event_paranoid > 1.
	 */
	a_priv = a->exclude & COUNTER_KEY_EXCLUDE_PRIV;
	b_priv = b->exclude & COUNTER_KEY_EXCLUDE_PRIV;
	if (a_priv != b_priv && (a_priv != 0 || (b_priv & COUNTER_KEY_EXCLUDE_USER) != 0))
		return false;

	/*
	 * Guest only events (:G) and host only events (:H) must match, except a
	 * recorded event may exclude the guest when the metric event doesn't if
	 * exclude_guest was set by evsel__fallback() on EOPNOTSUPP, such as on
	 * Apple M1.
	 */
	if ((a->exclude ^ b->exclude) & COUNTER_KEY_EXCLUDE_HOST)
		return false;
	if ((a->exclude & COUNTER_KEY_EXCLUDE_GUEST) && !(b->exclude & COUNTER_KEY_EXCLUDE_GUEST))
		return false;
	if ((a->exclude ^ b->exclude) & COUNTER_KEY_EXCLUDE_IDLE)
		return false;

	return true;
}

/* Were any counts read for @evsel, for example, from a perf stat record round? */
static int evsel__count_score(struct evsel *evsel)
{
	int score = 0;

	if (!evsel->counts)
		return 0;

	for (int cpu_idx = 0; cpu_idx < xyarray__max_x(evsel->counts->values); cpu_idx++) {
		for (int thread = 0; thread < xyarray__max_y(evsel->counts->values); thread++) {
			struct perf_counts_values *cnt =
				perf_counts(evsel->counts, cpu_idx, thread);

			if (cnt->run) {
				if (cnt->val)
					return 2;
				score = 1;
			}
		}
	}
	return score;
}

static bool evsel__is_grouped(const struct evsel *evsel)
{
	return evsel__leader(evsel)->core.nr_members > 1 ||
	       (evsel->core.attr.read_format & PERF_FORMAT_GROUP);
}

static int evsel_matcher__index_key(struct evsel_matcher *matcher, size_t idx)
{
	long old_val = 0;
	int ret;

	if (matcher->entries[idx].key.formatless_config) {
		matcher->has_formatless = true;
		return 0;
	}
	ret = hashmap__set(&matcher->by_key, (long)(idx + 1), (long)(idx + 1),
			   /*old_key=*/NULL, &old_val);
	if (ret)
		return ret;
	matcher->entries[idx].key_next = old_val ? (ssize_t)(old_val - 1) : -1;
	return 0;
}

static void evsel_matcher__adjust_source_count(struct evsel_matcher *matcher,
					       const struct evsel *leader, int delta)
{
	long val = 0;

	if (leader && hashmap__find(&matcher->by_evsel, leader, &val))
		matcher->entries[(size_t)val - 1].source_count += delta;
}

static int evsel_matcher__add_entry(struct evsel_matcher *matcher, struct evsel *evsel,
				    int source_count, bool index_key)
{
	struct evsel_matcher_entry *entry;
	struct evsel *leader;
	size_t idx;
	int ret;

	if (matcher->nr_entries == matcher->max_entries) {
		size_t max_entries = matcher->max_entries ? matcher->max_entries * 2 : 16;
		struct evsel_matcher_entry *entries =
			realloc(matcher->entries, max_entries * sizeof(*entries));

		if (!entries)
			return -ENOMEM;
		matcher->entries = entries;
		matcher->max_entries = max_entries;
	}
	idx = matcher->nr_entries;
	entry = &matcher->entries[idx];
	entry->evsel = evsel;
	entry->source_count = source_count;
	entry->count_score = evsel__count_score(evsel);
	entry->key_next = -1;
	entry->group_next = -1;
	__evsel_matcher__key(matcher, evsel, &entry->key,
			     /*resolve_legacy=*/matcher->mode != EVSEL_MATCH_RECORDED);
	if (matcher->mode == EVSEL_MATCH_RECORDED && !entry->key.has_user_cpus) {
		struct perf_cpu_map *user_cpus = recorded_evsel_user_cpus(evsel);

		if (user_cpus) {
			counter_key__exit(&entry->key);
			entry->key.owned_cpus = user_cpus;
			entry->key.cpus = user_cpus;
			entry->key.has_user_cpus = true;
		}
	}
	matcher->nr_entries++;

	ret = hashmap__add(&matcher->by_evsel, evsel, (long)(idx + 1));
	if (ret) {
		counter_key__exit(&entry->key);
		matcher->nr_entries--;
		return ret;
	}
	if (index_key) {
		ret = evsel_matcher__index_key(matcher, idx);
		if (ret) {
			hashmap__delete(&matcher->by_evsel, evsel, NULL, NULL);
			counter_key__exit(&entry->key);
			matcher->nr_entries--;
			return ret;
		}
	}
	leader = evsel__leader(evsel);
	if (leader != evsel) {
		long leader_val = 0;

		if (hashmap__find(&matcher->by_evsel, leader, &leader_val)) {
			size_t leader_idx = (size_t)leader_val - 1;

			matcher->entries[idx].group_next = matcher->entries[leader_idx].group_next;
			matcher->entries[leader_idx].group_next = idx;
		}
	}
	return 0;
}

/**
 * evsel_matcher__add() - Add @evsel to the evsels that may be matched.
 * @matcher: The matcher.
 * @evsel: The evsel to add.
 * @source_count: Number of events led by @evsel when @evsel->metric_leader == @evsel.
 */
static int evsel_matcher__add(struct evsel_matcher *matcher, struct evsel *evsel,
			      int source_count)
{
	return evsel_matcher__add_entry(matcher, evsel, source_count, /*index_key=*/true);
}

/**
 * evsel_matcher__init() - Initialize a matcher of the evsels in @evlist.
 * @matcher: The matcher to initialize.
 * @evlist: The evsels that may be matched, more may be added with
 *          evsel_matcher__add().
 * @mode: How strictly evsels must agree to be matched.
 * @match_grouping: Prefer evsels whose group membership is the same as the
 *                  evsel being matched.
 */
static int evsel_matcher__init(struct evsel_matcher *matcher, struct evlist *evlist,
			       enum evsel_match_mode mode, bool match_grouping)
{
	struct evsel *evsel;

	memset(matcher, 0, sizeof(*matcher));
	matcher->evlist = evlist;
	hashmap__init(&matcher->by_key, counter_bucket_hash, counter_bucket_equal, matcher);
	hashmap__init(&matcher->by_evsel, evsel_ptr_hash, evsel_ptr_equal, NULL);
	INIT_LIST_HEAD(&matcher->legacy_hw_keys);
	matcher->mode = mode;
	matcher->match_grouping = match_grouping;
	evlist__for_each_entry(evlist, evsel) {
		int ret = evsel_matcher__add_entry(matcher, evsel, /*source_count=*/0,
						   /*index_key=*/mode != EVSEL_MATCH_RECORDED);

		if (ret)
			return ret;
	}
	if (mode == EVSEL_MATCH_RECORDED) {
		for (size_t i = 0; i < matcher->nr_entries; i++) {
			struct counter_key *key = &matcher->entries[i].key;
			struct perf_pmu *pmu = evsel__find_pmu(matcher->entries[i].evsel);
			int ret;

			if (key->type == PERF_TYPE_HARDWARE && pmu && pmu->is_core)
				legacy_hw_key(matcher, pmu->name, key->config, key);
			ret = evsel_matcher__index_key(matcher, i);
			if (ret)
				return ret;
		}
	}
	for (size_t i = 0; i < matcher->nr_entries; i++) {
		struct evsel *ml = matcher->entries[i].evsel->metric_leader;

		if (ml)
			evsel_matcher__adjust_source_count(matcher, ml, 1);
	}
	return 0;
}

static void evsel_matcher__exit(struct evsel_matcher *matcher)
{
	struct legacy_hw_key *pos, *tmp;

	hashmap__clear(&matcher->by_key);
	hashmap__clear(&matcher->by_evsel);
	list_for_each_entry_safe(pos, tmp, &matcher->legacy_hw_keys, list) {
		list_del(&pos->list);
		counter_key__exit(&pos->key);
		free(pos->pmu_name);
		free(pos);
	}
	for (size_t i = 0; i < matcher->nr_entries; i++)
		counter_key__exit(&matcher->entries[i].key);
	zfree(&matcher->entries);
	matcher->nr_entries = matcher->max_entries = 0;
}

static bool evsel__is_forced_group(struct evsel *leader)
{
	struct evsel *pos;

	if (leader->dont_regroup)
		return false;

	for_each_group_evsel(pos, leader) {
		if (!arch_evsel__must_be_in_group(pos))
			return false;
	}
	return true;
}

/*
 * Does @entry have a metric_leader compatible with @evsel when @evsel's metric
 * leader has @metric_sources events and was mapped to @mapped_metric_leader?
 */
static bool metric_leader_compatible(const struct evsel *evsel, int metric_sources,
				     const struct evsel *mapped_metric_leader,
				     const struct evsel_matcher_entry *entry)
{
	const struct evsel *pos = entry->evsel;

	if (!evsel->metric_leader || metric_sources == 0)
		return true;

	if (evsel->metric_leader == evsel) {
		if (!pos->metric_leader)
			return true;
		return pos->metric_leader == pos && entry->source_count == metric_sources;
	}

	if (!mapped_metric_leader)
		return false;
	if (!mapped_metric_leader->metric_leader)
		return !pos->metric_leader && pos != mapped_metric_leader;
	return pos->metric_leader == mapped_metric_leader;
}

struct own_evsel_map {
	struct evsel **own;
	struct evsel **map;
	struct evsel **extend_leader;
	struct evsel **drop_remap;
	struct evsel **fwm_remap;
	int *own_sources;
	int *ml_sources;
	int *ml_head;
	int *ml_next;
	int *grp_head;
	int *grp_next;
	int *queue;
	bool *dropped;
	bool *ml_queued;
	bool *grp_cleared;
	struct hashmap idx_map;
	int nr;
};

static int own_evsel__idx(const struct own_evsel_map *st, const struct evsel *ev)
{
	long val = 0;

	if (!ev || !hashmap__find(&st->idx_map, ev, &val))
		return -1;
	return (int)val;
}

static void own_evsel__metric_match_info(const struct own_evsel_map *st,
					 const struct evsel *ev,
					 int *metric_sources,
					 const struct evsel **mapped_metric_leader)
{
	int l_idx;

	*metric_sources = 0;
	*mapped_metric_leader = NULL;
	if (!ev->metric_leader)
		return;

	l_idx = own_evsel__idx(st, ev->metric_leader);
	if (l_idx < 0)
		return;

	*metric_sources = st->ml_sources[l_idx];
	*mapped_metric_leader = st->map[l_idx];
}

enum evsel_group_match {
	EVSEL_GROUP_MATCH_UNGROUPED,
	EVSEL_GROUP_MATCH_ANY,
	EVSEL_GROUP_MATCH_FORCED_LEADER,
};

struct base_name_match_args {
	const char *target_name;
};

static int base_name_match_cb(const char *metric_id, void *data)
{
	struct base_name_match_args *args = data;
	const char *at = strchr(metric_id, '@');
	const char *start = metric_id;
	const char *end, *target_start;
	size_t len, target_len;

	if (at) {
		start = at + 1;
		end = strchr(start, '@');
	} else {
		end = strchr(start, ':');
	}
	len = end ? (size_t)(end - start) : strlen(start);
	evsel_base_event_name(args->target_name, &target_start, &target_len);
	return len > 0 && len == target_len && !strncasecmp(start, target_start, len) ? 1 : 0;
}

static bool evsel_base_names_match(struct evsel *a, struct evsel *b)
{
	const char *a_name = evsel__name(a);
	const char *b_name = evsel__name(b);

	if (base_names_equal(a_name, b_name))
		return true;

	if (b_name) {
		struct base_name_match_args args = { .target_name = b_name };

		if (evsel__for_each_metric_id(a, base_name_match_cb, &args) == 1)
			return true;
	}
	if (a_name) {
		struct base_name_match_args args = { .target_name = a_name };

		if (evsel__for_each_metric_id(b, base_name_match_cb, &args) == 1)
			return true;
	}
	return false;
}

static bool evsel_matcher__consider_entry(const struct evsel_matcher *matcher,
					  struct evsel *evsel,
					  const struct counter_key *key,
					  const struct evsel *leader,
					  int metric_sources,
					  const struct evsel *mapped_metric_leader,
					  enum evsel_group_match group_match,
					  bool grouped, bool fake,
					  const struct evsel_matcher_entry *entry,
					  size_t idx, struct evsel **best,
					  int *best_score, size_t *best_idx)
{
	struct evsel *pos = entry->evsel;
	int score;

	if (pos == evsel || (leader && evsel__leader(pos) != leader))
		return false;

	/*
	 * When measuring live events, don't match an ungrouped event to a
	 * member of a group, as the group may multiplex differently from the
	 * metric's other events.
	 */
	if (matcher->mode == EVSEL_MATCH_LIVE && !leader &&
	    group_match == EVSEL_GROUP_MATCH_UNGROUPED &&
	    evsel__is_grouped(pos))
		return false;

	if (group_match == EVSEL_GROUP_MATCH_FORCED_LEADER &&
	    (!evsel__is_group_leader(pos) || !evsel__is_forced_group(pos)))
		return false;

	if (matcher->mode == EVSEL_MATCH_RECORDED && !pos->supported)
		return false;

	/* Skip if the evsels don't program the same counter. */
	if (!counter_key__equal(key, &entry->key, matcher->mode))
		return false;

	/*
	 * Older perf.data files without HEADER_PMU_FORMATS cannot pack format
	 * terms into attr.config; match by normalized event name instead.
	 */
	if ((key->formatless_config || entry->key.formatless_config) &&
	    !evsel_base_names_match(evsel, pos))
		return false;

	if (!metric_leader_compatible(evsel, metric_sources, mapped_metric_leader, entry))
		return false;

	/* The encoding of events on a fake PMU, used in testing, is meaningless. */
	if ((fake || (pos->pmu && perf_pmu__is_fake(pos->pmu))) &&
	    !evsel__shares_metric_id(evsel, pos))
		return false;

	score = (!strcmp(evsel__name(evsel), evsel__name(pos)) ? 32 : 0) +
		(key->exclude == entry->key.exclude ? 16 : 0) +
		entry->count_score * 4 +
		(perf_cpu_map__equal(key->cpus, entry->key.cpus) ? 2 : 0) +
		(matcher->match_grouping && grouped == evsel__is_grouped(pos) ? 1 : 0);
	if (score > *best_score || (score == *best_score && idx < *best_idx)) {
		*best = pos;
		*best_score = score;
		*best_idx = idx;
	}
	return true;
}

static struct evsel *evsel_matcher__find_for_metric_key(struct evsel_matcher *matcher,
							struct evsel *evsel,
							const struct counter_key *key,
							const struct evsel *leader,
							int metric_sources,
							const struct evsel *mapped_metric_leader,
							enum evsel_group_match group_match)
{
	struct evsel *best = NULL;
	bool grouped = evsel__is_grouped(evsel);
	bool fake = evsel->pmu && perf_pmu__is_fake(evsel->pmu);
	int best_score = -1;
	size_t best_idx = SIZE_MAX;
	long val = 0;

	if (leader) {
		if (!hashmap__find(&matcher->by_evsel, leader, &val))
			return NULL;
		for (ssize_t i = (ssize_t)val - 1; i >= 0; i = matcher->entries[i].group_next) {
			evsel_matcher__consider_entry(matcher, evsel, key, leader, metric_sources,
						      mapped_metric_leader, group_match,
						      grouped, fake, &matcher->entries[i],
						      (size_t)i, &best, &best_score, &best_idx);
		}
		return best;
	}

	if (key->formatless_config || matcher->has_formatless) {
		for (size_t i = 0; i < matcher->nr_entries; i++) {
			evsel_matcher__consider_entry(matcher, evsel, key, /*leader=*/NULL,
						      metric_sources, mapped_metric_leader,
						      group_match, grouped, fake,
						      &matcher->entries[i], i,
						      &best, &best_score, &best_idx);
		}
		return best;
	}

	matcher->query_key = key;
	if (!hashmap__find(&matcher->by_key, 0L, &val))
		return NULL;
	for (ssize_t i = (ssize_t)val - 1; i >= 0; i = matcher->entries[i].key_next) {
		evsel_matcher__consider_entry(matcher, evsel, key, /*leader=*/NULL, metric_sources,
					      mapped_metric_leader, group_match,
					      grouped, fake, &matcher->entries[i],
					      (size_t)i, &best, &best_score, &best_idx);
	}
	return best;
}

/**
 * evsel_matcher__find_for_metric() - Find the evsel counting the same thing as
 *                                    @evsel with compatible metric leadership.
 * @matcher: The matcher.
 * @evsel: The evsel to match.
 * @leader: If not NULL, the group leader of the matched evsel.
 * @metric_sources: Number of events in @evsel's metric_leader family, or 0.
 * @mapped_metric_leader: Replacement of @evsel->metric_leader when @evsel is
 *                        not its own metric leader.
 * @group_match: Whether grouped events may be matched when @leader is NULL.
 *
 * The same counter may be present more than once, such as when different
 * metrics were measured in different groups. Prefer an evsel with the same
 * name, as a metric would have been parsed to, the same exclusion bits, counts
 * and, if requested, the same group membership.
 */
static struct evsel *evsel_matcher__find_for_metric(struct evsel_matcher *matcher,
						    struct evsel *evsel,
						    const struct evsel *leader,
						    int metric_sources,
						    const struct evsel *mapped_metric_leader,
						    enum evsel_group_match group_match)
{
	struct counter_key key;
	struct evsel *best;

	evsel_matcher__key(matcher, evsel, &key);
	best = evsel_matcher__find_for_metric_key(matcher, evsel, &key, leader,
						  metric_sources, mapped_metric_leader,
						  group_match);
	counter_key__exit(&key);
	return best;
}

static struct evsel *evsel_matcher__find(struct evsel_matcher *matcher, struct evsel *evsel,
					 const struct evsel *leader)
{
	return evsel_matcher__find_for_metric(matcher, evsel, leader,
					      /*metric_sources=*/0,
					      /*mapped_metric_leader=*/NULL,
					      EVSEL_GROUP_MATCH_UNGROUPED);
}

/**
 * evsel_matcher__find_group() - Find a group of evsels counting the same thing
 *                               as the members of the group led by @leader.
 * @matcher: The matcher.
 * @leader: The leader of the group to match.
 * @st: Indexed state of the metric's own events and current replacements.
 * @out: Array, in the order of the group members, of the matched evsels.
 */
static bool evsel_matcher__find_group(struct evsel_matcher *matcher, struct evsel *leader,
				      const struct own_evsel_map *st, struct evsel **out)
{
	int nr_members = leader->core.nr_members;
	struct evsel **members = NULL;
	struct counter_key *keys = NULL;
	int *sources = NULL;
	const struct evsel **mapped_leaders = NULL;
	struct evsel **cand_out = NULL;
	struct evsel *member;
	size_t best_leader_idx = SIZE_MAX;
	bool matched = false;
	long val = 0;
	int j = 0;

	if (nr_members <= 0)
		return false;

	members = calloc(nr_members, sizeof(*members));
	keys = calloc(nr_members, sizeof(*keys));
	sources = calloc(nr_members, sizeof(*sources));
	mapped_leaders = calloc(nr_members, sizeof(*mapped_leaders));
	cand_out = calloc(nr_members, sizeof(*cand_out));
	if (!members || !keys || !sources || !mapped_leaders || !cand_out)
		goto out_free;

	for_each_group_evsel(member, leader) {
		if (j >= nr_members)
			break;
		members[j] = member;
		evsel_matcher__key(matcher, member, &keys[j]);
		own_evsel__metric_match_info(st, member,
					     &sources[j], &mapped_leaders[j]);
		j++;
	}
	nr_members = j;
	if (!nr_members)
		goto out_free;

	/*
	 * Any matching group must contain an entry matching members[0]
	 * (leader). Walk only the counter bucket for members[0] when format
	 * packing is available rather than scanning every group leader.
	 */
	if (keys[0].formatless_config || matcher->has_formatless) {
		for (size_t i = 0; i < matcher->nr_entries; i++) {
			struct evsel *pos_leader = matcher->entries[i].evsel;
			bool found = true;

			if (!evsel__is_group_leader(pos_leader) ||
			    pos_leader->core.nr_members < leader->core.nr_members)
				continue;

			for (int m = 0; m < nr_members; m++) {
				cand_out[m] = evsel_matcher__find_for_metric_key(
					matcher, members[m], &keys[m], pos_leader,
					sources[m], mapped_leaders[m],
					EVSEL_GROUP_MATCH_ANY);
				if (!cand_out[m]) {
					found = false;
					break;
				}
			}
			if (found) {
				memcpy(out, cand_out, nr_members * sizeof(*out));
				matched = true;
				break;
			}
		}
		goto out_free;
	}

	matcher->query_key = &keys[0];
	if (!hashmap__find(&matcher->by_key, 0L, &val))
		goto out_free;

	for (ssize_t i = (ssize_t)val - 1; i >= 0; i = matcher->entries[i].key_next) {
		struct evsel *pos_leader = evsel__leader(matcher->entries[i].evsel);
		long leader_val = 0;
		size_t leader_idx;
		bool found = true;

		if (pos_leader->core.nr_members < leader->core.nr_members)
			continue;
		if (!hashmap__find(&matcher->by_evsel, pos_leader, &leader_val))
			continue;
		leader_idx = (size_t)leader_val - 1;
		if (leader_idx >= best_leader_idx)
			continue;

		for (int m = 0; m < nr_members; m++) {
			cand_out[m] = evsel_matcher__find_for_metric_key(matcher, members[m],
									 &keys[m], pos_leader,
									 sources[m],
									 mapped_leaders[m],
									 EVSEL_GROUP_MATCH_ANY);
			if (!cand_out[m]) {
				found = false;
				break;
			}
		}
		if (found) {
			memcpy(out, cand_out, nr_members * sizeof(*out));
			best_leader_idx = leader_idx;
			matched = true;
		}
	}

out_free:
	if (keys) {
		for (int m = 0; m < nr_members; m++)
			counter_key__exit(&keys[m]);
	}
	free(members);
	free(keys);
	free(sources);
	free(mapped_leaders);
	free(cand_out);
	return matched;
}

struct find_matching_metrics_args {
	/** @evlist: The evlist of the perf.data file. */
	struct evlist *evlist;
	/** @matcher: Matcher of evlist's evsels. */
	struct evsel_matcher matcher;
	bool system_wide;
};

/*
 * Find the evsel in @metric_evlist counting @ev, or an event merged with it as
 * its metric leader, on @pmu.
 */
static struct evsel *metric_evsel_on_pmu(struct evlist *metric_evlist, struct evsel *ev,
					 const struct perf_pmu *pmu)
{
	struct evsel *pos;

	if (ev->pmu == pmu)
		return ev;

	evlist__for_each_entry(metric_evlist, pos) {
		if (pos->pmu == pmu &&
		    (pos->metric_leader == ev ||
		     evsel__shares_metric_id(pos, ev)))
			return pos;
	}
	if (ev->pmu && ev->pmu->is_core && pmu && pmu->is_core)
		return NULL;
	return ev;
}

/*
 * Copy @expr, whose events are in @metric_evlist, replacing each event with the
 * corresponding event on @pmu and then with the matching evsel of the data
 * evlist. The metric identifiers of the events are added to the matched data
 * evsel as different metrics may refer to the same recorded event by different
 * names.
 */
static struct metric_expr *metric_expr__dup_for_data(struct find_matching_metrics_args *args,
						     struct evlist *metric_evlist,
						     const struct metric_expr *expr,
						     const struct perf_pmu *pmu,
						     struct evsel *target_data_evsel)
{
	struct evsel *data_group = evsel__leader(target_data_evsel);
	struct metric_expr *copy = zalloc(sizeof(*copy));
	int nr = 0;

	if (data_group->core.nr_members <= 1)
		data_group = NULL;

	if (!copy)
		return NULL;

	copy->metric_expr = expr->metric_expr;
	copy->metric_threshold = expr->metric_threshold;
	copy->metric_unit = expr->metric_unit;
	copy->default_metricgroup_name = expr->default_metricgroup_name;
	copy->runtime = expr->runtime;
	copy->metric_name = strdup(expr->metric_name);
	if (!copy->metric_name)
		goto err;

	if (expr->metric_refs) {
		int nr_refs = 0;

		while (expr->metric_refs[nr_refs].metric_name)
			nr_refs++;
		copy->metric_refs = calloc(nr_refs + 1, sizeof(*copy->metric_refs));
		if (!copy->metric_refs)
			goto err;
		memcpy(copy->metric_refs, expr->metric_refs, nr_refs * sizeof(*copy->metric_refs));
	}

	while (expr->metric_events[nr])
		nr++;
	copy->metric_events = calloc(nr + 1, sizeof(*copy->metric_events));
	if (!copy->metric_events)
		goto err;

	/*
	 * Map every event before modifying any data evsel so that a failure
	 * doesn't leave metric ids or leaders on data evsels of an unused copy.
	 */
	for (int i = 0; i < nr; i++) {
		struct evsel *ev = metric_evsel_on_pmu(metric_evlist, expr->metric_events[i], pmu);

		if (!ev)
			goto err;
		if (data_group && evsel__is_grouped(ev))
			copy->metric_events[i] = evsel_matcher__find(&args->matcher, ev,
								     data_group);
		if (!copy->metric_events[i])
			copy->metric_events[i] = evsel_matcher__find(&args->matcher, ev,
								     /*leader=*/NULL);
		if (!copy->metric_events[i])
			goto err;
	}
	for (int i = 0, j = 0; i < nr; i++) {
		struct evsel *data_evsel = copy->metric_events[i];
		bool dup = false;

		if (evsel__copy_metric_ids(data_evsel, expr->metric_events[i]))
			goto err;
		/*
		 * Different metric events may map to the same data evsel, whose
		 * metric ids now include those of both. Only keep the first so
		 * that the data evsel's value isn't counted more than once.
		 */
		for (int k = 0; k < j; k++) {
			if (copy->metric_events[k] == data_evsel) {
				dup = true;
				break;
			}
		}
		copy->metric_events[i] = NULL;
		if (dup)
			continue;
		copy->metric_events[j++] = data_evsel;
		/*
		 * As in setup_metric_events(), a matched event without a metric
		 * leader leads itself so that evsel__source_count() counts it.
		 */
		if (!data_evsel->metric_leader)
			data_evsel->metric_leader = data_evsel;
	}
	return copy;
err:
	metric_expr__delete(copy);
	return NULL;
}

static bool metric_evsel__has_pmu_siblings(struct evlist *metric_evlist,
					   const struct evsel *ev)
{
	struct evsel *pos;

	evlist__for_each_entry(metric_evlist, pos) {
		if (pos != ev && pos->pmu != ev->pmu &&
		    pos->metric_leader == ev &&
		    evsel__shares_metric_id(pos, ev))
			return true;
	}
	return false;
}

/*
 * Pick the event in @metric_evlist whose per-PMU instances @expr should be
 * duplicated and displayed for. pick_display_evsel() may select a single-PMU
 * event, such as software/cpu-clock/ in branch_frequency, when another event in
 * @expr was expanded across multiple PMUs (e.g. hybrid core PMUs); prefer the
 * multi-PMU event so @expr is matched for each PMU.
 */
static struct evsel *metric_expr__leader_evsel(struct evlist *metric_evlist,
					       struct evsel *metric_evsel,
					       const struct metric_expr *expr)
{
	if (metric_evsel__has_pmu_siblings(metric_evlist, metric_evsel))
		return metric_evsel;

	for (int i = 0; expr->metric_events[i]; i++) {
		struct evsel *ev = expr->metric_events[i];

		if (metric_evsel__has_pmu_siblings(metric_evlist, ev))
			return ev;
	}
	return metric_evsel;
}

/* Does @metric_events already contain a metric equivalent to @expr? */
static bool metric_events__contains(struct rblist *metric_events, const struct metric_expr *expr)
{
	for (struct rb_node *nd = rb_first_cached(&metric_events->entries);
	     nd; nd = rb_next(nd)) {
		struct metric_event *me = container_of(nd, struct metric_event, nd);
		const struct metric_expr *pos;

		list_for_each_entry(pos, &me->head, nd) {
			int j;

			if (strcmp(pos->metric_name, expr->metric_name))
				continue;
			for (j = 0; pos->metric_events[j] && expr->metric_events[j]; j++) {
				if (pos->metric_events[j] != expr->metric_events[j])
					break;
			}
			if (!pos->metric_events[j] && !expr->metric_events[j])
				return true;
		}
	}
	return false;
}

static void evsel_matcher__mark_default(struct evsel_matcher *matcher, struct evsel *metric_evsel)
{
	struct counter_key key;
	bool fake = metric_evsel->pmu && perf_pmu__is_fake(metric_evsel->pmu);

	evsel_matcher__key(matcher, metric_evsel, &key);
	for (size_t i = 0; i < matcher->nr_entries; i++) {
		struct evsel_matcher_entry *entry = &matcher->entries[i];
		struct evsel *pos = entry->evsel;

		if (!counter_key__equal(&key, &entry->key, matcher->mode))
			continue;
		if ((key.formatless_config || entry->key.formatless_config) &&
		    !evsel_base_names_match(metric_evsel, pos))
			continue;
		if ((fake || (pos->pmu && perf_pmu__is_fake(pos->pmu))) &&
		    !evsel__shares_metric_id(metric_evsel, pos))
			continue;
		pos->default_metricgroup = true;
		if (metric_evsel->default_show_events)
			pos->default_show_events = true;
	}
	counter_key__exit(&key);
}

static int add_matching_metric_evlist(struct find_matching_metrics_args *args,
				      struct evlist *metric_evlist,
				      bool default_metricgroup)
{
	struct evlist *data_evlist = args->evlist;
	struct evsel *metric_evsel;
	bool any_matched = false;

	/*
	 * Metric expressions are associated with a metric leader event and
	 * computed for each PMU of the events led by it. Rather than share
	 * metric leaders between metrics, which may conflict, attach a copy of
	 * the expression to each such data event using the data events of its
	 * PMU.
	 */
	evlist__for_each_entry(metric_evlist, metric_evsel) {
		struct metric_event *metric_me =
			metricgroup__lookup(evlist__metric_events(metric_evlist),
					    metric_evsel,
					    /*create=*/false);
		struct metric_expr *expr;

		if (!metric_me || metric_me->evsel != metric_evsel)
			continue;

		list_for_each_entry(expr, &metric_me->head, nd) {
			struct evsel *leader =
				metric_expr__leader_evsel(metric_evlist, metric_evsel, expr);
			struct evsel *pos;

			evlist__for_each_entry(metric_evlist, pos) {
				struct evsel *data_evsel;
				struct metric_event *data_me;
				struct metric_expr *copy;

				if (pos != leader &&
				    (pos->metric_leader != leader ||
				     !evsel__shares_metric_id(pos, leader)))
					continue;

				data_evsel = evsel_matcher__find(&args->matcher, pos,
								 /*leader=*/NULL);
				if (!data_evsel)
					continue;

				copy = metric_expr__dup_for_data(args, metric_evlist, expr,
								 pos->pmu, data_evsel);
				if (!copy)
					continue;
				any_matched = true;
				if (metric_events__contains(evlist__metric_events(data_evlist),
							    copy)) {
					metric_expr__delete(copy);
					continue;
				}
				data_me = metricgroup__lookup(evlist__metric_events(data_evlist),
							      data_evsel, /*create=*/true);
				if (!data_me) {
					metric_expr__delete(copy);
					return -ENOMEM;
				}
				data_evsel->metric_leader = data_evsel;
				if (default_metricgroup && metric_me->is_default)
					data_me->is_default = true;
				list_add_tail(&copy->nd, &data_me->head);
				pr_debug("Found metric '%s' whose evsels match those in the perf data\n",
					 copy->metric_name);
			}
		}
	}

	if (default_metricgroup && any_matched) {
		/*
		 * Mark all recorded events counting the same thing as a Default
		 * metric event, including duplicates across groups, so
		 * perf_stat__skip_metric_event() hides unused duplicates while
		 * leaving unrelated events visible.
		 */
		evlist__for_each_entry(metric_evlist, metric_evsel)
			evsel_matcher__mark_default(&args->matcher, metric_evsel);
	}
	return 0;
}

static int find_matching_metrics_cb(const struct pmu_metric *pm,
				    const struct pmu_metrics_table *table __maybe_unused,
				    void *data)
{
	struct find_matching_metrics_args *args = data;
	struct evlist *metric_evlist = evlist__new();
	struct evsel *metric_evsel;
	bool found;
	int ret;

	if (!metric_evlist)
		return -ENOMEM;

	evlist__set_session(metric_evlist, evlist__session(args->evlist));
	evlist__set_env(metric_evlist, evlist__env(args->evlist));
	/*
	 * Event grouping doesn't affect the matching and avoids warnings about
	 * grouping constraints.
	 */
	ret = metricgroup__parse_groups(metric_evlist,
					/*pmu=*/"all",
					/*cputype_filter=*/false,
					pm->metric_name,
					/*metric_no_group=*/true,
					/*metric_no_merge=*/false,
					/*metric_no_threshold=*/true,
					/*user_requested_cpu_list=*/NULL,
					args->system_wide,
					/*hardware_aware_grouping=*/false);
	if (ret) {
		/* Metric parsing failed but continue the search. */
		ret = 0;
		goto out;
	}

	/*
	 * Skip metrics none of whose events were recorded. Copies of the
	 * metric for each PMU, such as on hybrid systems where only one core
	 * PMU's events may have been recorded, are only added if all their
	 * events match.
	 */
	found = false;
	evlist__for_each_entry(metric_evlist, metric_evsel) {
		if (evsel_matcher__find(&args->matcher, metric_evsel, /*leader=*/NULL)) {
			found = true;
			break;
		}
	}
	if (!found) {
		pr_debug("Skipping metric '%s' as no evsels are in the data\n", pm->metric_name);
		goto out;
	}

	ret = add_matching_metric_evlist(args, metric_evlist,
					 /*default_metricgroup=*/false);
out:
	evlist__put(metric_evlist);
	return ret;
}

/*
 * PMUs reconstructed from perf.data headers contain JSON events and format
 * definitions, but not sysfs-only events (such as Intel topdown-* or msr/tsc).
 * Seed missing aliases on from_env PMUs from the recorded events in @evlist so
 * metrics referencing them can be parsed and matched across architectures.
 */
static void seed_recorded_pmu_aliases(struct evlist *evlist)
{
	struct evsel *evsel;

	evlist__for_each_entry(evlist, evsel) {
		struct perf_pmu *pmu = evsel__find_pmu(evsel);
		const char *name = evsel->name;
		const char *slash, *end, *comma;
		struct strbuf terms = STRBUF_INIT;
		char *alias_name;
		bool valid = true;

		if (!pmu || !pmu->from_env || perf_pmu__kind(pmu) != PERF_PMU_KIND_PE ||
		    evsel->core.attr.type != pmu->type || !name)
			continue;

		slash = strchr(name, '/');
		if (!slash || (size_t)(slash - name) != strlen(pmu->name) ||
		    strncmp(name, pmu->name, slash - name))
			continue;

		end = strchr(slash + 1, '/');
		if (!end || end == slash + 1)
			continue;

		comma = memchr(slash + 1, ',', end - (slash + 1));
		if (comma) {
			/* Only allow trailing cpu= qualifiers, not config-altering terms. */
			for (const char *tok = comma + 1; tok < end; ) {
				const char *next = memchr(tok, ',', end - tok);
				const char *tok_end = next ?: end;

				if (tok_end - tok <= 4 || !strstarts(tok, "cpu=")) {
					valid = false;
					break;
				}
				tok = next ? next + 1 : end;
			}
		}
		if (!valid)
			continue;

		if (!comma)
			comma = end;
		if (comma == slash + 1 || memchr(slash + 1, '=', comma - (slash + 1)))
			continue;

		alias_name = strndup(slash + 1, comma - (slash + 1));
		if (!alias_name)
			continue;

		if (!perf_pmu__have_event(pmu, alias_name)) {
			strbuf_addf(&terms, "config=0x%llx",
				    (unsigned long long)evsel->core.attr.config);
			if (evsel->core.attr.config1)
				strbuf_addf(&terms, ",config1=0x%llx",
					    (unsigned long long)evsel->core.attr.config1);
			if (evsel->core.attr.config2)
				strbuf_addf(&terms, ",config2=0x%llx",
					    (unsigned long long)evsel->core.attr.config2);
			if (evsel->core.attr.config3)
				strbuf_addf(&terms, ",config3=0x%llx",
					    (unsigned long long)evsel->core.attr.config3);
			if (evsel->core.attr.config4)
				strbuf_addf(&terms, ",config4=0x%llx",
					    (unsigned long long)evsel->core.attr.config4);
			perf_pmu__add_alias(pmu, alias_name, terms.buf);
			strbuf_release(&terms);
		}
		free(alias_name);
	}
}

static int find_matching_metrics_args__init(struct find_matching_metrics_args *args,
					    struct evlist *evlist, bool system_wide,
					    bool match_grouping)
{
	args->evlist = evlist;
	args->system_wide = system_wide;
	seed_recorded_pmu_aliases(evlist);
	return evsel_matcher__init(&args->matcher, evlist, EVSEL_MATCH_RECORDED, match_grouping);
}

static void find_matching_metrics_args__exit(struct find_matching_metrics_args *args)
{
	evsel_matcher__exit(&args->matcher);
}

int metricgroup__add_matching_metrics(struct evlist *evlist, bool system_wide)
{
	struct perf_env *env = evlist__env(evlist) ?: host_env();
	struct find_matching_metrics_args args;
	int ret;

	/*
	 * The metrics are parsed without event grouping, so don't prefer
	 * recorded events by their grouping.
	 */
	ret = find_matching_metrics_args__init(&args, evlist, system_wide,
					       /*match_grouping=*/false);
	if (ret)
		goto out;

	ret = metricgroup__for_each_metric(perf_env__pmus(env), perf_env__metrics_table(env),
					   find_matching_metrics_cb, &args);
out:
	find_matching_metrics_args__exit(&args);
	return ret;
}

int metricgroup__add_matching_metric_groups(struct evlist *evlist,
					    const char *pmu,
					    bool cputype_filter,
					    const char *str,
					    bool metric_no_group,
					    bool metric_no_merge,
					    bool metric_no_threshold,
					    bool system_wide,
					    bool default_metricgroup)
{
	struct find_matching_metrics_args args;
	struct evlist *metric_evlist = NULL;
	int ret;

	ret = find_matching_metrics_args__init(&args, evlist, system_wide,
					       /*match_grouping=*/!metric_no_group);
	if (ret)
		goto out;

	metric_evlist = evlist__new();
	if (!metric_evlist) {
		ret = -ENOMEM;
		goto out;
	}
	evlist__set_session(metric_evlist, evlist__session(evlist));
	evlist__set_env(metric_evlist, evlist__env(evlist));

	ret = metricgroup__parse_groups(metric_evlist,
					pmu ?: "all",
					cputype_filter,
					str,
					metric_no_group,
					metric_no_merge,
					metric_no_threshold,
					/*user_requested_cpu_list=*/NULL,
					system_wide,
					/*hardware_aware_grouping=*/false);
	if (!ret) {
		ret = add_matching_metric_evlist(&args, metric_evlist,
						 default_metricgroup);
	}

out:
	evlist__put(metric_evlist);
	find_matching_metrics_args__exit(&args);
	return ret;
}

enum recorded_stat_opt {
	REC_STAT_OPT_IGNORE,
	REC_STAT_OPT_METRICS,
	REC_STAT_OPT_TRANSACTION,
	REC_STAT_OPT_SMI_COST,
	REC_STAT_OPT_TOPDOWN,
	REC_STAT_OPT_TD_LEVEL,
	REC_STAT_OPT_DETAILED,
	REC_STAT_OPT_NULL,
	REC_STAT_OPT_JSON_OUTPUT,
	REC_STAT_OPT_FIELD_SEPARATOR,
	REC_STAT_OPT_METRIC_ONLY,
	REC_STAT_OPT_METRIC_NO_GROUP,
	REC_STAT_OPT_METRIC_NO_MERGE,
	REC_STAT_OPT_METRIC_NO_THRESHOLD,
	REC_STAT_OPT_CPUTYPE,
	REC_STAT_OPT_PMU_FILTER,
	REC_STAT_OPT_EVENT,
	REC_STAT_OPT_IOSTAT,
};

struct recorded_stat_long_opt {
	const char *name;
	enum recorded_stat_opt id;
	bool takes_arg;
	bool no_neg;
};

/*
 * Mirrors stat_options[] in builtin-stat.c so HEADER_CMDLINE scanning accepts
 * unambiguous long-option prefix abbreviations and --no-* negations matching
 * parse_options() without calling exit() on untrusted perf.data input.
 */
static const struct recorded_stat_long_opt recorded_stat_long_opts[] = {
	{ "transaction",         REC_STAT_OPT_TRANSACTION,         false, false },
	{ "event",               REC_STAT_OPT_EVENT,               true,  true  },
	{ "filter",              REC_STAT_OPT_IGNORE,              true,  false },
	{ "no-inherit",          REC_STAT_OPT_IGNORE,              false, false },
	{ "pid",                 REC_STAT_OPT_IGNORE,              true,  false },
	{ "tid",                 REC_STAT_OPT_IGNORE,              true,  false },
	{ "bpf-prog",            REC_STAT_OPT_IGNORE,              true,  false },
	{ "bpf-counters",        REC_STAT_OPT_IGNORE,              false, false },
	{ "bpf-attr-map",        REC_STAT_OPT_IGNORE,              true,  false },
	{ "all-cpus",            REC_STAT_OPT_IGNORE,              false, false },
	{ "scale",               REC_STAT_OPT_IGNORE,              false, false },
	{ "verbose",             REC_STAT_OPT_IGNORE,              false, false },
	{ "repeat",              REC_STAT_OPT_IGNORE,              true,  false },
	{ "table",               REC_STAT_OPT_IGNORE,              false, false },
	{ "null",                REC_STAT_OPT_NULL,                false, false },
	{ "hide-zero-events",    REC_STAT_OPT_IGNORE,              false, false },
	{ "detailed",            REC_STAT_OPT_DETAILED,            false, false },
	{ "sync",                REC_STAT_OPT_IGNORE,              false, false },
	{ "big-num",             REC_STAT_OPT_IGNORE,              false, false },
	{ "cpu",                 REC_STAT_OPT_IGNORE,              true,  false },
	{ "no-aggr",             REC_STAT_OPT_IGNORE,              false, false },
	{ "no-merge",            REC_STAT_OPT_IGNORE,              false, false },
	{ "hybrid-merge",        REC_STAT_OPT_IGNORE,              false, false },
	{ "field-separator",     REC_STAT_OPT_FIELD_SEPARATOR,     true,  false },
	{ "json-output",         REC_STAT_OPT_JSON_OUTPUT,         false, false },
	{ "cgroup",              REC_STAT_OPT_IGNORE,              true,  true  },
	{ "for-each-cgroup",     REC_STAT_OPT_IGNORE,              true,  false },
	{ "output",              REC_STAT_OPT_IGNORE,              true,  false },
	{ "append",              REC_STAT_OPT_IGNORE,              false, false },
	{ "log-fd",              REC_STAT_OPT_IGNORE,              true,  false },
	{ "pre",                 REC_STAT_OPT_IGNORE,              true,  false },
	{ "post",                REC_STAT_OPT_IGNORE,              true,  false },
	{ "interval-print",      REC_STAT_OPT_IGNORE,              true,  false },
	{ "interval-count",      REC_STAT_OPT_IGNORE,              true,  false },
	{ "interval-clear",      REC_STAT_OPT_IGNORE,              false, false },
	{ "timeout",             REC_STAT_OPT_IGNORE,              true,  false },
	{ "per-socket",          REC_STAT_OPT_IGNORE,              false, false },
	{ "per-die",             REC_STAT_OPT_IGNORE,              false, false },
	{ "per-cluster",         REC_STAT_OPT_IGNORE,              false, false },
	{ "per-cache",           REC_STAT_OPT_IGNORE,              false, false },
	{ "per-core",            REC_STAT_OPT_IGNORE,              false, false },
	{ "per-thread",          REC_STAT_OPT_IGNORE,              false, false },
	{ "per-node",            REC_STAT_OPT_IGNORE,              false, false },
	{ "delay",               REC_STAT_OPT_IGNORE,              true,  false },
	{ "metric-only",         REC_STAT_OPT_METRIC_ONLY,         false, false },
	{ "metric-no-group",     REC_STAT_OPT_METRIC_NO_GROUP,     false, false },
	{ "metric-no-merge",     REC_STAT_OPT_METRIC_NO_MERGE,     false, false },
	{ "metric-no-threshold", REC_STAT_OPT_METRIC_NO_THRESHOLD, false, false },
	{ "topdown",             REC_STAT_OPT_TOPDOWN,             false, false },
	{ "record-tpebs",        REC_STAT_OPT_IGNORE,              false, false },
	{ "tpebs-mode",          REC_STAT_OPT_IGNORE,              true,  false },
	{ "td-level",            REC_STAT_OPT_TD_LEVEL,            true,  false },
	{ "smi-cost",            REC_STAT_OPT_SMI_COST,            false, false },
	{ "metrics",             REC_STAT_OPT_METRICS,             true,  true  },
	{ "all-metrics",         REC_STAT_OPT_IGNORE,              false, false },
	{ "all-kernel",          REC_STAT_OPT_IGNORE,              false, false },
	{ "all-user",            REC_STAT_OPT_IGNORE,              false, false },
	{ "percore-show-thread", REC_STAT_OPT_IGNORE,              false, false },
	{ "summary",             REC_STAT_OPT_IGNORE,              false, false },
	{ "no-csv-summary",      REC_STAT_OPT_IGNORE,              false, false },
	{ "quiet",               REC_STAT_OPT_IGNORE,              false, false },
	{ "affinity",            REC_STAT_OPT_IGNORE,              false, false },
	{ "cputype",             REC_STAT_OPT_CPUTYPE,             true,  false },
	{ "pmu-filter",          REC_STAT_OPT_PMU_FILTER,          true,  false },
	{ "pfm-events",          REC_STAT_OPT_EVENT,               true,  false },
	{ "control",             REC_STAT_OPT_IGNORE,              true,  false },
	{ "iostat",              REC_STAT_OPT_IOSTAT,              false, false },
};

static const struct recorded_stat_long_opt *
match_recorded_stat_long_opt(const char *arg, const char **opt_val, bool *unset)
{
	const char *opt_name = arg + 2;
	const char *eq = strchr(opt_name, '=');
	size_t name_len = eq ? (size_t)(eq - opt_name) : strlen(opt_name);
	const struct recorded_stat_long_opt *abbrev = NULL;
	bool abbrev_unset = false;
	bool ambiguous = false;

	*opt_val = eq ? eq + 1 : NULL;
	*unset = false;

	if (!name_len)
		return NULL;

	for (size_t i = 0; i < ARRAY_SIZE(recorded_stat_long_opts); i++) {
		const struct recorded_stat_long_opt *opt = &recorded_stat_long_opts[i];
		size_t long_len = strlen(opt->name);

		if (long_len == name_len && !strncmp(opt->name, opt_name, name_len))
			return opt;

		if (!eq && !opt->no_neg && strstarts(opt->name, "no-")) {
			const char *pos = opt->name + 3;
			size_t pos_len = long_len - 3;

			if (pos_len == name_len && !strncmp(pos, opt_name, name_len)) {
				*unset = true;
				return opt;
			}
			if (name_len < pos_len && !strncmp(pos, opt_name, name_len)) {
				if (abbrev)
					ambiguous = true;
				abbrev = opt;
				abbrev_unset = true;
				continue;
			}
		}

		if (name_len < long_len && !strncmp(opt->name, opt_name, name_len)) {
			if (abbrev)
				ambiguous = true;
			abbrev = opt;
			abbrev_unset = false;
			continue;
		}

		if (!eq && !opt->no_neg && name_len > 3 && !strncmp(opt_name, "no-", 3)) {
			const char *neg_name = opt_name + 3;
			size_t neg_len = name_len - 3;

			if (long_len == neg_len && !strncmp(opt->name, neg_name, neg_len)) {
				*unset = true;
				return opt;
			}
			if (neg_len < long_len && !strncmp(opt->name, neg_name, neg_len)) {
				if (abbrev)
					ambiguous = true;
				abbrev = opt;
				abbrev_unset = true;
			}
		}
	}

	if (ambiguous || !abbrev)
		return NULL;

	*unset = abbrev_unset;
	return abbrev;
}

static void append_recorded_metric_str(struct strbuf *rec_metrics, const char *m_arg)
{
	if (!m_arg || !m_arg[0])
		return;
	if (rec_metrics->len)
		strbuf_addch(rec_metrics, ',');
	strbuf_addstr(rec_metrics, m_arg);
}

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
				       bool *metric_only)
{
	struct perf_env *env = evlist__env(evlist) ?: host_env();
	struct perf_pmus *pmus = perf_env__pmus(env);
	const char **argv = env->cmdline_argv;
	int argc = env->nr_cmdline;
	struct strbuf rec_metrics = STRBUF_INIT;
	const char *rec_pmu_filter = NULL;
	bool rec_cputype_filter = false;
	bool rec_transaction = false, rec_smi = false, rec_topdown = false;
	bool rec_null = false, has_events = false, had_rec_metrics = false;
	bool rec_metric_only = false, rec_force_metric_only = false;
	bool rec_csv = false, rec_json = false;
	bool rec_no_group = metric_no_group;
	bool rec_no_merge = metric_no_merge;
	bool rec_no_threshold = metric_no_threshold;
	bool seen_record = false;
	unsigned int rec_td_level = 0;
	int rec_detailed = 0;

	if (metrics) {
		metricgroup__add_matching_metric_groups(evlist, pmu_filter,
							cputype_filter, metrics,
							metric_no_group,
							metric_no_merge,
							metric_no_threshold,
							system_wide,
							/*default_metricgroup=*/false);
		if (all_metrics)
			metricgroup__add_matching_metrics(evlist, system_wide);
		return;
	}

	if (!argv || argc < 2 || strcmp(argv[1], "stat")) {
		if (all_metrics)
			metricgroup__add_matching_metrics(evlist, system_wide);
		return;
	}

	/*
	 * Scan recorded HEADER_CMDLINE directly rather than calling
	 * parse_options(), which calls exit() on unknown or invalid options
	 * from other perf versions or untrusted perf.data files.
	 */
	for (int i = 2; i < argc && argv[i]; i++) {
		const struct recorded_stat_long_opt *opt;
		const char *arg = argv[i];
		const char *opt_val = NULL;
		bool unset = false;

		if (!strcmp(arg, "--"))
			break;

		if (arg[0] != '-') {
			if (!seen_record && strlen(arg) > 2 && strstarts("record", arg)) {
				seen_record = true;
				continue;
			}
			break;
		}

		if (arg[1] != '-') {
			for (const char *p = arg + 1; *p; p++) {
				if (*p == 'd') {
					rec_detailed++;
				} else if (*p == 'T') {
					rec_transaction = true;
				} else if (*p == 'n') {
					rec_null = true;
				} else if (*p == 'j') {
					rec_json = true;
				} else if (*p == 'x') {
					rec_csv = true;
					if (!p[1])
						i++;
					break;
				} else if (*p == 'e') {
					has_events = true;
					if (!p[1])
						i++;
					break;
				} else if (*p == 'M') {
					const char *m_arg = p[1] ? p + 1 : NULL;

					if (!m_arg && i + 1 < argc)
						m_arg = argv[++i];
					append_recorded_metric_str(&rec_metrics, m_arg);
					break;
				} else if (strchr("ptbrCGoID", *p)) {
					if (!p[1])
						i++;
					break;
				}
			}
			continue;
		}

		opt = match_recorded_stat_long_opt(arg, &opt_val, &unset);
		if (!opt)
			continue;

		if (opt->takes_arg && !unset && !opt_val && i + 1 < argc)
			opt_val = argv[++i];

		switch (opt->id) {
		case REC_STAT_OPT_METRICS:
			append_recorded_metric_str(&rec_metrics, opt_val);
			break;
		case REC_STAT_OPT_TRANSACTION:
			rec_transaction = !unset;
			break;
		case REC_STAT_OPT_SMI_COST:
			rec_smi = !unset;
			break;
		case REC_STAT_OPT_TOPDOWN:
			rec_topdown = !unset;
			break;
		case REC_STAT_OPT_TD_LEVEL:
			if (unset) {
				rec_td_level = 0;
			} else if (opt_val && isdigit((unsigned char)*opt_val)) {
				char *endptr = NULL;
				unsigned long val;

				errno = 0;
				val = strtoul(opt_val, &endptr, 10);
				if (!errno && endptr && *endptr == '\0' && val <= 9)
					rec_td_level = (unsigned int)val;
			}
			break;
		case REC_STAT_OPT_DETAILED:
			rec_detailed = unset ? 0 : rec_detailed + 1;
			break;
		case REC_STAT_OPT_NULL:
			rec_null = !unset;
			break;
		case REC_STAT_OPT_JSON_OUTPUT:
			rec_json = !unset;
			break;
		case REC_STAT_OPT_FIELD_SEPARATOR:
			rec_csv = !unset;
			break;
		case REC_STAT_OPT_METRIC_ONLY:
			rec_metric_only = !unset;
			rec_force_metric_only = true;
			break;
		case REC_STAT_OPT_METRIC_NO_GROUP:
			rec_no_group = !unset;
			break;
		case REC_STAT_OPT_METRIC_NO_MERGE:
			rec_no_merge = !unset;
			break;
		case REC_STAT_OPT_METRIC_NO_THRESHOLD:
			rec_no_threshold = !unset;
			break;
		case REC_STAT_OPT_CPUTYPE:
			if (!unset && opt_val) {
				const struct perf_pmu *pmu =
					perf_pmus__pmu_for_pmu_filter(pmus, opt_val);

				rec_pmu_filter = pmu ? pmu->name : opt_val;
				rec_cputype_filter = true;
			}
			break;
		case REC_STAT_OPT_PMU_FILTER:
			if (!unset) {
				rec_pmu_filter = opt_val;
				rec_cputype_filter = false;
			}
			break;
		case REC_STAT_OPT_EVENT:
		case REC_STAT_OPT_IOSTAT:
			if (!unset)
				has_events = true;
			break;
		case REC_STAT_OPT_IGNORE:
		default:
			break;
		}
	}

	if (!pmu_filter && rec_pmu_filter) {
		pmu_filter = rec_pmu_filter;
		cputype_filter = rec_cputype_filter;
	}

	if (rec_force_metric_only && metric_only)
		*metric_only = rec_metric_only;

	if (rec_csv || (rec_metric_only && rec_json))
		rec_no_threshold = true;

	if (rec_metrics.len) {
		had_rec_metrics = true;
		metricgroup__add_matching_metric_groups(evlist, pmu_filter,
							cputype_filter, rec_metrics.buf,
							rec_no_group, rec_no_merge,
							rec_no_threshold, system_wide,
							/*default_metricgroup=*/false);
	}
	strbuf_release(&rec_metrics);

	if (rec_null)
		goto out_all_metrics;

	if (rec_transaction) {
		if (!all_metrics) {
			metricgroup__add_matching_metric_groups(evlist, pmu_filter,
								cputype_filter, "transaction",
								rec_no_group, rec_no_merge,
								rec_no_threshold, system_wide,
								/*default_metricgroup=*/false);
		}
	} else if (rec_smi) {
		if (metric_only && !rec_force_metric_only && !all_metrics)
			*metric_only = true;
		if (!all_metrics) {
			metricgroup__add_matching_metric_groups(evlist, pmu_filter,
								cputype_filter, "smi",
								rec_no_group, rec_no_merge,
								rec_no_threshold, system_wide,
								/*default_metricgroup=*/false);
		}
	} else if (rec_topdown) {
		char str[] = "TopdownL1";

		if (metric_only && !rec_force_metric_only && !all_metrics)
			*metric_only = true;
		if (!rec_td_level || rec_td_level > 9)
			rec_td_level = 1;
		str[8] = rec_td_level + '0';
		if (!all_metrics) {
			metricgroup__add_matching_metric_groups(evlist, pmu_filter,
								cputype_filter, str,
								/*metric_no_group=*/false,
								/*metric_no_merge=*/false,
								/*metric_no_threshold=*/true,
								system_wide,
								/*default_metricgroup=*/false);
		}
	} else if (!has_events && !had_rec_metrics) {
		static const char * const default_names[] = {
			"Default", "Default2", "Default3", "Default4",
		};
		struct evsel *evsel;

		if (default_metricgroup) {
			evlist__for_each_entry(evlist, evsel) {
				if (!evsel__match(evsel, HARDWARE, HW_CPU_CYCLES))
					evsel->skippable = true;
			}
		}
		for (size_t i = 0; !all_metrics && i < ARRAY_SIZE(default_names); i++) {
			if ((int)i > rec_detailed)
				break;
			if (!metricgroup__has_metric_or_groups(pmus, pmu_filter ?: "all",
							       default_names[i]))
				continue;
			metricgroup__add_matching_metric_groups(evlist, pmu_filter,
								cputype_filter,
								default_names[i],
								/*metric_no_group=*/false,
								/*metric_no_merge=*/false,
								/*metric_no_threshold=*/true,
								system_wide,
								default_metricgroup);
		}
	}

out_all_metrics:
	if (all_metrics)
		metricgroup__add_matching_metrics(evlist, system_wide);
}

static int append_metric_id_cb(const char *metric_id, void *data)
{
	struct strbuf *sb = data;

	/*
	 * Stop after the first, the metric-id of a parsed metric event is its
	 * first identifier.
	 */
	return strbuf_addstr(sb, metric_id) ?: 1;
}

/*
 * The metric events are parsed with a metric-id holding the identifier used in
 * the metric expression. If the evsel name is just the parsed event, which
 * contains the encoded metric-id, use the metric-id to give a more friendly
 * display version.
 */
static int set_metric_event_names(struct evlist *perf_evlist, const char *modifier)
{
	struct evsel *ev;
	struct strbuf sb = STRBUF_INIT;
	char *cur;
	int ret = 0;

	evlist__for_each_entry(perf_evlist, ev) {
		bool has_slash = false;

		if (!ev->name || !strstr(ev->name, "metric-id="))
			continue;

		ret = strbuf_setlen(&sb, 0);
		if (ret)
			break;

		ret = evsel__for_each_metric_id(ev, append_metric_id_cb, &sb);
		if (ret < 0)
			break;
		if (ret == 0)
			continue;
		ret = 0;

		zfree(&ev->name);
		for (cur = strchr(sb.buf, '@') ; cur; cur = strchr(++cur, '@')) {
			*cur = '/';
			has_slash = true;
		}

		if (modifier) {
			if (!has_slash && !strchr(sb.buf, ':')) {
				ret = strbuf_addch(&sb, ':');
				if (ret)
					break;
			}
			ret = strbuf_addstr(&sb, modifier);
			if (ret)
				break;
		}
		ev->name = strdup(sb.buf);
		if (!ev->name) {
			ret = -ENOMEM;
			break;
		}
	}
	strbuf_release(&sb);
	return ret;
}

static int metricgroup__build_event_string(struct strbuf *events,
					   const struct expr_parse_ctx *ctx,
					   const char *modifier,
					   bool group_events)
{
	struct hashmap_entry *cur;
	size_t bkt;
	bool no_group = true, has_tool_events = false;
	bool tool_events[TOOL_PMU__EVENT_MAX] = {false};
	int ret = 0;

#define RETURN_IF_NON_ZERO(x) do { if (x) return x; } while (0)

	hashmap__for_each_entry(ctx->ids, cur, bkt) {
		const char *sep, *rsep, *id = cur->pkey;
		enum tool_pmu_event ev;

		pr_debug("found event %s\n", id);

		/* Always move tool events outside of the group. */
		ev = tool_pmu__str_to_event_for_env(id, ctx->sctx.env);
		if (ev != TOOL_PMU__EVENT_NONE) {
			has_tool_events = true;
			tool_events[ev] = true;
			continue;
		}
		/* Separate events with commas and open the group if necessary. */
		if (no_group) {
			if (group_events) {
				ret = strbuf_addch(events, '{');
				RETURN_IF_NON_ZERO(ret);
			}

			no_group = false;
		} else {
			ret = strbuf_addch(events, ',');
			RETURN_IF_NON_ZERO(ret);
		}
		/*
		 * Encode the ID as an event string. Add a qualifier for
		 * metric_id that is the original name except with characters
		 * that parse-events can't parse replaced. For example,
		 * 'msr@tsc@' gets added as msr/tsc,metric-id=msr!3tsc!3/
		 */
		sep = strchr(id, '@');
		if (sep != NULL) {
			ret = strbuf_add(events, id, sep - id);
			RETURN_IF_NON_ZERO(ret);
			ret = strbuf_addch(events, '/');
			RETURN_IF_NON_ZERO(ret);
			rsep = strrchr(sep, '@');
			ret = strbuf_add(events, sep + 1, rsep - sep - 1);
			RETURN_IF_NON_ZERO(ret);
			ret = strbuf_addstr(events, ",metric-id=");
			RETURN_IF_NON_ZERO(ret);
			sep = rsep;
		} else {
			sep = strchr(id, ':');
			if (sep != NULL) {
				ret = strbuf_add(events, id, sep - id);
				RETURN_IF_NON_ZERO(ret);
			} else {
				ret = strbuf_addstr(events, id);
				RETURN_IF_NON_ZERO(ret);
			}
			ret = strbuf_addstr(events, "/metric-id=");
			RETURN_IF_NON_ZERO(ret);
		}
		ret = parse_events__encode_metric_id(events, id);
		RETURN_IF_NON_ZERO(ret);
		ret = strbuf_addstr(events, "/");
		RETURN_IF_NON_ZERO(ret);

		if (sep != NULL) {
			ret = strbuf_addstr(events, sep + 1);
			RETURN_IF_NON_ZERO(ret);
		}
		if (modifier) {
			ret = strbuf_addstr(events, modifier);
			RETURN_IF_NON_ZERO(ret);
		}
	}
	if (!no_group && group_events) {
		ret = strbuf_addf(events, "}:W");
		RETURN_IF_NON_ZERO(ret);
	}
	if (has_tool_events) {
		int i;

		tool_pmu__for_each_event(i) {
			if (tool_events[i]) {
				const char *tool_name =
					tool_pmu__event_to_str_for_env(i, ctx->sctx.env);

				if (!no_group) {
					ret = strbuf_addch(events, ',');
					RETURN_IF_NON_ZERO(ret);
				}
				no_group = false;
				ret = strbuf_addstr(events, tool_name);
				RETURN_IF_NON_ZERO(ret);
			}
		}
	}

	return ret;
#undef RETURN_IF_NON_ZERO
}

int __weak arch_get_runtimeparam(const struct pmu_metric *pm __maybe_unused)
{
	return 1;
}

/*
 * A singly linked list on the stack of the names of metrics being
 * processed. Used to identify recursion.
 */
struct visited_metric {
	const char *name;
	const struct visited_metric *parent;
};

struct metricgroup_add_iter_data {
	struct list_head *metric_list;
	const char *pmu;
	const char *metric_name;
	const char *modifier;
	int *ret;
	bool *has_match;
	bool metric_no_group;
	bool metric_no_threshold;
	const char *user_requested_cpu_list;
	bool system_wide;
	struct metric *root_metric;
	const struct visited_metric *visited;
	const struct pmu_metrics_table *table;
};

static int add_metric(struct list_head *metric_list,
		      struct perf_pmus *pmus,
		      const struct pmu_metric *pm,
		      const char *modifier,
		      bool metric_no_group,
		      bool metric_no_threshold,
		      const char *user_requested_cpu_list,
		      bool system_wide,
		      bool fake_pmu,
		      struct metric *root_metric,
		      const struct visited_metric *visited,
		      const struct pmu_metrics_table *table);

static int metricgroup__find_metric_callback(const struct pmu_metric *pm,
					     const struct pmu_metrics_table *table  __maybe_unused,
					     void *vdata)
{
	struct pmu_metric *copied_pm = vdata;

	memcpy(copied_pm, pm, sizeof(*pm));
	return 0;
}

/**
 * resolve_metric - Locate metrics within the root metric and recursively add
 *                    references to them.
 * @metric_list: The list the metric is added to.
 * @pmus: The PMUs collection for resolving referenced metrics.
 * @pmu: The PMU name to resolve metrics on, or "all" for all PMUs.
 * @modifier: if non-null event modifiers like "u".
 * @metric_no_group: Should events written to events be grouped "{}" or
 *                   global. Grouping is the default but due to multiplexing the
 *                   user may override.
 * @user_requested_cpu_list: Command line specified CPUs to record on.
 * @system_wide: Are events for all processes recorded.
 * @fake_pmu: Are PMUs and events being faked for testing?
 * @root_metric: Metrics may reference other metrics to form a tree. In this
 *               case the root_metric holds all the IDs and a list of referenced
 *               metrics. When adding a root this argument is NULL.
 * @visited: A singly linked list of metric names being added that is used to
 *           detect recursion.
 * @table: The table that is searched for metrics, most commonly the table for the
 *       architecture perf is running upon.
 */
static int resolve_metric(struct list_head *metric_list,
			  struct perf_pmus *pmus,
			  struct perf_pmu *pmu,
			  const char *modifier,
			  bool metric_no_group,
			  bool metric_no_threshold,
			  const char *user_requested_cpu_list,
			  bool system_wide,
			  bool fake_pmu,
			  struct metric *root_metric,
			  const struct visited_metric *visited,
			  const struct pmu_metrics_table *table)
{
	struct hashmap_entry *cur;
	size_t bkt;
	struct to_resolve {
		/* The metric to resolve. */
		struct pmu_metric pm;
		/*
		 * The key in the IDs map, this may differ from in case,
		 * etc. from pm->metric_name.
		 */
		const char *key;
	} *pending = NULL;
	int i, ret = 0, pending_cnt = 0;

	/*
	 * Iterate all the parsed IDs and if there's a matching metric and it to
	 * the pending array.
	 */
	hashmap__for_each_entry(root_metric->pctx->ids, cur, bkt) {
		struct pmu_metric pm;

		if (pmu_metrics_table__find_metric(table, pmu, cur->pkey,
						   metricgroup__find_metric_callback,
						   &pm) != PMU_METRICS__NOT_FOUND) {
			struct to_resolve *new_pending;

			new_pending = realloc(pending,
					      (pending_cnt + 1) * sizeof(struct to_resolve));
			if (!new_pending) {
				free(pending);
				return -ENOMEM;
			}
			pending = new_pending;

			memcpy(&pending[pending_cnt].pm, &pm, sizeof(pm));
			pending[pending_cnt].key = cur->pkey;
			pending_cnt++;
		}
	}

	/* Remove the metric IDs from the context. */
	for (i = 0; i < pending_cnt; i++)
		expr__del_id(root_metric->pctx, pending[i].key);

	/*
	 * Recursively add all the metrics, IDs are added to the root metric's
	 * context.
	 */
	for (i = 0; i < pending_cnt; i++) {
		ret = add_metric(metric_list, pmus, &pending[i].pm, modifier, metric_no_group,
				 metric_no_threshold, user_requested_cpu_list, system_wide,
				 fake_pmu, root_metric, visited, table);
		if (ret)
			break;
	}

	free(pending);
	return ret;
}

/**
 * __add_metric - Add a metric to metric_list.
 * @metric_list: The list the metric is added to.
 * @pmus: The PMUs collection for resolving referenced metrics.
 * @pm: The pmu_metric containing the metric to be added.
 * @modifier: if non-null event modifiers like "u".
 * @metric_no_group: Should events written to events be grouped "{}" or
 *                   global. Grouping is the default but due to multiplexing the
 *                   user may override.
 * @metric_no_threshold: Should threshold expressions be ignored?
 * @runtime: A special argument for the parser only known at runtime.
 * @user_requested_cpu_list: Command line specified CPUs to record on.
 * @system_wide: Are events for all processes recorded.
 * @fake_pmu: Are PMUs and events being faked for testing?
 * @root_metric: Metrics may reference other metrics to form a tree. In this
 *               case the root_metric holds all the IDs and a list of referenced
 *               metrics. When adding a root this argument is NULL.
 * @visited: A singly linked list of metric names being added that is used to
 *           detect recursion.
 * @table: The table that is searched for metrics, most commonly the table for the
 *       architecture perf is running upon.
 */
static int __add_metric(struct list_head *metric_list,
			struct perf_pmus *pmus,
			const struct pmu_metric *pm,
			const char *modifier,
			bool metric_no_group,
			bool metric_no_threshold,
			int runtime,
			const char *user_requested_cpu_list,
			bool system_wide,
			bool fake_pmu,
			struct metric *root_metric,
			const struct visited_metric *visited,
			const struct pmu_metrics_table *table)
{
	const struct visited_metric *vm;
	int ret;
	bool is_root = !root_metric;
	const char *expr;
	struct visited_metric visited_node = {
		.name = pm->metric_name,
		.parent = visited,
	};

	for (vm = visited; vm; vm = vm->parent) {
		if (!strcmp(pm->metric_name, vm->name)) {
			pr_err("failed: recursion detected for %s\n", pm->metric_name);
			return -1;
		}
	}

	if (is_root) {
		/*
		 * This metric is the root of a tree and may reference other
		 * metrics that are added recursively.
		 */
		root_metric = metric__new(pm, pmus ? pmus->env : NULL, modifier,
					  metric_no_group, metric_no_threshold,
					  runtime, user_requested_cpu_list, system_wide, fake_pmu);
		if (!root_metric)
			return -ENOMEM;

	} else {
		struct metric_ref *new_refs;
		int cnt = 0;

		/*
		 * This metric was referenced in a metric higher in the
		 * tree. Check if the same metric is already resolved in the
		 * metric_refs list.
		 */
		if (root_metric->metric_refs) {
			for (; root_metric->metric_refs[cnt].metric_name; cnt++) {
				if (!strcmp(pm->metric_name,
					    root_metric->metric_refs[cnt].metric_name))
					return 0;
			}
		}

		/* Create reference. Need space for the entry and the terminator. */
		new_refs = realloc(root_metric->metric_refs,
				   (cnt + 2) * sizeof(struct metric_ref));
		if (!new_refs)
			return -ENOMEM;
		root_metric->metric_refs = new_refs;

		/*
		 * Intentionally passing just const char pointers,
		 * from 'pe' object, so they never go away. We don't
		 * need to change them, so there's no need to create
		 * our own copy.
		 */
		root_metric->metric_refs[cnt].metric_name = pm->metric_name;
		root_metric->metric_refs[cnt].metric_expr = pm->metric_expr;

		/* Null terminate array. */
		root_metric->metric_refs[cnt+1].metric_name = NULL;
		root_metric->metric_refs[cnt+1].metric_expr = NULL;
	}

	/*
	 * For both the parent and referenced metrics, we parse
	 * all the metric's IDs and add it to the root context.
	 */
	ret = 0;
	expr = pm->metric_expr;
	if (is_root && pm->metric_threshold) {
		/*
		 * Threshold expressions are built off the actual metric. Switch
		 * to use that in case of additional necessary events. Change
		 * the visited node name to avoid this being flagged as
		 * recursion. If the threshold events are disabled, just use the
		 * metric's name as a reference. This allows metric threshold
		 * computation if there are sufficient events.
		 */
		assert(strstr(pm->metric_threshold, pm->metric_name));
		expr = metric_no_threshold ? pm->metric_name : pm->metric_threshold;
		visited_node.name = "__threshold__";
	}

	ret = expr__find_ids(expr, NULL, root_metric->pctx);

	if (!ret) {
		/* Resolve referenced metrics. */
		struct perf_pmu *pmu;

		if (pm->pmu && pm->pmu[0] != '\0')
			pmu = perf_pmus__find(pmus, pm->pmu);
		else
			pmu = perf_pmus__scan_core(pmus, /*pmu=*/NULL);

		ret = resolve_metric(metric_list, pmus, pmu, modifier, metric_no_group,
				     metric_no_threshold, user_requested_cpu_list,
				     system_wide, fake_pmu, root_metric, &visited_node,
				     table);
	}
	if (ret) {
		if (is_root)
			metric__free(root_metric);

	} else if (is_root)
		list_add(&root_metric->nd, metric_list);

	return ret;
}

static int add_metric(struct list_head *metric_list,
		      struct perf_pmus *pmus,
		      const struct pmu_metric *pm,
		      const char *modifier,
		      bool metric_no_group,
		      bool metric_no_threshold,
		      const char *user_requested_cpu_list,
		      bool system_wide,
		      bool fake_pmu,
		      struct metric *root_metric,
		      const struct visited_metric *visited,
		      const struct pmu_metrics_table *table)
{
	int ret = 0;

	pr_debug("metric expr %s for %s\n", pm->metric_expr, pm->metric_name);

	if (!strstr(pm->metric_expr, "?")) {
		ret = __add_metric(metric_list, pmus, pm, modifier, metric_no_group,
				   metric_no_threshold, 0, user_requested_cpu_list,
				   system_wide, fake_pmu, root_metric, visited, table);
	} else {
		int j, count;

		count = arch_get_runtimeparam(pm);

		/* This loop is added to create multiple
		 * events depend on count value and add
		 * those events to metric_list.
		 */

		for (j = 0; j < count && !ret; j++)
			ret = __add_metric(metric_list, pmus, pm, modifier, metric_no_group,
					   metric_no_threshold, j, user_requested_cpu_list,
					   system_wide, fake_pmu, root_metric, visited, table);
	}

	return ret;
}

/**
 * metric_list_cmp - list_sort comparator that sorts metrics with more events to
 *                   the front. tool events are excluded from the count.
 */
static int metric_list_cmp(void *priv __maybe_unused, const struct list_head *l,
			   const struct list_head *r)
{
	const struct metric *left = container_of(l, struct metric, nd);
	const struct metric *right = container_of(r, struct metric, nd);
	struct expr_id_data *data;
	int i, left_count, right_count;

	left_count = hashmap__size(left->pctx->ids);
	tool_pmu__for_each_event(i) {
		const char *name = tool_pmu__event_to_str_for_env(i, left->pctx->sctx.env);

		if (name && !expr__get_id(left->pctx, name, &data))
			left_count--;
	}

	right_count = hashmap__size(right->pctx->ids);
	tool_pmu__for_each_event(i) {
		const char *name = tool_pmu__event_to_str_for_env(i, right->pctx->sctx.env);

		if (name && !expr__get_id(right->pctx, name, &data))
			right_count--;
	}

	return right_count - left_count;
}

/**
 * default_metricgroup_cmp - Implements complex key for the Default metricgroup
 *			     that first sorts by default_metricgroup_name, then
 *			     metric_name.
 */
static int default_metricgroup_cmp(void *priv __maybe_unused,
				   const struct list_head *l,
				   const struct list_head *r)
{
	const struct metric *left = container_of(l, struct metric, nd);
	const struct metric *right = container_of(r, struct metric, nd);
	int diff = strcmp(right->default_metricgroup_name, left->default_metricgroup_name);

	if (diff)
		return diff;

	return strcmp(right->metric_name, left->metric_name);
}

struct metricgroup__add_metric_data {
	struct list_head *list;
	struct perf_pmus *pmus;
	const char *pmu;
	const char *metric_name;
	const char *modifier;
	const char *user_requested_cpu_list;
	bool metric_no_group;
	bool metric_no_threshold;
	bool system_wide;
	bool fake_pmu;
	bool has_match;
};

static int metricgroup__add_metric_callback(const struct pmu_metric *pm,
					    const struct pmu_metrics_table *table,
					    void *vdata)
{
	struct metricgroup__add_metric_data *data = vdata;
	int ret = 0;

	if (pm->metric_expr && match_pm_metric_or_groups(data->pmus, pm, data->pmu,
							 data->metric_name)) {
		bool metric_no_group = data->metric_no_group ||
			match_metric_or_groups(pm->metricgroup_no_group, data->metric_name);

		data->has_match = true;
		ret = add_metric(data->list, data->pmus, pm, data->modifier, metric_no_group,
				 data->metric_no_threshold, data->user_requested_cpu_list,
				 data->system_wide, data->fake_pmu, /*root_metric=*/NULL,
				 /*visited_metrics=*/NULL, table);
	}
	return ret;
}

/**
 * metricgroup__add_metric - Find and add a metric, or a metric group.
 * @pmus: The PMUs collection for resolving PMU names and referenced metrics.
 * @pmu: The PMU name to search for metrics on, or "all" for all PMUs.
 * @metric_name: The name of the metric or metric group. For example, "IPC"
 *               could be the name of a metric and "TopDownL1" the name of a
 *               metric group.
 * @modifier: if non-null event modifiers like "u".
 * @metric_no_group: Should events written to events be grouped "{}" or
 *                   global. Grouping is the default but due to multiplexing the
 *                   user may override.
 * @user_requested_cpu_list: Command line specified CPUs to record on.
 * @system_wide: Are events for all processes recorded.
 * @fake_pmu: Are PMUs and events being faked for testing?
 * @metric_list: The list that the metric or metric group are added to.
 * @table: The table that is searched for metrics, most commonly the table for the
 *       architecture perf is running upon.
 */
static int metricgroup__add_metric(struct perf_pmus *pmus, const char *pmu,
				   const char *metric_name, const char *modifier,
				   bool metric_no_group, bool metric_no_threshold,
				   const char *user_requested_cpu_list,
				   bool system_wide, bool fake_pmu,
				   struct list_head *metric_list,
				   const struct pmu_metrics_table *table)
{
	LIST_HEAD(list);
	int ret;
	struct metricgroup__add_metric_data data = {
		.list = &list,
		.pmus = pmus,
		.pmu = pmu,
		.metric_name = metric_name,
		.modifier = modifier,
		.metric_no_group = metric_no_group,
		.metric_no_threshold = metric_no_threshold,
		.user_requested_cpu_list = user_requested_cpu_list,
		.system_wide = system_wide,
		.fake_pmu = fake_pmu,
		.has_match = false,
	};

	/*
	 * Iterate over all metrics seeing if metric matches either the
	 * name or group. When it does add the metric to the list.
	 */
	ret = metricgroup__for_each_metric(pmus, table, metricgroup__add_metric_callback, &data);
	if (!ret && !data.has_match)
		ret = -ENOENT;

	/*
	 * add to metric_list so that they can be released
	 * even if it's failed
	 */
	list_splice(&list, metric_list);
	return ret;
}

/**
 * metricgroup__add_metric_list - Find and add metrics, or metric groups,
 *                                specified in a list.
 * @pmus: The PMUs collection for resolving PMU names and referenced metrics.
 * @pmu: A pmu to restrict the metrics to, or "all" for all PMUS.
 * @list: the list of metrics or metric groups. For example, "IPC,CPI,TopDownL1"
 *        would match the IPC and CPI metrics, and TopDownL1 would match all
 *        the metrics in the TopDownL1 group.
 * @metric_no_group: Should events written to events be grouped "{}" or
 *                   global. Grouping is the default but due to multiplexing the
 *                   user may override.
 * @user_requested_cpu_list: Command line specified CPUs to record on.
 * @system_wide: Are events for all processes recorded.
 * @fake_pmu: Are PMUs and events being faked for testing?
 * @metric_list: The list that metrics are added to.
 * @table: The table that is searched for metrics, most commonly the table for the
 *       architecture perf is running upon.
 */
static int metricgroup__add_metric_list(struct perf_pmus *pmus, const char *pmu,
					const char *list,
					bool metric_no_group,
					bool metric_no_threshold,
					const char *user_requested_cpu_list,
					bool system_wide, bool fake_pmu,
					struct list_head *metric_list,
					const struct pmu_metrics_table *table)
{
	char *list_itr, *list_copy, *metric_name, *modifier;
	int ret, count = 0;

	list_copy = strdup(list);
	if (!list_copy)
		return -ENOMEM;
	list_itr = list_copy;

	while ((metric_name = strsep(&list_itr, ",")) != NULL) {
		modifier = strchr(metric_name, ':');
		if (modifier)
			*modifier++ = '\0';

		ret = metricgroup__add_metric(pmus, pmu, metric_name, modifier,
					      metric_no_group, metric_no_threshold,
					      user_requested_cpu_list,
					      system_wide, fake_pmu,
					      metric_list, table);
		if (ret == -EINVAL)
			pr_err("Fail to parse metric or group `%s'\n", metric_name);
		else if (ret == -ENOENT)
			pr_err("Cannot find metric or group `%s'\n", metric_name);

		if (ret)
			break;

		count++;
	}
	free(list_copy);

	if (!ret) {
		/*
		 * Warn about nmi_watchdog if any parsed metrics had the
		 * NO_NMI_WATCHDOG constraint.
		 */
		metric__watchdog_constraint_hint(NULL, /*foot=*/true);
		/* No metrics. */
		if (count == 0)
			return -EINVAL;
	}
	return ret;
}

static void metricgroup__free_metrics(struct list_head *metric_list)
{
	struct metric *m, *tmp;

	list_for_each_entry_safe (m, tmp, metric_list, nd) {
		list_del_init(&m->nd);
		metric__free(m);
	}
}

/**
 * parse_ids - Build the event string for the ids and parse them creating an
 *             evlist. The encoded metric_ids are decoded.
 * @fake_pmu: use a fake PMU when testing metrics not supported by the current CPU.
 * @ids: the event identifiers parsed from a metric.
 * @modifier: any modifiers added to the events.
 * @group_events: should events be placed in a weak group.
 * @out_evlist: the created list of events.
 * @filter_pmu: only parse events of this PMU, or NULL for all PMUs.
 * @cputype_filter: is @filter_pmu from --cputype.
 */
static int parse_ids(bool fake_pmu, struct expr_parse_ctx *ids, const char *modifier,
		     bool group_events, struct evlist **out_evlist,
		     const char *filter_pmu, bool cputype_filter)
{
	struct parse_events_error parse_error;
	struct evlist *parsed_evlist;
	struct strbuf events = STRBUF_INIT;
	int ret;

	*out_evlist = NULL;
	if (hashmap__size(ids->ids) == 0) {
		/*
		 * There may be no ids/events in the expression parsing context
		 * because of constant evaluation, e.g.:
		 *    event1 if #smt_on else 0
		 * Add a tool event to avoid a parse error on an empty string.
		 */
		char *tmp = strdup("duration_time");

		if (!tmp)
			return -ENOMEM;
		ids__insert(ids->ids, tmp);
	}
	ret = metricgroup__build_event_string(&events, ids, modifier,
					      group_events);
	if (ret)
		return ret;

	parsed_evlist = evlist__new();
	if (!parsed_evlist) {
		ret = -ENOMEM;
		goto err_out;
	}
	if (ids->sctx.env)
		evlist__set_env(parsed_evlist, ids->sctx.env);
	pr_debug("Parsing metric events '%s'\n", events.buf);
	parse_events_error__init(&parse_error);
	ret = __parse_events(parsed_evlist, events.buf, filter_pmu,
			     cputype_filter,
			     &parse_error, fake_pmu,
			     /*warn_if_reordered=*/false,
			     /*fake_tp=*/false);
	if (ret) {
		parse_events_error__print(&parse_error, events.buf);
		goto err_out;
	}
	ret = set_metric_event_names(parsed_evlist, modifier);
	if (ret)
		goto err_out;

	*out_evlist = parsed_evlist;
	parsed_evlist = NULL;
err_out:
	parse_events_error__exit(&parse_error);
	evlist__put(parsed_evlist);
	strbuf_release(&events);
	return ret;
}

static int pctx_has_metric_id_cb(const char *metric_id, void *data)
{
	struct hashmap *ids = data;

	return hashmap__find(ids, metric_id, NULL) ? 1 : 0;
}

/* How many times will a given evsel be used in a set of metrics? */
static int count_uses(struct list_head *metric_list, struct evsel *evsel)
{
	struct metric *m;
	int uses = 0;

	list_for_each_entry(m, metric_list, nd) {
		if (evsel__for_each_metric_id(evsel, pctx_has_metric_id_cb, m->pctx->ids))
			uses++;
	}
	return uses;
}

/*
 * Select the evsel that stat-display will use to trigger shadow/metric
 * printing. Pick the least shared non-tool evsel, encouraging metrics to be
 * with a hardware counter that is specific to them.
 */
static struct evsel *pick_display_evsel(struct list_head *metric_list,
					struct evsel **metric_events)
{
	struct evsel *selected = metric_events[0];
	size_t selected_uses;
	bool selected_is_tool;

	if (!selected)
		return NULL;

	selected_uses = count_uses(metric_list, selected);
	selected_is_tool = evsel__is_tool(selected);
	for (int i = 1; metric_events[i]; i++) {
		struct evsel *candidate = metric_events[i];
		size_t candidate_uses = count_uses(metric_list, candidate);

		bool candidate_is_tool = evsel__is_tool(candidate);

		if ((selected_is_tool && !candidate_is_tool) ||
		    (selected_is_tool == candidate_is_tool && candidate_uses < selected_uses)) {
			selected = candidate;
			selected_uses = candidate_uses;
			selected_is_tool = evsel__is_tool(selected);
		}
	}
	return selected;
}

/* Find @evsel in @st->own and transitively resolve replacements and drop remaps. */
static struct evsel *own_evsel__mapped(const struct own_evsel_map *st,
				       struct evsel *evsel)
{
	for (int steps = 0; steps < st->nr && evsel; steps++) {
		int idx = own_evsel__idx(st, evsel);

		if (idx < 0)
			return evsel;
		if (st->map[idx])
			return st->map[idx];
		if (st->dropped && st->dropped[idx]) {
			evsel = st->drop_remap ? st->drop_remap[idx] : NULL;
			continue;
		}
		return evsel;
	}
	return NULL;
}

static void own_evsel_map__exit(struct own_evsel_map *st)
{
	if (st->dropped) {
		for (int i = 0; i < st->nr; i++) {
			if (st->dropped[i])
				evsel__put(st->own[i]);
		}
	}
	hashmap__clear(&st->idx_map);
	free(st->own);
	free(st->map);
	free(st->extend_leader);
	free(st->drop_remap);
	free(st->fwm_remap);
	free(st->own_sources);
	free(st->ml_sources);
	free(st->ml_head);
	free(st->ml_next);
	free(st->grp_head);
	free(st->grp_next);
	free(st->queue);
	free(st->dropped);
	free(st->ml_queued);
	free(st->grp_cleared);
}

static int own_evsel_map__init(struct own_evsel_map *st, struct evlist *evlist,
			       bool *single_hw_metric)
{
	int nr = evlist__nr_entries(evlist);
	struct evsel *ev, *first_hw_leader = NULL;
	int i = 0;

	memset(st, 0, sizeof(*st));
	st->nr = nr;
	hashmap__init(&st->idx_map, evsel_ptr_hash, evsel_ptr_equal, NULL);

	st->own = calloc(nr, sizeof(*st->own));
	st->map = calloc(nr, sizeof(*st->map));
	st->extend_leader = calloc(nr, sizeof(*st->extend_leader));
	st->drop_remap = calloc(nr, sizeof(*st->drop_remap));
	st->fwm_remap = calloc(nr, sizeof(*st->fwm_remap));
	st->own_sources = calloc(nr, sizeof(*st->own_sources));
	st->ml_sources = calloc(nr, sizeof(*st->ml_sources));
	st->ml_head = calloc(nr, sizeof(*st->ml_head));
	st->ml_next = calloc(nr, sizeof(*st->ml_next));
	st->grp_head = calloc(nr, sizeof(*st->grp_head));
	st->grp_next = calloc(nr, sizeof(*st->grp_next));
	st->queue = calloc(nr, sizeof(*st->queue));
	st->dropped = calloc(nr, sizeof(*st->dropped));
	st->ml_queued = calloc(nr, sizeof(*st->ml_queued));
	st->grp_cleared = calloc(nr, sizeof(*st->grp_cleared));
	if (!st->own || !st->map || !st->extend_leader || !st->drop_remap ||
	    !st->fwm_remap || !st->own_sources || !st->ml_sources ||
	    !st->ml_head || !st->ml_next || !st->grp_head || !st->grp_next ||
	    !st->queue || !st->dropped || !st->ml_queued || !st->grp_cleared)
		return -ENOMEM;

	*single_hw_metric = true;
	evlist__for_each_entry(evlist, ev) {
		if (!evsel__is_tool(ev)) {
			struct evsel *ml = ev->metric_leader ?: ev;

			if (!first_hw_leader)
				first_hw_leader = ml;
			else if (ml != first_hw_leader)
				*single_hw_metric = false;
		}
		st->own[i] = ev;
		st->ml_head[i] = -1;
		st->ml_next[i] = -1;
		st->grp_head[i] = -1;
		st->grp_next[i] = -1;
		if (hashmap__add(&st->idx_map, ev, i) < 0)
			return -ENOMEM;
		i++;
	}
	st->nr = i;

	/* Build forward-ordered per-metric_leader and per-group index lists. */
	for (i = st->nr - 1; i >= 0; i--) {
		int l_idx = own_evsel__idx(st, st->own[i]->metric_leader);
		int g_idx = own_evsel__idx(st, evsel__leader(st->own[i]));

		if (l_idx >= 0) {
			st->ml_sources[l_idx]++;
			st->ml_next[i] = st->ml_head[l_idx];
			st->ml_head[l_idx] = i;
		}
		if (g_idx >= 0) {
			st->grp_next[i] = st->grp_head[g_idx];
			st->grp_head[g_idx] = i;
		}
	}
	return 0;
}

static void metric__rollback_group(struct own_evsel_map *st, int g_idx, int *q_tail)
{
	if (g_idx < 0 || st->grp_cleared[g_idx])
		return;
	st->grp_cleared[g_idx] = true;
	for (int k = st->grp_head[g_idx]; k >= 0; k = st->grp_next[k]) {
		bool was_mapped = st->map[k] != NULL;
		int kl_idx;

		if (!was_mapped && !st->extend_leader[k])
			continue;
		st->map[k] = NULL;
		st->extend_leader[k] = NULL;
		if (!was_mapped)
			continue;
		kl_idx = own_evsel__idx(st, st->own[k]->metric_leader);
		if (kl_idx >= 0 && !st->ml_queued[kl_idx]) {
			st->ml_queued[kl_idx] = true;
			st->queue[(*q_tail)++] = kl_idx;
		}
	}
}

/*
 * All events sharing a metric_leader across PMUs must either be replaced
 * together or kept together so metric_leader and source_count remain
 * consistent. Propagate rollbacks across linked event groups in O(nr).
 */
static void metric__rollback_inconsistent_leaders(struct own_evsel_map *st)
{
	int q_head = 0, q_tail = 0;

	for (int i = 0; i < st->nr; i++) {
		struct evsel *ml = st->own[i]->metric_leader;
		int l_idx;

		if (!ml || ml == st->own[i])
			continue;
		l_idx = own_evsel__idx(st, ml);
		if (l_idx < 0 || !st->map[i] == !st->map[l_idx] || st->ml_queued[l_idx])
			continue;
		st->ml_queued[l_idx] = true;
		st->queue[q_tail++] = l_idx;
	}

	while (q_head < q_tail) {
		int l_idx = st->queue[q_head++];

		for (int j = st->ml_head[l_idx]; j >= 0; j = st->ml_next[j]) {
			int g_idx = own_evsel__idx(st, evsel__leader(st->own[j]));

			metric__rollback_group(st, g_idx, &q_tail);
		}
	}
}

static bool evsel_array_contains(struct evsel **arr, int len, const struct evsel *ev)
{
	for (int k = 0; k < len; k++) {
		if (arr[k] == ev)
			return true;
	}
	return false;
}

/*
 * Different events of the metric may be replaced by the same event,
 * whose metric ids are those of both. Only keep the first so the
 * event's value isn't counted more than once.
 */
static void metric__dedup_metric_events(struct metric *m, const struct own_evsel_map *st)
{
	struct hashmap seen;
	bool seen_complete = true;
	int j = 0;

	hashmap__init(&seen, evsel_ptr_hash, evsel_ptr_equal, NULL);
	for (int i = 0; m->metric_events[i]; i++) {
		struct evsel *mapped = own_evsel__mapped(st, m->metric_events[i]);
		int err;

		if (!mapped)
			continue;
		err = hashmap__add(&seen, mapped, 0);
		if (err == -EEXIST)
			continue;
		if (err < 0)
			seen_complete = false;
		if (!seen_complete && evsel_array_contains(m->metric_events, j, mapped))
			continue;
		m->metric_events[j++] = mapped;
	}
	m->metric_events[j] = NULL;
	hashmap__clear(&seen);
}

static void metric__handle_dropped_evsel(struct evsel_matcher *matcher,
					 struct own_evsel_map *st, int idx)
{
	struct evsel *ev = st->own[idx];
	struct evsel *orig_leader = evsel__leader(ev);
	struct evsel *ml = ev->metric_leader;

	st->dropped[idx] = true;

	/*
	 * Update group leadership and member counts for surviving members
	 * before detaching @ev. If @ev was extending an existing group,
	 * evlist__add_to_group() returned before modifying that leader.
	 */
	if (orig_leader == ev) {
		struct evsel *new_leader = NULL;
		int new_nr = 0, prev = -1;

		for (int j = st->grp_head[idx]; j >= 0; ) {
			int next = st->grp_next[j];

			if (j > idx && !st->map[j] && !st->dropped[j] &&
			    evsel__leader(st->own[j]) == ev) {
				if (!new_leader) {
					new_leader = st->own[j];
					st->grp_head[j] = j;
				} else {
					st->grp_next[prev] = j;
				}
				evsel__set_leader(st->own[j], new_leader);
				st->own[j]->core.nr_members = 0;
				st->grp_next[j] = -1;
				prev = j;
				new_nr++;
			}
			j = next;
		}
		st->grp_head[idx] = -1;
		if (new_leader)
			new_leader->core.nr_members = new_nr;
	} else if (!st->extend_leader[idx] && orig_leader &&
		   orig_leader->core.nr_members > 1) {
		orig_leader->core.nr_members--;
	}

	evsel__set_leader(ev, ev);
	ev->core.nr_members = 0;

	if (ml == ev) {
		struct evsel *new_ml = NULL;
		int new_ml_idx = -1, prev = -1, count = 0;

		for (int j = st->ml_head[idx]; j >= 0; ) {
			int next = st->ml_next[j];

			if (j > idx && !st->map[j] && !st->dropped[j] &&
			    st->own[j]->metric_leader == ev) {
				if (!new_ml) {
					new_ml = st->own[j];
					new_ml_idx = j;
					st->own_sources[j] = st->own_sources[idx] - 1;
					st->ml_head[j] = j;
				} else {
					st->ml_next[prev] = j;
				}
				st->own[j]->metric_leader = new_ml;
				st->ml_next[j] = -1;
				prev = j;
				count++;
			}
			j = next;
		}
		if (new_ml_idx >= 0)
			st->ml_sources[new_ml_idx] = count;
		st->ml_head[idx] = -1;
		st->ml_sources[idx] = 0;
		st->drop_remap[idx] = new_ml;
	} else if (ml) {
		int ml_idx = own_evsel__idx(st, ml);

		if (ml_idx >= 0 && st->ml_sources[ml_idx] > 0)
			st->ml_sources[ml_idx]--;
		if (matcher)
			evsel_matcher__adjust_source_count(matcher, ml, -1);
	}
}

/* Add @evsel to the end of the group in @evlist led by @leader. */
static void evlist__add_to_group(struct evlist *evlist, struct evsel *leader,
				 struct evsel *evsel)
{
	struct evsel *pos, *last = leader;

	for_each_group_evsel(pos, leader)
		last = pos;

	evlist__add(evlist, evsel);
	if (list_empty(&evsel->core.node))
		return;

	evsel__set_leader(evsel, leader);
	evsel->core.nr_members = 0;
	if (leader->core.nr_members < 1)
		leader->core.nr_members = 1;
	leader->core.nr_members++;

	if (list_next_entry(last, core.node) != evsel) {
		int idx = 0;

		list_move(&evsel->core.node, &last->core.node);
		evlist__for_each_entry(evlist, pos) {
			pos->core.idx = idx++;
			pos->tracking = !pos->core.idx;
		}
	}
}

/*
 * Match a group created for arch_evsel__must_be_in_group() events, such as x86
 * topdown slots and perf-metrics events, to an existing such group, marking any
 * new members to be appended to it so ungrouped topdown metrics share one group.
 */
static void metric__match_forced_group(struct evsel_matcher *matcher, struct evsel *ev,
				       struct own_evsel_map *st, int start)
{
	int metric_sources;
	const struct evsel *mapped_leader;
	struct evsel *pos_leader;

	own_evsel__metric_match_info(st, ev, &metric_sources, &mapped_leader);
	pos_leader = evsel_matcher__find_for_metric(matcher, ev, /*leader=*/NULL,
						    metric_sources, mapped_leader,
						    EVSEL_GROUP_MATCH_FORCED_LEADER);
	if (!pos_leader)
		return;

	st->map[start] = pos_leader;
	for (int j = start + 1; j < st->nr && evsel__leader(st->own[j]) == ev; j++) {
		own_evsel__metric_match_info(st, st->own[j],
					     &metric_sources, &mapped_leader);
		st->map[j] = evsel_matcher__find_for_metric(matcher, st->own[j], pos_leader,
							    metric_sources, mapped_leader,
							    EVSEL_GROUP_MATCH_ANY);
		if (st->map[j])
			continue;
		if (evsel_matcher__find(matcher, st->own[j], pos_leader)) {
			for (int k = start; k < j; k++) {
				st->map[k] = NULL;
				st->extend_leader[k] = NULL;
			}
			return;
		}
		st->extend_leader[j] = pos_leader;
	}
}

/* Match an ungrouped event (and any multi-PMU siblings) to an earlier event of this metric. */
static bool metric__match_ungrouped_intra(struct evsel_matcher *matcher,
					  struct own_evsel_map *st, int idx)
{
	struct evsel *ev = st->own[idx];
	const struct evsel *mapped_leader;
	struct evsel *cand;
	int metric_sources;

	if (!evsel__is_group_leader(ev) || ev->core.nr_members > 1 ||
	    (ev->metric_leader && ev->metric_leader != ev))
		return false;

	own_evsel__metric_match_info(st, ev, &metric_sources, &mapped_leader);
	cand = evsel_matcher__find_for_metric(matcher, ev, /*leader=*/NULL,
					      metric_sources, mapped_leader,
					      EVSEL_GROUP_MATCH_UNGROUPED);
	if (!cand)
		return false;

	if (metric_sources > 1) {
		for (int j = st->ml_head[idx]; j >= 0; j = st->ml_next[j]) {
			if (j == idx)
				continue;
			if (j < idx || st->map[j] || st->extend_leader[j] ||
			    !evsel__is_group_leader(st->own[j]) ||
			    st->own[j]->core.nr_members > 1 ||
			    !evsel_matcher__find_for_metric(matcher, st->own[j],
							    /*leader=*/NULL,
							    metric_sources, cand,
							    EVSEL_GROUP_MATCH_UNGROUPED))
				return false;
		}
	}

	st->map[idx] = cand;
	if (metric_sources > 1) {
		for (int j = st->ml_head[idx]; j >= 0; j = st->ml_next[j]) {
			if (j == idx)
				continue;
			st->map[j] = evsel_matcher__find_for_metric(matcher, st->own[j],
								    /*leader=*/NULL,
								    metric_sources, cand,
								    EVSEL_GROUP_MATCH_UNGROUPED);
		}
	}
	return true;
}

/**
 * metric__adopt_events - Move the events parsed for @m to @perf_evlist.
 * @m: The metric whose events, in m->evlist, are moved.
 * @perf_evlist: The evlist the metric's events are added to.
 * @matcher: If not NULL, a matcher of the events of @perf_evlist. An event of
 *           @perf_evlist counting the same thing as an event of the metric,
 *           such as from an earlier metric, an earlier metric group or the
 *           command line, is used instead of the metric's event. A group of
 *           the metric is only replaced if all of its events are found in one
 *           group of @perf_evlist, unless grouping was only forced by the
 *           architecture (e.g. x86 topdown perf-metrics), in which case new
 *           members are added to the existing forced group.
 *
 * The metric's metric_events, and the metric leaders of the events, are
 * updated to refer to the events used in @perf_evlist.
 */
static int metric__adopt_events(struct metric *m, struct evlist *perf_evlist,
				struct evsel_matcher *matcher)
{
	struct own_evsel_map st;
	struct evsel *ev;
	bool single_hw_metric;
	int i, nr, ret = 0;

	if (!evlist__nr_entries(m->evlist))
		return 0;

	ret = own_evsel_map__init(&st, m->evlist, &single_hw_metric);
	if (ret)
		goto out;
	nr = st.nr;

	for (i = 0; matcher && i < nr; i++) {
		int metric_sources;
		const struct evsel *mapped_leader;

		ev = st.own[i];
		if (!evsel__is_group_leader(ev))
			continue;

		if (ev->core.nr_members > 1) {
			if (!evsel_matcher__find_group(matcher, ev, &st, &st.map[i]) &&
			    !m->group_events && evsel__is_forced_group(ev)) {
				metric__match_forced_group(matcher, ev, &st, i);
			}
		} else {
			if (!m->group_events && evsel__is_forced_group(ev))
				metric__match_forced_group(matcher, ev, &st, i);
			if (!st.map[i]) {
				enum evsel_group_match group_match =
					(m->group_events || evsel__is_forced_group(ev)) &&
					single_hw_metric && !evsel__is_tool(ev)
					? EVSEL_GROUP_MATCH_ANY
					: EVSEL_GROUP_MATCH_UNGROUPED;

				own_evsel__metric_match_info(&st, ev,
							     &metric_sources, &mapped_leader);
				st.map[i] = evsel_matcher__find_for_metric(matcher, ev,
									   /*leader=*/NULL,
									   metric_sources,
									   mapped_leader,
									   group_match);
			}
		}
	}

	metric__rollback_inconsistent_leaders(&st);

	/*
	 * Compute the full multi-PMU family size for each kept metric_leader
	 * before moving events into perf_evlist and the matcher, so intra-metric
	 * matching sees the true source_count before siblings have moved.
	 */
	for (i = 0; i < nr; i++) {
		struct evsel *ml = st.own[i]->metric_leader;
		int l_idx;

		if (st.map[i] || !ml)
			continue;
		l_idx = own_evsel__idx(&st, ml);
		if (l_idx >= 0)
			st.own_sources[l_idx]++;
	}

	/* Move the events not replaced, making them available to match. */
	for (i = 0; i < nr; i++) {
		if (st.map[i])
			continue;
		if (matcher && st.extend_leader[i]) {
			int metric_sources;
			const struct evsel *mapped_leader;

			own_evsel__metric_match_info(&st, st.own[i],
						     &metric_sources, &mapped_leader);
			st.map[i] = evsel_matcher__find_for_metric(matcher, st.own[i],
								   st.extend_leader[i],
								   metric_sources, mapped_leader,
								   EVSEL_GROUP_MATCH_ANY);
			if (st.map[i]) {
				st.extend_leader[i] = NULL;
				continue;
			}
		} else if (matcher && metric__match_ungrouped_intra(matcher, &st, i)) {
			continue;
		}
		evlist__remove(m->evlist, st.own[i]);
		if (st.extend_leader[i])
			evlist__add_to_group(perf_evlist, st.extend_leader[i], st.own[i]);
		else
			evlist__add(perf_evlist, st.own[i]);
		if (list_empty(&st.own[i]->core.node)) {
			metric__handle_dropped_evsel(matcher, &st, i);
			continue;
		}
		if (matcher) {
			int sc = st.own[i]->metric_leader == st.own[i] ? st.own_sources[i] : 0;

			ret = evsel_matcher__add(matcher, st.own[i], sc);
			if (ret)
				goto out;
		}
	}

	/*
	 * Update first_wildcard_match on kept events if the first match was
	 * replaced or dropped and will be freed.
	 */
	for (i = 0; i < nr; i++) {
		struct evsel *fwm = st.own[i]->first_wildcard_match;
		int fwm_idx;

		if (st.map[i] || st.dropped[i] || !fwm)
			continue;
		if (own_evsel__mapped(&st, fwm) == fwm)
			continue;
		fwm_idx = own_evsel__idx(&st, fwm);
		if (fwm_idx < 0)
			continue;
		if (!st.fwm_remap[fwm_idx]) {
			st.own[i]->first_wildcard_match = NULL;
			st.fwm_remap[fwm_idx] = st.own[i];
		} else {
			st.own[i]->first_wildcard_match = st.fwm_remap[fwm_idx];
		}
	}

	/* Fix up the metric ids and metric leaders of the events. */
	for (i = 0; i < nr; i++) {
		struct evsel *leader;

		if (st.dropped[i])
			continue;
		leader = st.own[i]->metric_leader;
		if (leader)
			leader = own_evsel__mapped(&st, leader);
		if (!st.map[i]) {
			st.own[i]->metric_leader = leader;
			continue;
		}
		pr_debug("Using event %s for metric %s's event %s\n",
			 evsel__name(st.map[i]), m->metric_name, evsel__name(st.own[i]));
		ret = evsel__copy_metric_ids(st.map[i], st.own[i]);
		if (ret)
			goto out;
		if (st.own[i]->collect_stat)
			st.map[i]->collect_stat = true;
		if (leader && !st.map[i]->metric_leader) {
			st.map[i]->metric_leader = leader;
			if (matcher)
				evsel_matcher__adjust_source_count(matcher, leader, 1);
		}
	}

	metric__dedup_metric_events(m, &st);

	/* Free the replaced events. */
	for (i = 0; i < nr; i++) {
		if (st.map[i]) {
			evlist__remove(m->evlist, st.own[i]);
			evsel__put(st.own[i]);
		}
	}
out:
	own_evsel_map__exit(&st);
	return ret;
}

static int parse_groups(struct evlist *perf_evlist,
			const char *pmu, bool cputype_filter, const char *str,
			bool metric_no_group,
			bool metric_no_merge,
			bool metric_no_threshold,
			const char *user_requested_cpu_list,
			bool system_wide,
			bool fake_pmu,
			const struct pmu_metrics_table *table)
{
	struct perf_pmus *pmus = perf_env__pmus(evlist__env(perf_evlist) ?: host_env());
	struct evsel_matcher matcher;
	LIST_HEAD(metric_list);
	struct metric *m;
	bool is_default = !strcmp(str, "Default");
	const char *filter_pmu = (pmu && strcmp(pmu, "all") == 0) ? NULL : pmu;
	int ret;

	/*
	 * Unless sharing is disabled, metrics use the events of other metrics,
	 * and those already in perf_evlist, that count the same thing.
	 */
	if (!metric_no_merge) {
		ret = evsel_matcher__init(&matcher, perf_evlist, EVSEL_MATCH_LIVE,
					  /*match_grouping=*/true);
		if (ret)
			goto out;
	}

	ret = metricgroup__add_metric_list(pmus, pmu, str, metric_no_group, metric_no_threshold,
					   user_requested_cpu_list,
					   system_wide, fake_pmu,
					   &metric_list, table);
	if (ret)
		goto out;

	/*
	 * Sort metrics from largest to smallest so that the groups of smaller
	 * metrics can be found within the groups of larger ones.
	 */
	list_sort(NULL, &metric_list, metric_list_cmp);

	list_for_each_entry(m, &metric_list, nd) {
		ret = parse_ids(fake_pmu, m->pctx, m->modifier, m->group_events, &m->evlist,
				filter_pmu, cputype_filter);
		if (ret)
			goto out;

		ret = setup_metric_events(fake_pmu ? "all" : m->pmu, m->pctx->ids,
					  m->evlist, &m->metric_events);
		if (ret) {
			pr_err("Cannot resolve IDs for %s: %s\n",
				m->metric_name, m->metric_expr);
			goto out;
		}

		ret = metric__adopt_events(m, perf_evlist, metric_no_merge ? NULL : &matcher);
		if (ret)
			goto out;
	}

	if (is_default)
		list_sort(NULL, &metric_list, default_metricgroup_cmp);

	list_for_each_entry(m, &metric_list, nd) {
		struct evsel *display_evsel = pick_display_evsel(&metric_list, m->metric_events);
		struct metric_event *me;
		struct metric_expr *expr;

		if (!display_evsel)
			continue;

		me = metricgroup__lookup(evlist__metric_events(perf_evlist),
					 display_evsel,
					 /*create=*/true);
		if (!me) {
			ret = -ENOMEM;
			goto out;
		}

		expr = malloc(sizeof(struct metric_expr));
		if (!expr) {
			ret = -ENOMEM;
			goto out;
		}

		expr->metric_refs = m->metric_refs;
		m->metric_refs = NULL;
		expr->metric_expr = m->metric_expr;
		if (m->modifier) {
			char *tmp;

			if (asprintf(&tmp, "%s:%s", m->metric_name, m->modifier) < 0)
				expr->metric_name = NULL;
			else
				expr->metric_name = tmp;
		} else
			expr->metric_name = strdup(m->metric_name);

		if (!expr->metric_name) {
			ret = -ENOMEM;
			free(expr->metric_refs);
			free(expr);
			goto out;
		}
		if (m->default_show_events) {
			struct evsel *pos;

			for (int i = 0; m->metric_events[i]; i++)
				m->metric_events[i]->default_show_events = true;
			evlist__for_each_entry(perf_evlist, pos) {
				if (pos->metric_leader && pos->metric_leader->default_show_events)
					pos->default_show_events = true;
			}
		}
		expr->metric_threshold = m->metric_threshold;
		expr->metric_unit = m->metric_unit;
		expr->metric_events = m->metric_events;
		m->metric_events = NULL;
		expr->runtime = m->pctx->sctx.runtime;
		expr->default_metricgroup_name = m->default_metricgroup_name;
		if (is_default)
			me->is_default = true;
		list_add(&expr->nd, &me->head);
	}

out:
	if (!metric_no_merge)
		evsel_matcher__exit(&matcher);
	metricgroup__free_metrics(&metric_list);
	return ret;
}

int metricgroup__parse_groups(struct evlist *perf_evlist,
			      const char *pmu,
			      bool cputype_filter,
			      const char *str,
			      bool metric_no_group,
			      bool metric_no_merge,
			      bool metric_no_threshold,
			      const char *user_requested_cpu_list,
			      bool system_wide,
			      bool hardware_aware_grouping)
{
	const struct pmu_metrics_table *table = perf_env__metrics_table(evlist__env(perf_evlist));

	if (hardware_aware_grouping)
		pr_debug("Use hardware aware grouping instead of traditional metric grouping method\n");

	return parse_groups(perf_evlist, pmu, cputype_filter, str, metric_no_group, metric_no_merge,
			    metric_no_threshold, user_requested_cpu_list, system_wide,
			    /*fake_pmu=*/false, table);
}

int metricgroup__parse_groups_test(struct evlist *evlist,
				   const struct pmu_metrics_table *table,
				   const char *str,
				   bool cputype_filter)
{
	return parse_groups(evlist, "all", cputype_filter, str,
			    /*metric_no_group=*/false,
			    /*metric_no_merge=*/false,
			    /*metric_no_threshold=*/false,
			    /*user_requested_cpu_list=*/NULL,
			    /*system_wide=*/false,
			    /*fake_pmu=*/true, table);
}

struct metricgroup__has_metric_data {
	struct perf_pmus *pmus;
	const char *pmu;
	const char *metric_or_groups;
};
static int metricgroup__has_metric_or_groups_callback(const struct pmu_metric *pm,
						      const struct pmu_metrics_table *table
							__maybe_unused,
						      void *vdata)
{
	struct metricgroup__has_metric_data *data = vdata;

	return match_pm_metric_or_groups(data->pmus, pm, data->pmu, data->metric_or_groups) ? 1 : 0;
}

bool metricgroup__has_metric_or_groups(struct perf_pmus *pmus, const char *pmu,
				       const char *metric_or_groups)
{
	const struct pmu_metrics_table *table = perf_env__metrics_table(pmus ? pmus->env : NULL);
	struct metricgroup__has_metric_data data = {
		.pmus = pmus,
		.pmu = pmu,
		.metric_or_groups = metric_or_groups,
	};

	return metricgroup__for_each_metric(pmus, table,
					    metricgroup__has_metric_or_groups_callback,
					    &data)
		? true : false;
}

static int metricgroup__topdown_max_level_callback(const struct pmu_metric *pm,
					    const struct pmu_metrics_table *table __maybe_unused,
					    void *data)
{
	unsigned int *max_level = data;
	unsigned int level;
	const char *p = strstr(pm->metric_group ?: "", "TopdownL");

	if (!p || p[8] == '\0')
		return 0;

	level = p[8] - '0';
	if (level > *max_level)
		*max_level = level;

	return 0;
}

unsigned int metricgroups__topdown_max_level(void)
{
	unsigned int max_level = 0;
	const struct pmu_metrics_table *table = pmu_metrics_table__find();

	if (!table)
		return false;

	pmu_metrics_table__for_each_metric(table, metricgroup__topdown_max_level_callback,
					  &max_level);
	return max_level;
}

int metricgroup__copy_metric_events(struct evlist *evlist, struct cgroup *cgrp,
				    struct rblist *new_metric_events,
				    struct rblist *old_metric_events)
{
	unsigned int i;

	for (i = 0; i < rblist__nr_entries(old_metric_events); i++) {
		struct rb_node *nd;
		struct metric_event *old_me, *new_me;
		struct metric_expr *old_expr, *new_expr;
		struct evsel *evsel;
		size_t alloc_size;
		int idx, nr;

		nd = rblist__entry(old_metric_events, i);
		old_me = container_of(nd, struct metric_event, nd);

		evsel = evlist__find_evsel(evlist, old_me->evsel->core.idx);
		if (!evsel)
			return -EINVAL;
		new_me = metricgroup__lookup(new_metric_events, evsel, /*create=*/true);
		if (!new_me)
			return -ENOMEM;

		pr_debug("copying metric event for cgroup '%s': %s (idx=%d)\n",
			 cgrp ? cgrp->name : "root", evsel->name, evsel->core.idx);

		new_me->is_default = old_me->is_default;
		list_for_each_entry(old_expr, &old_me->head, nd) {
			new_expr = malloc(sizeof(*new_expr));
			if (!new_expr)
				return -ENOMEM;

			new_expr->metric_expr = old_expr->metric_expr;
			new_expr->metric_threshold = old_expr->metric_threshold;
			new_expr->metric_name = strdup(old_expr->metric_name);
			if (!new_expr->metric_name) {
				free(new_expr);
				return -ENOMEM;
			}

			new_expr->metric_unit = old_expr->metric_unit;
			new_expr->runtime = old_expr->runtime;
			new_expr->default_metricgroup_name = old_expr->default_metricgroup_name;

			if (old_expr->metric_refs) {
				/* calculate number of metric_events */
				for (nr = 0; old_expr->metric_refs[nr].metric_name; nr++)
					continue;
				alloc_size = sizeof(*new_expr->metric_refs);
				new_expr->metric_refs = calloc(nr + 1, alloc_size);
				if (!new_expr->metric_refs) {
					zfree(&new_expr->metric_name);
					free(new_expr);
					return -ENOMEM;
				}

				memcpy(new_expr->metric_refs, old_expr->metric_refs,
				       nr * alloc_size);
			} else {
				new_expr->metric_refs = NULL;
			}

			/* calculate number of metric_events */
			for (nr = 0; old_expr->metric_events[nr]; nr++)
				continue;
			alloc_size = sizeof(*new_expr->metric_events);
			new_expr->metric_events = calloc(nr + 1, alloc_size);
			if (!new_expr->metric_events) {
				zfree(&new_expr->metric_name);
				zfree(&new_expr->metric_refs);
				free(new_expr);
				return -ENOMEM;
			}

			/* copy evsel in the same position */
			for (idx = 0; idx < nr; idx++) {
				evsel = old_expr->metric_events[idx];
				evsel = evlist__find_evsel(evlist, evsel->core.idx);
				if (evsel == NULL) {
					zfree(&new_expr->metric_name);
					zfree(&new_expr->metric_events);
					zfree(&new_expr->metric_refs);
					free(new_expr);
					return -EINVAL;
				}
				new_expr->metric_events[idx] = evsel;
			}

			list_add(&new_expr->nd, &new_me->head);
		}
	}
	return 0;
}
