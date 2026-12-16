// SPDX-License-Identifier: GPL-2.0
#include <linux/compiler.h>
#include <linux/zalloc.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <perf/cpumap.h>
#include <perf/evlist.h>
#include <perf/threadmap.h>
#include "cpumap.h"
#include "evsel.h"
#include "metricgroup.h"
#include "parse-events.h"
#include "pmu.h"
#include "target.h"
#include "tests.h"
#include "pmu-events/pmu-events.h"
#include "evlist.h"
#include "rblist.h"
#include "debug.h"
#include "expr.h"
#include "stat.h"
#include "pmus.h"

struct value {
	const char	*event;
	u64		 val;
};

static u64 find_value(const char *name, struct value *values)
{
	struct value *v = values;

	while (v->event) {
		if (!strcmp(name, v->event))
			return v->val;
		v++;
	}
	return 0;
}

static void load_runtime_stat(struct evlist *evlist, struct value *vals)
{
	struct evsel *evsel;
	u64 count;

	evlist__alloc_aggr_stats(evlist, 1);
	evlist__for_each_entry(evlist, evsel) {
		count = find_value(evsel->name, vals);
		evsel->supported = true;
		evsel->stats->aggr->counts.val = count;
		evsel->stats->aggr->counts.ena = 1;
		evsel->stats->aggr->counts.run = 1;
	}
}

static double compute_single(struct evlist *evlist, const char *name)
{
	struct metric_expr *mexp;
	struct metric_event *me;
	struct evsel *evsel;

	evlist__for_each_entry(evlist, evsel) {
		me = metricgroup__lookup(evlist__metric_events(evlist), evsel, false);
		if (me != NULL) {
			list_for_each_entry (mexp, &me->head, nd) {
				if (strcmp(mexp->metric_name, name))
					continue;
				return test_generic_metric(mexp, 0);
			}
		}
	}
	return 0.;
}

static int __compute_metric(const char *name, struct value *vals,
			    const char *name1, double *ratio1,
			    const char *name2, double *ratio2)
{
	const struct pmu_metrics_table *pme_test;
	struct perf_cpu_map *cpus;
	struct evlist *evlist;
	int err;

	/*
	 * We need to prepare evlist for stat mode running on CPU 0
	 * because that's where all the stats are going to be created.
	 */
	evlist = evlist__new();
	if (!evlist)
		return -ENOMEM;

	cpus = perf_cpu_map__new("0");
	if (!cpus) {
		evlist__put(evlist);
		return -ENOMEM;
	}

	perf_evlist__set_maps(evlist__core(evlist), cpus, NULL);

	/* Parse the metric into metric_events list. */
	pme_test = find_core_metrics_table("testarch", "testcpu");
	err = metricgroup__parse_groups_test(evlist, pme_test, name,
					     /*cputype_filter=*/false);
	if (err)
		goto out;

	err = evlist__alloc_stats(/*config=*/NULL, evlist, /*alloc_raw=*/false);
	if (err)
		goto out;

	/* Load the runtime stats with given numbers for events. */
	load_runtime_stat(evlist, vals);

	/* And execute the metric */
	if (name1 && ratio1)
		*ratio1 = compute_single(evlist, name1);
	if (name2 && ratio2)
		*ratio2 = compute_single(evlist, name2);

out:
	/* ... cleanup. */
	evlist__free_stats(evlist);
	perf_cpu_map__put(cpus);
	evlist__put(evlist);
	return err;
}

static int compute_metric(const char *name, struct value *vals, double *ratio)
{
	return __compute_metric(name, vals, name, ratio, NULL, NULL);
}

static int compute_metric_group(const char *name, struct value *vals,
				const char *name1, double *ratio1,
				const char *name2, double *ratio2)
{
	return __compute_metric(name, vals, name1, ratio1, name2, ratio2);
}

static int test_ipc(void)
{
	double ratio;
	struct value vals[] = {
		{ .event = "inst_retired.any",        .val = 300 },
		{ .event = "cpu_clk_unhalted.thread", .val = 200 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to compute metric",
			compute_metric("IPC", vals, &ratio) == 0);

	TEST_ASSERT_VAL("IPC failed, wrong ratio",
			ratio == 1.5);
	return 0;
}

static int test_frontend(void)
{
	double ratio;
	struct value vals[] = {
		{ .event = "idq_uops_not_delivered.core",        .val = 300 },
		{ .event = "cpu_clk_unhalted.thread",            .val = 200 },
		{ .event = "cpu_clk_unhalted.one_thread_active", .val = 400 },
		{ .event = "cpu_clk_unhalted.ref_xclk",          .val = 600 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to compute metric",
			compute_metric("Frontend_Bound_SMT", vals, &ratio) == 0);

	TEST_ASSERT_VAL("Frontend_Bound_SMT failed, wrong ratio",
			ratio == 0.45);
	return 0;
}

static int test_cache_miss_cycles(void)
{
	double ratio;
	struct value vals[] = {
		{ .event = "l1d-loads-misses",  .val = 300 },
		{ .event = "l1i-loads-misses",  .val = 200 },
		{ .event = "inst_retired.any",  .val = 400 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to compute metric",
			compute_metric("cache_miss_cycles", vals, &ratio) == 0);

	TEST_ASSERT_VAL("cache_miss_cycles failed, wrong ratio",
			ratio == 1.25);
	return 0;
}


/*
 * DCache_L2_All_Hits = l2_rqsts.demand_data_rd_hit + l2_rqsts.pf_hit + l2_rqsts.rfo_hi
 * DCache_L2_All_Miss = max(l2_rqsts.all_demand_data_rd - l2_rqsts.demand_data_rd_hit, 0) +
 *                      l2_rqsts.pf_miss + l2_rqsts.rfo_miss
 * DCache_L2_All      = dcache_l2_all_hits + dcache_l2_all_miss
 * DCache_L2_Hits     = d_ratio(dcache_l2_all_hits, dcache_l2_all)
 * DCache_L2_Misses   = d_ratio(dcache_l2_all_miss, dcache_l2_all)
 *
 * l2_rqsts.demand_data_rd_hit = 100
 * l2_rqsts.pf_hit             = 200
 * l2_rqsts.rfo_hi             = 300
 * l2_rqsts.all_demand_data_rd = 400
 * l2_rqsts.pf_miss            = 500
 * l2_rqsts.rfo_miss           = 600
 *
 * DCache_L2_All_Hits = 600
 * DCache_L2_All_Miss = MAX(400 - 100, 0) + 500 + 600 = 1400
 * DCache_L2_All      = 600 + 1400  = 2000
 * DCache_L2_Hits     = 600 / 2000  = 0.3
 * DCache_L2_Misses   = 1400 / 2000 = 0.7
 */
static int test_dcache_l2(void)
{
	double ratio;
	struct value vals[] = {
		{ .event = "l2_rqsts.demand_data_rd_hit", .val = 100 },
		{ .event = "l2_rqsts.pf_hit",             .val = 200 },
		{ .event = "l2_rqsts.rfo_hit",            .val = 300 },
		{ .event = "l2_rqsts.all_demand_data_rd", .val = 400 },
		{ .event = "l2_rqsts.pf_miss",            .val = 500 },
		{ .event = "l2_rqsts.rfo_miss",           .val = 600 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to compute metric",
			compute_metric("DCache_L2_Hits", vals, &ratio) == 0);

	TEST_ASSERT_VAL("DCache_L2_Hits failed, wrong ratio",
			ratio == 0.3);

	TEST_ASSERT_VAL("failed to compute metric",
			compute_metric("DCache_L2_Misses", vals, &ratio) == 0);

	TEST_ASSERT_VAL("DCache_L2_Misses failed, wrong ratio",
			ratio == 0.7);
	return 0;
}

static int test_recursion_fail(void)
{
	double ratio;
	struct value vals[] = {
		{ .event = "inst_retired.any",        .val = 300 },
		{ .event = "cpu_clk_unhalted.thread", .val = 200 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to find recursion",
			compute_metric("M1", vals, &ratio) == -1);

	TEST_ASSERT_VAL("failed to find recursion",
			compute_metric("M3", vals, &ratio) == -1);
	return 0;
}

static int test_memory_bandwidth(void)
{
	double ratio;
	struct value vals[] = {
		{ .event = "l1d.replacement", .val = 4000000 },
		{ .event = "duration_time",  .val = 200000000 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to compute metric",
			compute_metric("L1D_Cache_Fill_BW", vals, &ratio) == 0);
	TEST_ASSERT_VAL("L1D_Cache_Fill_BW, wrong ratio",
			1.28 == ratio);

	return 0;
}

static int test_metric_group(void)
{
	double ratio1, ratio2;
	struct value vals[] = {
		{ .event = "cpu_clk_unhalted.thread", .val = 200 },
		{ .event = "l1d-loads-misses",        .val = 300 },
		{ .event = "l1i-loads-misses",        .val = 200 },
		{ .event = "inst_retired.any",        .val = 400 },
		{ .event = NULL, },
	};

	TEST_ASSERT_VAL("failed to find recursion",
			compute_metric_group("group1", vals,
					     "IPC", &ratio1,
					     "cache_miss_cycles", &ratio2) == 0);

	TEST_ASSERT_VAL("group IPC failed, wrong ratio",
			ratio1 == 2.0);

	TEST_ASSERT_VAL("group cache_miss_cycles failed, wrong ratio",
			ratio2 == 1.25);
	return 0;
}

/**
 * test_aggr_cpu_id() - Build a synthetic per-CPU aggregation ID.
 * @cpu: CPU number to populate in the returned aggregation ID.
 * @data: Unused callback context.
 *
 * Avoids reading sysfs topology so the test remains independent of platform
 * physical_package_id availability.
 *
 * Return: An empty &struct aggr_cpu_id with only @cpu populated.
 */
static struct aggr_cpu_id test_aggr_cpu_id(struct perf_cpu cpu, void *data __maybe_unused)
{
	struct aggr_cpu_id id = aggr_cpu_id__empty();

	id.cpu = cpu;
	return id;
}

/**
 * test_aggr_get_cpu() - &struct perf_stat_config.aggr_get_id wrapper for tests.
 * @config: Perf stat configuration (unused).
 * @cpu: CPU number to convert to an aggregation ID.
 *
 * Return: Synthetic &struct aggr_cpu_id from test_aggr_cpu_id().
 */
static struct aggr_cpu_id test_aggr_get_cpu(struct perf_stat_config *config __maybe_unused,
					    struct perf_cpu cpu)
{
	return test_aggr_cpu_id(cpu, /*data=*/NULL);
}

/**
 * test_metric_split_cpus_display() - Verify non-metric-only split-CPU display.
 *
 * Verifies that when a metric combines events scoped to different CPUs/sockets
 * and is attached to one event as its display evsel, non---metric-only output
 * still prints the metric for the other event's CPU instead of skipping it as
 * a zero counter, without triggering print_free_counters_hint.
 *
 * Return: %0 on success (or if fewer than two CPUs exist), or %-1 on failure.
 */
static int test_metric_split_cpus_display(void)
{
	struct perf_pmu *core_pmu = perf_pmus__find_core_pmu();
	struct perf_cpu_map *online = NULL, *pmu_cpus = NULL, *two_cpus = NULL;
	struct perf_thread_map *threads = NULL;
	struct perf_cpu cpu0, cpu1;
	struct evlist *evlist = NULL;
	struct evsel *ev0, *ev1;
	struct evsel **metric_events = NULL;
	struct metric_event *me;
	struct metric_expr *mexp = NULL;
	struct stats walltime_stats = {};
	struct perf_stat_config config = {
		.aggr_mode = AGGR_NONE,
		.aggr_get_id = test_aggr_get_cpu,
		.system_wide = true,
		.run_count = 1,
		.walltime_nsecs_stats = &walltime_stats,
	};
	struct target target = {
		.system_wide = true,
	};
	struct parse_events_error err;
	char buf[256], expected0[64], expected1[64];
	char *out_buf = NULL;
	size_t out_size = 0;
	FILE *fp = NULL;
	int ret = -1;

	if (!core_pmu)
		return 0;

	online = cpu_map__online();
	pmu_cpus = perf_cpu_map__is_empty(core_pmu->cpus)
		   ? perf_cpu_map__get(online)
		   : perf_cpu_map__intersect(core_pmu->cpus, online);
	if (perf_cpu_map__nr(pmu_cpus) < 2) {
		ret = 0;
		goto out;
	}

	cpu0 = perf_cpu_map__cpu(pmu_cpus, 0);
	cpu1 = perf_cpu_map__cpu(pmu_cpus, 1);

	evlist = evlist__new();
	if (!evlist)
		goto out;

	snprintf(buf, sizeof(buf), "%s/cycles,cpu=%d/,%s/instructions,cpu=%d/",
		 core_pmu->name, cpu0.cpu, core_pmu->name, cpu1.cpu);
	parse_events_error__init(&err);
	if (parse_events(evlist, buf, &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	if (evlist__nr_entries(evlist) != 2)
		goto out;
	ev0 = evlist__first(evlist);
	ev1 = evsel__next(ev0);

	snprintf(buf, sizeof(buf), "%d,%d", cpu0.cpu, cpu1.cpu);
	two_cpus = perf_cpu_map__new(buf);
	threads = perf_thread_map__new_dummy();
	if (!two_cpus || !threads)
		goto out;
	perf_evlist__set_maps(evlist__core(evlist), /*cpus=*/NULL, threads);

	config.aggr_map = cpu_aggr_map__new(two_cpus, test_aggr_cpu_id, /*data=*/NULL,
					    /*needs_sort=*/false);
	if (!config.aggr_map || config.aggr_map->nr != 2)
		goto out;

	if (evlist__alloc_stats(&config, evlist, /*alloc_raw=*/true))
		goto out;

	/* ev0 only counted on aggr index 0 (cpu0); ev1 only on index 1 (cpu1). */
	ev0->supported = true;
	ev0->stats->aggr[0].counts.val = 100;
	ev0->stats->aggr[0].counts.ena = 100;
	ev0->stats->aggr[0].counts.run = 100;
	ev0->stats->aggr[0].nr = 1;
	ev0->stats->aggr[1].counts.val = 0;
	ev0->stats->aggr[1].counts.ena = 0;
	ev0->stats->aggr[1].counts.run = 0;
	ev0->stats->aggr[1].nr = 0;

	ev1->supported = true;
	ev1->stats->aggr[0].counts.val = 0;
	ev1->stats->aggr[0].counts.ena = 0;
	ev1->stats->aggr[0].counts.run = 0;
	ev1->stats->aggr[0].nr = 0;
	ev1->stats->aggr[1].counts.val = 200;
	ev1->stats->aggr[1].counts.ena = 100;
	ev1->stats->aggr[1].counts.run = 100;
	ev1->stats->aggr[1].nr = 1;

	/* Attach a metric referencing both ev0 and ev1 to ev0. */
	me = metricgroup__lookup(evlist__metric_events(evlist), ev0, /*create=*/true);
	if (!me)
		goto out;
	mexp = zalloc(sizeof(*mexp));
	metric_events = calloc(3, sizeof(*metric_events));
	if (!mexp || !metric_events) {
		free(mexp);
		free(metric_events);
		goto out;
	}
	metric_events[0] = ev0;
	metric_events[1] = ev1;
	mexp->metric_name = strdup("test_split_metric");
	if (!mexp->metric_name) {
		free(mexp);
		free(metric_events);
		goto out;
	}
	mexp->metric_expr = "42";
	mexp->metric_events = metric_events;
	list_add_tail(&mexp->nd, &me->head);

	fp = open_memstream(&out_buf, &out_size);
	if (!fp)
		goto out;
	config.output = fp;

	evlist__print_counters(evlist, &config, &target, /*ts=*/NULL, /*argc=*/0, /*argv=*/NULL);
	fclose(fp);
	fp = NULL;

	snprintf(expected0, sizeof(expected0), "CPU%d", cpu0.cpu);
	snprintf(expected1, sizeof(expected1), "CPU%d", cpu1.cpu);
	if (!out_buf || !strstr(out_buf, expected0) || !strstr(out_buf, expected1)) {
		pr_debug("Missing expected CPU output in:\n%s\n", out_buf ?: "(null)");
		goto out;
	}
	/* Verify the metric name was printed for both CPUs (at least twice). */
	{
		const char *first = strstr(out_buf, "test_split_metric");
		const char *second = first ? strstr(first + 1, "test_split_metric") : NULL;

		if (!first || !second) {
			pr_debug("Expected test_split_metric on both CPUs in:\n%s\n", out_buf);
			goto out;
		}
	}

	if (config.print_free_counters_hint) {
		pr_debug("Unexpected free counters hint for split-CPU metric\n");
		goto out;
	}

	ret = 0;
out:
	if (fp)
		fclose(fp);
	free(out_buf);
	free(config.aggr_map);
	if (evlist) {
		evlist__free_stats(evlist);
		evlist__put(evlist);
	}
	perf_thread_map__put(threads);
	perf_cpu_map__put(two_cpus);
	perf_cpu_map__put(pmu_cpus);
	perf_cpu_map__put(online);
	return ret;
}

static int test__parse_metric(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	TEST_ASSERT_VAL("IPC failed", test_ipc() == 0);
	TEST_ASSERT_VAL("frontend failed", test_frontend() == 0);
	TEST_ASSERT_VAL("DCache_L2 failed", test_dcache_l2() == 0);
	TEST_ASSERT_VAL("recursion fail failed", test_recursion_fail() == 0);
	TEST_ASSERT_VAL("Memory bandwidth", test_memory_bandwidth() == 0);
	TEST_ASSERT_VAL("cache_miss_cycles failed", test_cache_miss_cycles() == 0);
	TEST_ASSERT_VAL("test metric group", test_metric_group() == 0);
	TEST_ASSERT_VAL("split CPUs display failed", test_metric_split_cpus_display() == 0);
	return 0;
}

DEFINE_SUITE("Parse and process metrics", parse_metric);
