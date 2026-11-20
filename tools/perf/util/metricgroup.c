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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
			perf_pmus__num_core_pmus(pmus) == 1 ||
			!is_pmu_core(pmu);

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
	/** @legacy_hw_keys: Cache of legacy_hw_key. */
	struct list_head legacy_hw_keys;
	/** @mode: How strictly evsels must agree to be matched. */
	enum evsel_match_mode mode;
	/**
	 * @match_grouping: Prefer evsels whose group membership is the same
	 * as the evsel being matched.
	 */
	bool match_grouping;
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
			 (attr->exclusive ? COUNTER_KEY_MOD_EXCLUSIVE : 0);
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
static bool core_event_key(const char *pmu_name, const char *name, struct counter_key *key)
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
	parse_events_error__init(&err);
	if (!parse_events(evlist, str, &err) && evlist__nr_entries(evlist) == 1) {
		evsel = evlist__first(evlist);
		if (evsel->core.attr.type != PERF_TYPE_HARDWARE) {
			counter_key__init_attr(key, pmu_name, &evsel->core.attr);
			found = true;
		}
	}
	parse_events_error__exit(&err);
	evlist__put(evlist);
	free(str);
	return found;
}

struct legacy_hw_name_args {
	const char *pmu_name;
	struct counter_key *key;
};

/* Is there a non-legacy encoding of the legacy hardware event @name? */
static int legacy_hw_name_cb(const char *name, void *data)
{
	struct legacy_hw_name_args *args = data;

	return core_event_key(args->pmu_name, name, args->key) ? 1 : 0;
}

/*
 * Legacy hardware events, such as "cycles" in "perf record -e cycles", are
 * commonly also available as a sysfs or json event of the core PMU, such as
 * "cpu_core/cpu-cycles/", whose encoding is preferred by the perf tool and is
 * the encoding metrics use. Find the names of the legacy hardware event and
 * compute the key of the preferred encoding using the live host PMU of the same
 * name so that the two encodings match.
 */
static bool legacy_hw_key(struct evsel_matcher *matcher, const char *pmu_name,
			  __u64 hw_config, struct counter_key *key)
{
	struct legacy_hw_key *pos;
	struct legacy_hw_name_args name_args;
	struct perf_pmu *pmu;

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

	pmu = perf_pmus__find(perf_env__pmus(host_env()), pmu_name);
	if (!pmu || !pmu->is_core)
		return false;

	name_args.pmu_name = pos->pmu_name;
	name_args.key = &pos->key;
	if (perf_pmu__for_each_name_from_config(pmu, PERF_TYPE_HARDWARE, hw_config,
						legacy_hw_name_cb, &name_args) != 1) {
		pos->key.type = PERF_TYPE_HARDWARE;
		return false;
	}
	pos->key.pmu_name = pos->pmu_name;
	counter_key__set_counter(key, &pos->key);
	return true;
}

/*
 * Compute the CPU map @evsel will have once added to @evlist when
 * @evlist->needs_map_propagation is set, matching __perf_evlist__propagate_maps().
 */
static struct perf_cpu_map *evsel_propagated_cpus(const struct perf_evlist *evlist,
						  const struct evsel *evsel)
{
	struct perf_cpu_map *pmu_cpus = evsel->core.pmu_cpus;
	struct perf_cpu_map *cpus = perf_cpu_map__get(evsel->core.cpus);
	bool put_pmu_cpus = false;

	if (perf_cpu_map__is_empty(cpus)) {
		perf_cpu_map__put(cpus);
		if (perf_cpu_map__is_empty(pmu_cpus)) {
			pmu_cpus = perf_cpu_map__new_online_cpus();
			put_pmu_cpus = true;
		}
		if (evlist->has_user_cpus && !evsel->core.system_wide)
			cpus = perf_cpu_map__get(evlist->user_requested_cpus);
		else
			cpus = perf_cpu_map__get(pmu_cpus);
	}
	if (evsel->core.requires_cpu && perf_cpu_map__has_any_cpu(cpus)) {
		perf_cpu_map__put(cpus);
		cpus = perf_cpu_map__get(pmu_cpus);
	}
	if (evlist->has_user_cpus && !evsel->core.system_wide &&
	    !perf_cpu_map__equal(cpus, evlist->user_requested_cpus)) {
		perf_cpu_map__put(cpus);
		cpus = perf_cpu_map__get(evlist->user_requested_cpus);
	}
	if (!evsel->core.is_pmu_uncore && !perf_cpu_map__has_any_cpu(cpus) &&
	    !perf_cpu_map__is_subset(pmu_cpus, cpus)) {
		struct perf_cpu_map *tmp = perf_cpu_map__intersect(pmu_cpus, cpus);

		perf_cpu_map__put(cpus);
		cpus = tmp;
	}
	if (!evsel->core.system_wide && !evsel->core.requires_cpu &&
	    perf_cpu_map__equal(cpus, pmu_cpus) &&
	    perf_cpu_map__has_any_cpu(evlist->user_requested_cpus)) {
		perf_cpu_map__put(cpus);
		cpus = perf_cpu_map__get(evlist->user_requested_cpus);
	}
	if (evsel->core.reads_only_on_cpu_idx0 && perf_cpu_map__nr(cpus) > 0) {
		struct perf_cpu_map *srcs[3] = {
			evlist->all_cpus,
			evlist->user_requested_cpus,
			pmu_cpus,
		};

		for (size_t i = 0; i < ARRAY_SIZE(srcs); i++) {
			if (!srcs[i])
				continue;
			perf_cpu_map__put(cpus);
			cpus = perf_cpu_map__new_int(perf_cpu_map__cpu(srcs[i], 0).cpu);
			break;
		}
	}
	if (put_pmu_cpus)
		perf_cpu_map__put(pmu_cpus);
	return cpus;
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
	struct perf_pmus *pmus;
	struct perf_cpu_map *cpus = NULL;

	if (!slash)
		return NULL;

	end = strchr(slash + 1, '/');
	if (!end)
		end = slash + strlen(slash);

	pmus = perf_env__pmus(evsel__env(evsel) ?: host_env());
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
			if (!pmu || perf_cpu_map__is_empty(pmu->cpus))
				pmu = perf_pmus__find(perf_env__pmus(host_env()), val);
			if (pmu) {
				term_cpus = pmu->is_core && perf_cpu_map__is_empty(pmu->cpus)
					    ? cpu_map__online()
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

static void evsel_matcher__key(struct evsel_matcher *matcher, struct evsel *evsel,
			       struct counter_key *key)
{
	struct perf_pmu *pmu = evsel__find_pmu(evsel);

	counter_key__init_attr(key, pmu ? pmu->name : NULL, &evsel->core.attr);
	if (matcher->mode == EVSEL_MATCH_LIVE && matcher->evlist &&
	    evlist__core(matcher->evlist)->needs_map_propagation &&
	    evsel->evlist != matcher->evlist) {
		key->owned_cpus = evsel_propagated_cpus(evlist__core(matcher->evlist), evsel);
		key->cpus = key->owned_cpus;
	} else {
		key->cpus = !perf_cpu_map__is_empty(evsel->core.cpus)
			    ? evsel->core.cpus : evsel->core.pmu_cpus;
	}
	key->has_user_cpus = evsel->has_user_cpus;
	key->cgrp = evsel->cgrp;
	if (evsel->percore)
		key->modifiers |= COUNTER_KEY_MOD_PERCORE;
	if (evsel__is_retire_lat(evsel))
		key->modifiers |= COUNTER_KEY_MOD_RETIRE_LAT;
	if (evsel->precise_max)
		key->modifiers |= COUNTER_KEY_MOD_PRECISE_MAX;
	if (evsel->bpf_counter)
		key->modifiers |= COUNTER_KEY_MOD_BPF;
	if (key->type == PERF_TYPE_HARDWARE && pmu && pmu->is_core)
		legacy_hw_key(matcher, pmu->name, key->config, key);
}

/* Do @a, from the evsel being matched, and @b count the same thing? */
static bool counter_key__equal(const struct counter_key *a, const struct counter_key *b,
			       enum evsel_match_mode mode)
{
	unsigned int a_priv, b_priv;

	if (a->type != b->type || a->config != b->config ||
	    a->config1 != b->config1 || a->config2 != b->config2 ||
	    a->config3 != b->config3 || a->config4 != b->config4)
		return false;

	if ((a->type == PERF_TYPE_RAW || a->type >= PERF_TYPE_MAX) &&
	    !a->pmu_name != !b->pmu_name)
		return false;

	if (a->pmu_name && b->pmu_name && strcmp(a->pmu_name, b->pmu_name))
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

/**
 * evsel_matcher__add() - Add @evsel to the evsels that may be matched.
 * @matcher: The matcher.
 * @evsel: The evsel to add.
 */
static int evsel_matcher__add(struct evsel_matcher *matcher, struct evsel *evsel)
{
	struct evsel_matcher_entry *entry;

	if (matcher->nr_entries == matcher->max_entries) {
		size_t max_entries = matcher->max_entries ? matcher->max_entries * 2 : 16;
		struct evsel_matcher_entry *entries =
			realloc(matcher->entries, max_entries * sizeof(*entries));

		if (!entries)
			return -ENOMEM;
		matcher->entries = entries;
		matcher->max_entries = max_entries;
	}
	entry = &matcher->entries[matcher->nr_entries++];
	entry->evsel = evsel;
	evsel_matcher__key(matcher, evsel, &entry->key);
	if (matcher->mode == EVSEL_MATCH_RECORDED && !entry->key.has_user_cpus) {
		struct perf_cpu_map *user_cpus = recorded_evsel_user_cpus(evsel);

		if (user_cpus) {
			counter_key__exit(&entry->key);
			entry->key.owned_cpus = user_cpus;
			entry->key.cpus = user_cpus;
			entry->key.has_user_cpus = true;
		}
	}
	return 0;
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
	INIT_LIST_HEAD(&matcher->legacy_hw_keys);
	matcher->mode = mode;
	matcher->match_grouping = match_grouping;
	evlist__for_each_entry(evlist, evsel) {
		int ret = evsel_matcher__add(matcher, evsel);

		if (ret)
			return ret;
	}
	return 0;
}

static void evsel_matcher__exit(struct evsel_matcher *matcher)
{
	struct legacy_hw_key *pos, *tmp;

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
 * Does @pos have a metric_leader compatible with @evsel when @evsel's metric
 * leader has @metric_sources events and was mapped to @mapped_metric_leader?
 */
static bool metric_leader_compatible(const struct evsel *evsel, int metric_sources,
				     const struct evsel *mapped_metric_leader,
				     const struct evsel *pos)
{
	if (!evsel->metric_leader || metric_sources == 0)
		return true;

	if (evsel->metric_leader == evsel) {
		if (!pos->metric_leader)
			return true;
		return pos->metric_leader == pos && evsel__source_count(pos) == metric_sources;
	}

	if (!mapped_metric_leader)
		return false;
	if (!mapped_metric_leader->metric_leader)
		return !pos->metric_leader && pos != mapped_metric_leader;
	return pos->metric_leader == mapped_metric_leader;
}

static void own_evsel__metric_match_info(struct evsel **own, struct evsel **map, int nr,
					 const struct evsel *ev, int *metric_sources,
					 const struct evsel **mapped_metric_leader)
{
	int count = 0;

	*metric_sources = 0;
	*mapped_metric_leader = NULL;
	if (!ev->metric_leader)
		return;

	for (int i = 0; i < nr; i++) {
		if (own[i]->metric_leader == ev->metric_leader)
			count++;
		if (own[i] == ev->metric_leader)
			*mapped_metric_leader = map[i];
	}
	*metric_sources = count;
}

enum evsel_group_match {
	EVSEL_GROUP_MATCH_UNGROUPED,
	EVSEL_GROUP_MATCH_ANY,
	EVSEL_GROUP_MATCH_FORCED_LEADER,
};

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
	struct evsel *best = NULL;
	struct counter_key key;
	bool grouped = evsel__is_grouped(evsel);
	bool fake = evsel->pmu && perf_pmu__is_fake(evsel->pmu);
	int best_score = -1;

	evsel_matcher__key(matcher, evsel, &key);
	for (size_t i = 0; i < matcher->nr_entries; i++) {
		struct evsel_matcher_entry *entry = &matcher->entries[i];
		struct evsel *pos = entry->evsel;
		int score;

		if (pos == evsel || (leader && evsel__leader(pos) != leader))
			continue;

		/*
		 * When measuring live events, don't match an ungrouped event to
		 * a member of a group, as the group may multiplex differently
		 * from the metric's other events.
		 */
		if (matcher->mode == EVSEL_MATCH_LIVE && !leader &&
		    group_match == EVSEL_GROUP_MATCH_UNGROUPED &&
		    evsel__is_grouped(pos))
			continue;

		if (group_match == EVSEL_GROUP_MATCH_FORCED_LEADER &&
		    (!evsel__is_group_leader(pos) || !evsel__is_forced_group(pos)))
			continue;

		if (matcher->mode == EVSEL_MATCH_RECORDED && !pos->supported)
			continue;

		/* Skip if the evsels don't program the same counter. */
		if (!counter_key__equal(&key, &entry->key, matcher->mode))
			continue;

		if (!metric_leader_compatible(evsel, metric_sources, mapped_metric_leader, pos))
			continue;

		/* The encoding of events on a fake PMU, used in testing, is meaningless. */
		if ((fake || (pos->pmu && perf_pmu__is_fake(pos->pmu))) &&
		    !evsel__shares_metric_id(evsel, pos))
			continue;

		score = (!strcmp(evsel__name(evsel), evsel__name(pos)) ? 32 : 0) +
			(key.exclude == entry->key.exclude ? 16 : 0) +
			evsel__count_score(pos) * 4 +
			(perf_cpu_map__equal(key.cpus, entry->key.cpus) ? 2 : 0) +
			(matcher->match_grouping && grouped == evsel__is_grouped(pos) ? 1 : 0);
		if (score > best_score) {
			best = pos;
			best_score = score;
		}
	}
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
 * @own: Events of the metric being matched.
 * @map: Matched replacements of @own.
 * @nr: Number of events in @own.
 * @out: Array, in the order of the group members, of the matched evsels.
 */
static bool evsel_matcher__find_group(struct evsel_matcher *matcher, struct evsel *leader,
				      struct evsel **own, struct evsel **map, int nr,
				      struct evsel **out)
{
	for (size_t i = 0; i < matcher->nr_entries; i++) {
		struct evsel *pos_leader = matcher->entries[i].evsel;
		struct evsel *member;
		bool found = true;
		int j = 0;

		if (!evsel__is_group_leader(pos_leader) ||
		    pos_leader->core.nr_members < leader->core.nr_members)
			continue;

		for_each_group_evsel(member, leader) {
			int metric_sources;
			const struct evsel *mapped_leader;

			own_evsel__metric_match_info(own, map, nr, member,
						     &metric_sources, &mapped_leader);
			out[j] = evsel_matcher__find_for_metric(matcher, member, pos_leader,
								metric_sources, mapped_leader,
								EVSEL_GROUP_MATCH_ANY);
			if (!out[j]) {
				for (int k = 0; k < j; k++)
					out[k] = NULL;
				found = false;
				break;
			}
			j++;
		}
		if (found)
			return true;
	}
	return false;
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
	for (unsigned int i = 0; i < rblist__nr_entries(metric_events); i++) {
		struct rb_node *nd = rblist__entry(metric_events, i);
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

static int find_matching_metrics_args__init(struct find_matching_metrics_args *args,
					    struct evlist *evlist, bool system_wide,
					    bool match_grouping)
{
	args->evlist = evlist;
	args->system_wide = system_wide;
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

	ret = metricgroup__for_each_metric(perf_env__pmus(env), pmu_metrics_table__find(),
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

static void append_recorded_metric_str(char **rec_metrics, const char *m_arg)
{
	char *tmp = NULL;

	if (!m_arg)
		return;
	if (!*rec_metrics) {
		*rec_metrics = strdup(m_arg);
	} else if (asprintf(&tmp, "%s,%s", *rec_metrics, m_arg) >= 0) {
		free(*rec_metrics);
		*rec_metrics = tmp;
	}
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
	char *rec_metrics = NULL;
	bool rec_transaction = false, rec_smi = false, rec_topdown = false;
	bool rec_null = false, has_events = false, had_rec_metrics = false;
	bool rec_metric_only = false, rec_force_metric_only = false;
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

	for (int i = 2; i < argc && argv[i]; i++) {
		const char *arg = argv[i];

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
				} else if (strchr("ptbrCxGoID", *p)) {
					if (!p[1])
						i++;
					break;
				}
			}
			continue;
		}

		if (!strcmp(arg, "--metrics") || strstarts(arg, "--metrics=")) {
			const char *m_arg = arg[9] == '=' ? arg + 10
							  : (i + 1 < argc ? argv[++i] : NULL);

			append_recorded_metric_str(&rec_metrics, m_arg);
		} else if (!strcmp(arg, "--transaction")) {
			rec_transaction = true;
		} else if (!strcmp(arg, "--smi-cost")) {
			rec_smi = true;
		} else if (!strcmp(arg, "--topdown")) {
			rec_topdown = true;
		} else if (!strcmp(arg, "--td-level") || strstarts(arg, "--td-level=")) {
			const char *td_arg = arg[10] == '=' ? arg + 11
							    : (i + 1 < argc ? argv[++i] : NULL);

			if (td_arg)
				rec_td_level = strtoul(td_arg, NULL, 10);
		} else if (!strcmp(arg, "--detailed")) {
			rec_detailed++;
		} else if (!strcmp(arg, "--null")) {
			rec_null = true;
		} else if (!strcmp(arg, "--metric-only")) {
			rec_metric_only = true;
			rec_force_metric_only = true;
		} else if (!strcmp(arg, "--no-metric-only")) {
			rec_metric_only = false;
			rec_force_metric_only = true;
		} else if (!strcmp(arg, "--metric-no-group")) {
			rec_no_group = true;
		} else if (!strcmp(arg, "--no-metric-no-group")) {
			rec_no_group = false;
		} else if (!strcmp(arg, "--metric-no-merge")) {
			rec_no_merge = true;
		} else if (!strcmp(arg, "--no-metric-no-merge")) {
			rec_no_merge = false;
		} else if (!strcmp(arg, "--metric-no-threshold")) {
			rec_no_threshold = true;
		} else if (!strcmp(arg, "--no-metric-no-threshold")) {
			rec_no_threshold = false;
		} else if (!strcmp(arg, "--cputype") || strstarts(arg, "--cputype=")) {
			const char *cpu_arg = arg[9] == '=' ? arg + 10
							    : (i + 1 < argc ? argv[++i] : NULL);

			if (cpu_arg) {
				const struct perf_pmu *pmu =
					perf_pmus__pmu_for_pmu_filter(pmus, cpu_arg);

				pmu_filter = pmu ? pmu->name : cpu_arg;
				cputype_filter = true;
			}
		} else if (!strcmp(arg, "--pmu-filter") || strstarts(arg, "--pmu-filter=")) {
			pmu_filter = arg[12] == '=' ? arg + 13
						    : (i + 1 < argc ? argv[++i] : NULL);
			cputype_filter = false;
		} else if (!strcmp(arg, "--event") || strstarts(arg, "--event=") ||
			   !strcmp(arg, "--pfm-events") || strstarts(arg, "--pfm-events=")) {
			has_events = true;
			if (!strchr(arg, '='))
				i++;
		} else if (!strcmp(arg, "--iostat") || strstarts(arg, "--iostat=")) {
			has_events = true;
		} else if (!strchr(arg, '=') &&
			   (!strcmp(arg, "--filter") || !strcmp(arg, "--pid") ||
			    !strcmp(arg, "--tid") || !strcmp(arg, "--bpf-prog") ||
			    !strcmp(arg, "--bpf-attr-map") || !strcmp(arg, "--repeat") ||
			    !strcmp(arg, "--cpu") || !strcmp(arg, "--field-separator") ||
			    !strcmp(arg, "--cgroup") || !strcmp(arg, "--for-each-cgroup") ||
			    !strcmp(arg, "--output") || !strcmp(arg, "--log-fd") ||
			    !strcmp(arg, "--pre") || !strcmp(arg, "--post") ||
			    !strcmp(arg, "--interval-print") || !strcmp(arg, "--interval-count") ||
			    !strcmp(arg, "--timeout") || !strcmp(arg, "--delay") ||
			    !strcmp(arg, "--tpebs-mode") || !strcmp(arg, "--control"))) {
			i++;
		}
	}

	if (rec_force_metric_only && metric_only)
		*metric_only = rec_metric_only;

	if (rec_metrics) {
		had_rec_metrics = true;
		if (!all_metrics) {
			metricgroup__add_matching_metric_groups(evlist, pmu_filter,
								cputype_filter, rec_metrics,
								rec_no_group, rec_no_merge,
								rec_no_threshold, system_wide,
								/*default_metricgroup=*/false);
		}
		zfree(&rec_metrics);
	}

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
		if (!rec_td_level)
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
	} else if (!has_events && !had_rec_metrics && !rec_null) {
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

		if (!strstr(ev->name, "metric-id="))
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
		ev = tool_pmu__str_to_event(id);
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
				if (!no_group) {
					ret = strbuf_addch(events, ',');
					RETURN_IF_NON_ZERO(ret);
				}
				no_group = false;
				ret = strbuf_addstr(events, tool_pmu__event_to_str(i));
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
			pending = realloc(pending,
					(pending_cnt + 1) * sizeof(struct to_resolve));
			if (!pending)
				return -ENOMEM;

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
		root_metric = metric__new(pm, modifier, metric_no_group, metric_no_threshold,
					  runtime, user_requested_cpu_list, system_wide, fake_pmu);
		if (!root_metric)
			return -ENOMEM;

	} else {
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
		root_metric->metric_refs = realloc(root_metric->metric_refs,
						(cnt + 2) * sizeof(struct metric_ref));
		if (!root_metric->metric_refs)
			return -ENOMEM;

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
		if (!expr__get_id(left->pctx, tool_pmu__event_to_str(i), &data))
			left_count--;
	}

	right_count = hashmap__size(right->pctx->ids);
	tool_pmu__for_each_event(i) {
		if (!expr__get_id(right->pctx, tool_pmu__event_to_str(i), &data))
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

/* Find @evsel in @own and return its replacement in @map, or itself if none. */
static struct evsel *own_evsel__mapped(struct evsel **own, struct evsel **map, int nr,
				       struct evsel *evsel)
{
	for (int i = 0; i < nr; i++) {
		if (own[i] == evsel)
			return map[i] ?: evsel;
	}
	return evsel;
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
				       struct evsel **own, struct evsel **map,
				       struct evsel **extend_leader, int nr, int start)
{
	int metric_sources;
	const struct evsel *mapped_leader;
	struct evsel *pos_leader;

	own_evsel__metric_match_info(own, map, nr, ev, &metric_sources, &mapped_leader);
	pos_leader = evsel_matcher__find_for_metric(matcher, ev, /*leader=*/NULL,
						    metric_sources, mapped_leader,
						    EVSEL_GROUP_MATCH_FORCED_LEADER);
	if (!pos_leader)
		return;

	map[start] = pos_leader;
	for (int j = start + 1; j < nr && evsel__leader(own[j]) == ev; j++) {
		own_evsel__metric_match_info(own, map, nr, own[j],
					     &metric_sources, &mapped_leader);
		map[j] = evsel_matcher__find_for_metric(matcher, own[j], pos_leader,
							metric_sources, mapped_leader,
							EVSEL_GROUP_MATCH_ANY);
		if (map[j])
			continue;
		if (evsel_matcher__find(matcher, own[j], pos_leader)) {
			for (int k = start; k < j; k++) {
				map[k] = NULL;
				extend_leader[k] = NULL;
			}
			return;
		}
		extend_leader[j] = pos_leader;
	}
}

/* Match an ungrouped event (and any multi-PMU siblings) to an earlier event of this metric. */
static bool metric__match_ungrouped_intra(struct evsel_matcher *matcher, struct evsel **own,
					  struct evsel **map, struct evsel **extend_leader,
					  int nr, int idx)
{
	struct evsel *ev = own[idx];
	const struct evsel *mapped_leader;
	struct evsel *cand;
	int metric_sources;

	if (!evsel__is_group_leader(ev) || ev->core.nr_members > 1 ||
	    (ev->metric_leader && ev->metric_leader != ev))
		return false;

	own_evsel__metric_match_info(own, map, nr, ev, &metric_sources, &mapped_leader);
	cand = evsel_matcher__find_for_metric(matcher, ev, /*leader=*/NULL,
					      metric_sources, mapped_leader,
					      EVSEL_GROUP_MATCH_UNGROUPED);
	if (!cand)
		return false;

	for (int j = idx + 1; metric_sources > 1 && j < nr; j++) {
		if (own[j]->metric_leader != ev)
			continue;
		if (map[j] || extend_leader[j] || !evsel__is_group_leader(own[j]) ||
		    own[j]->core.nr_members > 1 ||
		    !evsel_matcher__find_for_metric(matcher, own[j], /*leader=*/NULL,
						    metric_sources, cand,
						    EVSEL_GROUP_MATCH_UNGROUPED))
			return false;
	}

	map[idx] = cand;
	for (int j = idx + 1; metric_sources > 1 && j < nr; j++) {
		if (own[j]->metric_leader == ev) {
			map[j] = evsel_matcher__find_for_metric(matcher, own[j], /*leader=*/NULL,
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
	int nr = evlist__nr_entries(m->evlist);
	struct evsel **own, **map, **extend_leader;
	struct evsel *ev, *first_hw_leader = NULL;
	bool changed, single_hw_metric = true;
	int i = 0, j, ret = 0;

	if (!nr)
		return 0;

	own = calloc(nr, sizeof(*own));
	map = calloc(nr, sizeof(*map));
	extend_leader = calloc(nr, sizeof(*extend_leader));
	if (!own || !map || !extend_leader) {
		ret = -ENOMEM;
		goto out;
	}
	evlist__for_each_entry(m->evlist, ev) {
		if (!evsel__is_tool(ev)) {
			struct evsel *ml = ev->metric_leader ?: ev;

			if (!first_hw_leader)
				first_hw_leader = ml;
			else if (ml != first_hw_leader)
				single_hw_metric = false;
		}
		own[i++] = ev;
	}

	for (i = 0; matcher && i < nr; i++) {
		int metric_sources;
		const struct evsel *mapped_leader;

		ev = own[i];
		if (!evsel__is_group_leader(ev))
			continue;

		if (ev->core.nr_members > 1) {
			if (!evsel_matcher__find_group(matcher, ev, own, map, nr, &map[i]) &&
			    !m->group_events && evsel__is_forced_group(ev)) {
				metric__match_forced_group(matcher, ev, own, map,
							   extend_leader, nr, i);
			}
		} else {
			if (!m->group_events && evsel__is_forced_group(ev)) {
				metric__match_forced_group(matcher, ev, own, map,
							   extend_leader, nr, i);
			}
			if (!map[i]) {
				enum evsel_group_match group_match =
					(m->group_events || evsel__is_forced_group(ev)) &&
					single_hw_metric && !evsel__is_tool(ev)
					? EVSEL_GROUP_MATCH_ANY
					: EVSEL_GROUP_MATCH_UNGROUPED;

				own_evsel__metric_match_info(own, map, nr, ev,
							     &metric_sources, &mapped_leader);
				map[i] = evsel_matcher__find_for_metric(matcher, ev,
									/*leader=*/NULL,
									metric_sources,
									mapped_leader,
									group_match);
			}
		}
	}

	/*
	 * All events sharing a metric_leader across PMUs must either be
	 * replaced together or kept together so metric_leader and source_count
	 * remain consistent.
	 */
	do {
		changed = false;
		for (i = 0; i < nr; i++) {
			struct evsel *ml = own[i]->metric_leader;
			int l_idx = -1;

			if (!ml || ml == own[i])
				continue;
			for (j = 0; j < nr; j++) {
				if (own[j] == ml) {
					l_idx = j;
					break;
				}
			}
			if (l_idx < 0 || !map[i] == !map[l_idx])
				continue;
			for (j = 0; j < nr; j++) {
				struct evsel *grp;

				if (own[j]->metric_leader != ml)
					continue;
				grp = evsel__leader(own[j]);
				for (int k = 0; k < nr; k++) {
					if (evsel__leader(own[k]) == grp &&
					    (map[k] || extend_leader[k])) {
						map[k] = NULL;
						extend_leader[k] = NULL;
						changed = true;
					}
				}
			}
		}
	} while (changed);

	/* Move the events not replaced, making them available to match. */
	for (i = 0; i < nr; i++) {
		if (map[i])
			continue;
		if (matcher && extend_leader[i]) {
			int metric_sources;
			const struct evsel *mapped_leader;

			own_evsel__metric_match_info(own, map, nr, own[i],
						     &metric_sources, &mapped_leader);
			map[i] = evsel_matcher__find_for_metric(matcher, own[i], extend_leader[i],
								metric_sources, mapped_leader,
								EVSEL_GROUP_MATCH_ANY);
			if (map[i]) {
				extend_leader[i] = NULL;
				continue;
			}
		} else if (matcher &&
			   metric__match_ungrouped_intra(matcher, own, map, extend_leader, nr, i)) {
			continue;
		}
		evlist__remove(m->evlist, own[i]);
		if (extend_leader[i])
			evlist__add_to_group(perf_evlist, extend_leader[i], own[i]);
		else
			evlist__add(perf_evlist, own[i]);
		if (matcher && !list_empty(&own[i]->core.node)) {
			ret = evsel_matcher__add(matcher, own[i]);
			if (ret)
				goto out;
		}
	}

	/*
	 * Update first_wildcard_match on kept events if the first match was
	 * replaced and will be freed.
	 */
	for (i = 0; i < nr; i++) {
		struct evsel *fwm = own[i]->first_wildcard_match;

		if (map[i] || !fwm)
			continue;
		if (own_evsel__mapped(own, map, nr, fwm) == fwm)
			continue;
		own[i]->first_wildcard_match = NULL;
		for (j = i + 1; j < nr; j++) {
			if (own[j]->first_wildcard_match == fwm)
				own[j]->first_wildcard_match = own[i];
		}
	}

	/* Fix up the metric ids and metric leaders of the events. */
	for (i = 0; i < nr; i++) {
		struct evsel *leader = own[i]->metric_leader;

		if (leader)
			leader = own_evsel__mapped(own, map, nr, leader);
		if (!map[i]) {
			own[i]->metric_leader = leader;
			continue;
		}
		pr_debug("Using event %s for metric %s's event %s\n",
			 evsel__name(map[i]), m->metric_name, evsel__name(own[i]));
		ret = evsel__copy_metric_ids(map[i], own[i]);
		if (ret)
			goto out;
		if (own[i]->collect_stat)
			map[i]->collect_stat = true;
		if (leader && !map[i]->metric_leader)
			map[i]->metric_leader = leader;
	}

	/*
	 * Different events of the metric may be replaced by the same event,
	 * whose metric ids are those of both. Only keep the first so the
	 * event's value isn't counted more than once.
	 */
	for (i = 0, j = 0; m->metric_events[i]; i++) {
		struct evsel *mapped = own_evsel__mapped(own, map, nr, m->metric_events[i]);
		bool dup = false;

		for (int k = 0; k < j; k++) {
			if (m->metric_events[k] == mapped) {
				dup = true;
				break;
			}
		}
		if (!dup)
			m->metric_events[j++] = mapped;
	}
	m->metric_events[j] = NULL;

	/* Free the replaced events. */
	for (i = 0; i < nr; i++) {
		if (map[i]) {
			evlist__remove(m->evlist, own[i]);
			evsel__put(own[i]);
		}
	}
out:
	free(own);
	free(map);
	free(extend_leader);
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
	ret = evsel_matcher__init(&matcher, perf_evlist, EVSEL_MATCH_LIVE,
				  /*match_grouping=*/true);
	if (ret)
		goto out;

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
		struct metric_event *me;
		struct metric_expr *expr;

		me = metricgroup__lookup(evlist__metric_events(perf_evlist),
					 pick_display_evsel(&metric_list, m->metric_events),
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
		me->is_default = is_default;
		list_add(&expr->nd, &me->head);
	}

out:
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
	const struct pmu_metrics_table *table = pmu_metrics_table__find();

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
	const struct pmu_metrics_table *table = pmu_metrics_table__find();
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
