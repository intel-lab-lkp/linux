// SPDX-License-Identifier: GPL-2.0
#include <linux/compiler.h>
#include <elf.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <perf/cpumap.h>
#include <perf/evlist.h>
#include "metricgroup.h"
#include "tests.h"
#include "pmu-events/pmu-events.h"
#include "env.h"
#include "evlist.h"
#include "evsel.h"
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
	pme_test = find_core_metrics_table(EM_NONE, "testcpu");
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

static struct evsel *add_recorded_evsel(struct evlist *evlist, __u32 type,
					__u64 config, const char *name,
					struct perf_cpu_map *cpus)
{
	struct perf_event_attr attr = {
		.type = type,
		.size = sizeof(attr),
		.config = config,
		.exclude_guest = 1,
	};
	struct evsel *evsel = evsel__new(&attr);

	if (!evsel)
		return NULL;

	evsel->name = strdup(name);
	if (!evsel->name) {
		evsel__put(evsel);
		return NULL;
	}
	evsel->core.cpus = perf_cpu_map__get(cpus);
	evsel->core.pmu_cpus = perf_cpu_map__get(cpus);
	evsel->supported = true;
	evlist__add(evlist, evsel);
	return evsel;
}

static bool has_metric(struct evlist *evlist, const char *name)
{
	struct metric_expr *mexp;
	struct metric_event *me;
	struct evsel *evsel;

	evlist__for_each_entry(evlist, evsel) {
		me = metricgroup__lookup(evlist__metric_events(evlist), evsel, false);
		if (!me)
			continue;
		list_for_each_entry(mexp, &me->head, nd) {
			if (!strcmp(mexp->metric_name, name))
				return true;
		}
	}
	return false;
}

static int init_arm64_n2_env(struct perf_env *env, bool with_formats)
{
	static const char arm64_mappings[] = "8:armv8_pmuv3_0";

	perf_env__init(env);
	env->arch = strdup("aarch64");
	env->cpuid = strdup("0x00000000410fd490");
	env->nr_cpus_avail = 4;
	env->nr_cpus_online = 4;
	env->pmu_mappings = malloc(sizeof(arm64_mappings));
	env->pmu_caps = calloc(1, sizeof(*env->pmu_caps));
	if (!env->arch || !env->cpuid || !env->pmu_mappings || !env->pmu_caps)
		return -ENOMEM;

	env->nr_pmu_mappings = 1;
	memcpy(env->pmu_mappings, arm64_mappings, sizeof(arm64_mappings));

	env->nr_pmus_with_caps = 1;
	env->pmu_caps[0].pmu_name = strdup("armv8_pmuv3_0");
	env->pmu_caps[0].caps = calloc(1, sizeof(char *));
	if (!env->pmu_caps[0].pmu_name || !env->pmu_caps[0].caps)
		return -ENOMEM;
	env->pmu_caps[0].nr_caps = 1;
	env->pmu_caps[0].caps[0] = strdup("slots=5");
	if (!env->pmu_caps[0].caps[0])
		return -ENOMEM;

	if (with_formats) {
		env->pmu_formats = calloc(1, sizeof(*env->pmu_formats));
		if (!env->pmu_formats)
			return -ENOMEM;
		env->nr_pmus_with_formats = 1;
		env->pmu_formats[0].pmu_name = strdup("armv8_pmuv3_0");
		env->pmu_formats[0].formats = calloc(1, sizeof(char *));
		if (!env->pmu_formats[0].pmu_name || !env->pmu_formats[0].formats)
			return -ENOMEM;
		env->pmu_formats[0].nr_formats = 1;
		env->pmu_formats[0].formats[0] = strdup("event=config:0-15");
		if (!env->pmu_formats[0].formats[0])
			return -ENOMEM;
	}
	return 0;
}

/*
 * Verify cross-architecture recorded metric lookup and evaluation using arm64
 * Neoverse-N2's frontend_bound (which exercises perf_env__metrics_table(),
 * HEADER_PMU_FORMATS, #slots from PMU caps, and strcmp_cpuid_str()) and ipc
 * against raw-named recorded events.
 */
static int test_cross_arch_arm64_with_formats(void)
{
	struct perf_env env;
	struct perf_cpu_map *cpus = NULL;
	struct evlist *evlist = NULL;
	struct value vals[] = {
		{ .event = "r08", .val = 2500 }, /* INST_RETIRED */
		{ .event = "r10", .val = 50 },   /* BR_MIS_PRED */
		{ .event = "r11", .val = 1000 }, /* CPU_CYCLES */
		{ .event = "r3e", .val = 2000 }, /* STALL_SLOT_FRONTEND */
		{ .event = NULL, },
	};
	double ipc, frontend;
	int ret = -1;

	if (!find_core_metrics_table(EM_AARCH64, "0x00000000410fd490"))
		return 0;

	if (init_arm64_n2_env(&env, /*with_formats=*/true))
		goto out;

	cpus = perf_cpu_map__new("0-3");
	evlist = evlist__new();
	if (!cpus || !evlist)
		goto out;

	evlist__set_env(evlist, &env);
	perf_evlist__set_maps(evlist__core(evlist), cpus, NULL);

	if (!add_recorded_evsel(evlist, 8, 0x08, "r08", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x10, "r10", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x11, "r11", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x3e, "r3e", cpus))
		goto out;

	if (evlist__alloc_stats(/*config=*/NULL, evlist, /*alloc_raw=*/false))
		goto out;
	load_runtime_stat(evlist, vals);

	metricgroup__add_recorded_metrics(evlist, "frontend_bound,ipc",
					  /*pmu_filter=*/NULL,
					  /*cputype_filter=*/false,
					  /*metric_no_group=*/false,
					  /*metric_no_merge=*/false,
					  /*metric_no_threshold=*/true,
					  /*all_metrics=*/false,
					  /*system_wide=*/false,
					  /*default_metricgroup=*/false,
					  /*metric_only=*/NULL);

	if (!has_metric(evlist, "ipc") || !has_metric(evlist, "frontend_bound")) {
		pr_err("Cross-arch arm64 metrics not matched with HEADER_PMU_FORMATS\n");
		goto out;
	}

	ipc = compute_single(evlist, "ipc");
	if (!(fabs(ipc - 2.5) <= 1e-6)) {
		pr_err("Cross-arch arm64 ipc wrong: got %f expected 2.5\n", ipc);
		goto out;
	}

	/*
	 * For Neoverse-N2 r0p0 (0x410fd490), strcmp_cpuid_str(0x410fd490) == 1
	 * selects the (STALL_SLOT_FRONTEND - CPU_CYCLES) branch:
	 * 100 * (((2000 - 1000) / (1000 * 5)) - (50 / 1000)) = 15.0.
	 */
	frontend = compute_single(evlist, "frontend_bound");
	if (!(fabs(frontend - 15.0) <= 1e-6)) {
		pr_err("Cross-arch arm64 frontend_bound wrong: got %f expected 15.0\n",
		       frontend);
		goto out;
	}

	/* Also verify --all-metrics / perf script discovery path. */
	evlist__free_stats(evlist);
	evlist__put(evlist);
	evlist = evlist__new();
	if (!evlist)
		goto out;
	evlist__set_env(evlist, &env);
	perf_evlist__set_maps(evlist__core(evlist), cpus, NULL);
	if (!add_recorded_evsel(evlist, 8, 0x08, "r08", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x10, "r10", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x11, "r11", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x3e, "r3e", cpus))
		goto out;
	if (evlist__alloc_stats(/*config=*/NULL, evlist, /*alloc_raw=*/false))
		goto out;
	load_runtime_stat(evlist, vals);

	if (metricgroup__add_matching_metrics(evlist, /*system_wide=*/false) ||
	    !has_metric(evlist, "ipc") || !has_metric(evlist, "frontend_bound")) {
		pr_err("Cross-arch arm64 add_matching_metrics failed\n");
		goto out;
	}

	/*
	 * Verify legacy-to-raw name inference across architectures (e.g. a
	 * common metric referencing cpu-cycles/instructions matched against
	 * recorded sysfs-encoded PMU events when the host lacks that PMU).
	 */
	evlist__free_stats(evlist);
	evlist__put(evlist);
	evlist = evlist__new();
	if (!evlist)
		goto out;
	evlist__set_env(evlist, &env);
	perf_evlist__set_maps(evlist__core(evlist), cpus, NULL);
	if (!add_recorded_evsel(evlist, 8, 0x08, "armv8_pmuv3_0/instructions/u", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x11, "armv8_pmuv3_0/cpu-cycles/u", cpus))
		goto out;
	if (evlist__alloc_stats(/*config=*/NULL, evlist, /*alloc_raw=*/false))
		goto out;
	{
		struct value legacy_vals[] = {
			{ .event = "armv8_pmuv3_0/instructions/u", .val = 2000 },
			{ .event = "armv8_pmuv3_0/cpu-cycles/u",   .val = 1000 },
			{ .event = NULL, },
		};

		load_runtime_stat(evlist, legacy_vals);
	}
	metricgroup__add_recorded_metrics(evlist, "insn_per_cycle",
					  /*pmu_filter=*/NULL,
					  /*cputype_filter=*/false,
					  /*metric_no_group=*/false,
					  /*metric_no_merge=*/false,
					  /*metric_no_threshold=*/true,
					  /*all_metrics=*/false,
					  /*system_wide=*/false,
					  /*default_metricgroup=*/false,
					  /*metric_only=*/NULL);
	if (!has_metric(evlist, "insn_per_cycle") ||
	    !(fabs(compute_single(evlist, "insn_per_cycle") - 2.0) <= 1e-6)) {
		pr_err("Cross-arch legacy-to-raw insn_per_cycle matching failed\n");
		goto out;
	}

	ret = 0;
out:
	if (evlist) {
		evlist__free_stats(evlist);
		evlist__put(evlist);
	}
	perf_cpu_map__put(cpus);
	perf_env__exit(&env);
	return ret;
}

/*
 * Verify backward-compatible name matching for older perf.data files that lack
 * HEADER_PMU_FORMATS.
 */
static int test_cross_arch_arm64_formatless(void)
{
	struct perf_env env;
	struct perf_cpu_map *cpus = NULL;
	struct evlist *evlist = NULL;
	struct value vals[] = {
		{ .event = "armv8_pmuv3_0/inst_retired/u", .val = 3000 },
		{ .event = "armv8_pmuv3_0/cpu_cycles/u",   .val = 1000 },
		{ .event = "armv8_pmuv3_0/br_mis_pred/u",  .val = 500 },
		{ .event = NULL, },
	};
	double ipc;
	int ret = -1;

	if (!find_core_metrics_table(EM_AARCH64, "0x00000000410fd490"))
		return 0;

	if (init_arm64_n2_env(&env, /*with_formats=*/false))
		goto out;

	cpus = perf_cpu_map__new("0-3");
	evlist = evlist__new();
	if (!cpus || !evlist)
		goto out;

	evlist__set_env(evlist, &env);
	perf_evlist__set_maps(evlist__core(evlist), cpus, NULL);

	if (!add_recorded_evsel(evlist, 8, 0x08, "armv8_pmuv3_0/inst_retired/u", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x11, "armv8_pmuv3_0/cpu_cycles/u", cpus) ||
	    !add_recorded_evsel(evlist, 8, 0x10, "armv8_pmuv3_0/br_mis_pred/u", cpus))
		goto out;

	if (evlist__alloc_stats(/*config=*/NULL, evlist, /*alloc_raw=*/false))
		goto out;
	load_runtime_stat(evlist, vals);

	metricgroup__add_recorded_metrics(evlist, "ipc,frontend_bound",
					  /*pmu_filter=*/NULL,
					  /*cputype_filter=*/false,
					  /*metric_no_group=*/false,
					  /*metric_no_merge=*/false,
					  /*metric_no_threshold=*/true,
					  /*all_metrics=*/false,
					  /*system_wide=*/false,
					  /*default_metricgroup=*/false,
					  /*metric_only=*/NULL);

	if (!has_metric(evlist, "ipc")) {
		pr_err("Formatless cross-arch arm64 ipc not matched\n");
		goto out;
	}
	if (has_metric(evlist, "frontend_bound")) {
		pr_err("Formatless cross-arch arm64 frontend_bound falsely matched\n");
		goto out;
	}

	ipc = compute_single(evlist, "ipc");
	if (!(fabs(ipc - 3.0) <= 1e-6)) {
		pr_err("Formatless cross-arch arm64 ipc wrong: got %f expected 3.0\n", ipc);
		goto out;
	}

	ret = 0;
out:
	if (evlist) {
		evlist__free_stats(evlist);
		evlist__put(evlist);
	}
	perf_cpu_map__put(cpus);
	perf_env__exit(&env);
	return ret;
}

static int test_env_expr_literals(void)
{
	static const char pkgs[] = "0-3\0004-7";
	static const char cores[] = "0,4\0001,5\0002,6\0003,7";
	struct perf_env env, minimal_offline;
	struct expr_parse_ctx *ctx = NULL;
	double val;
	int ret = -1;

	perf_env__init(&env);
	perf_env__init(&minimal_offline);
	minimal_offline.offline = true;
	env.arch = strdup("x86_64");
	env.nr_cpus_avail = 8;
	env.nr_cpus_online = 6;
	env.sibling_cores = malloc(sizeof(pkgs));
	env.sibling_threads = malloc(sizeof(cores));
	if (!env.arch || !env.sibling_cores || !env.sibling_threads)
		goto out;
	env.nr_sibling_cores = 2;
	memcpy(env.sibling_cores, pkgs, sizeof(pkgs));
	env.nr_sibling_threads = 4;
	memcpy(env.sibling_threads, cores, sizeof(cores));
	env.nr_sibling_dies = 2;

	ctx = expr__ctx_new();
	if (!ctx)
		goto out;
	ctx->sctx.env = &env;
	ctx->sctx.system_wide = true;

	if (expr__parse(&val, ctx, "#num_packages") || val != 2.0 ||
	    expr__parse(&val, ctx, "#num_dies") || val != 2.0 ||
	    expr__parse(&val, ctx, "#num_cores") || val != 4.0 ||
	    expr__parse(&val, ctx, "#num_cpus") || val != 8.0 ||
	    expr__parse(&val, ctx, "#num_cpus_online") || val != 6.0 ||
	    expr__parse(&val, ctx, "#smt_on") || val != 1.0 ||
	    expr__parse(&val, ctx, "#has_pmem") || val != 0.0 ||
	    expr__parse(&val, ctx, "#system_tsc_freq") || val != 0.0) {
		pr_err("perf_env expr literal evaluation failed\n");
		goto out;
	}

	ctx->sctx.user_requested_cpu_list = strdup("0,4");
	if (!ctx->sctx.user_requested_cpu_list ||
	    expr__parse(&val, ctx, "#core_wide") || val != 1.0) {
		pr_err("perf_env #core_wide full core failed\n");
		goto out;
	}
	free(ctx->sctx.user_requested_cpu_list);
	ctx->sctx.user_requested_cpu_list = strdup("0");
	if (!ctx->sctx.user_requested_cpu_list ||
	    expr__parse(&val, ctx, "#core_wide") || val != 0.0) {
		pr_err("perf_env #core_wide half core failed\n");
		goto out;
	}

	/*
	 * An offline env with no headers must not fall back to the live host
	 * for topology literals or strcmp_cpuid_str().
	 */
	ctx->sctx.env = &minimal_offline;
	if (!expr__parse(&val, ctx, "#num_cpus") ||
	    expr__parse(&val, ctx, "strcmp_cpuid_str(0x410fd490)") || !isnan(val)) {
		pr_err("minimal offline perf_env fell back to live host\n");
		goto out;
	}

	ret = 0;
out:
	expr__ctx_free(ctx);
	perf_env__exit(&minimal_offline);
	perf_env__exit(&env);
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
	TEST_ASSERT_VAL("cross-arch arm64 with formats",
			test_cross_arch_arm64_with_formats() == 0);
	TEST_ASSERT_VAL("cross-arch arm64 formatless",
			test_cross_arch_arm64_formatless() == 0);
	TEST_ASSERT_VAL("perf_env expr literals", test_env_expr_literals() == 0);
	return 0;
}

DEFINE_SUITE("Parse and process metrics", parse_metric);
