// SPDX-License-Identifier: GPL-2.0
#include <linux/compiler.h>
#include "event.h"
#include "evlist.h"
#include "evsel.h"
#include "target.h"
#include "tests.h"
#include "stat.h"
#include "counts.h"
#include "debug.h"
#include "util/synthetic-events.h"

static bool has_term(struct perf_record_stat_config *config,
		     u64 tag, u64 val)
{
	unsigned i;

	for (i = 0; i < config->nr; i++) {
		if ((config->data[i].tag == tag) &&
		    (config->data[i].val == val))
			return true;
	}

	return false;
}

static int process_stat_config_event(const struct perf_tool *tool __maybe_unused,
				     union perf_event *event,
				     struct perf_sample *sample __maybe_unused,
				     struct machine *machine __maybe_unused)
{
	struct perf_record_stat_config *config = &event->stat_config;
	struct perf_stat_config test_stat_config = {};

#define HAS(term, val) \
	has_term(config, PERF_STAT_CONFIG_TERM__##term, val)

	TEST_ASSERT_VAL("wrong nr",        config->nr == PERF_STAT_CONFIG_TERM__MAX);
	TEST_ASSERT_VAL("wrong aggr_mode", HAS(AGGR_MODE, AGGR_CORE));
	TEST_ASSERT_VAL("wrong scale",     HAS(SCALE, 1));
	TEST_ASSERT_VAL("wrong interval",  HAS(INTERVAL, 1));

#undef HAS

	perf_event__read_stat_config(&test_stat_config, config);

	TEST_ASSERT_VAL("wrong aggr_mode", test_stat_config.aggr_mode == AGGR_CORE);
	TEST_ASSERT_VAL("wrong scale",     test_stat_config.scale == 1);
	TEST_ASSERT_VAL("wrong interval",  test_stat_config.interval == 1);
	return 0;
}

static int test__synthesize_stat_config(struct test_suite *test __maybe_unused,
					int subtest __maybe_unused)
{
	struct perf_stat_config test_stat_config = {
		.aggr_mode	= AGGR_CORE,
		.scale		= 1,
		.interval	= 1,
	};

	TEST_ASSERT_VAL("failed to synthesize stat_config",
		!perf_event__synthesize_stat_config(NULL, &test_stat_config,
						    process_stat_config_event,
						    NULL));

	return 0;
}

static int process_stat_event(const struct perf_tool *tool __maybe_unused,
			      union perf_event *event,
			      struct perf_sample *sample __maybe_unused,
			      struct machine *machine __maybe_unused)
{
	struct perf_record_stat *st = &event->stat;

	TEST_ASSERT_VAL("wrong cpu",    st->cpu    == 1);
	TEST_ASSERT_VAL("wrong thread", st->thread == 2);
	TEST_ASSERT_VAL("wrong id",     st->id     == 3);
	TEST_ASSERT_VAL("wrong val",    st->val    == 100);
	TEST_ASSERT_VAL("wrong run",    st->ena    == 200);
	TEST_ASSERT_VAL("wrong ena",    st->run    == 300);
	return 0;
}

static int test__synthesize_stat(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	struct perf_counts_values count;

	count.val = 100;
	count.ena = 200;
	count.run = 300;

	TEST_ASSERT_VAL("failed to synthesize stat_config",
			!perf_event__synthesize_stat(NULL, (struct perf_cpu){.cpu = 1}, 2, 3,
						     &count, process_stat_event, NULL));

	return 0;
}

static int process_stat_round_event(const struct perf_tool *tool __maybe_unused,
				    union perf_event *event,
				    struct perf_sample *sample __maybe_unused,
				    struct machine *machine __maybe_unused)
{
	struct perf_record_stat_round *stat_round = &event->stat_round;

	TEST_ASSERT_VAL("wrong time", stat_round->time == 0xdeadbeef);
	TEST_ASSERT_VAL("wrong type", stat_round->type == PERF_STAT_ROUND_TYPE__INTERVAL);
	return 0;
}

static int test__synthesize_stat_round(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	TEST_ASSERT_VAL("failed to synthesize stat_config",
		!perf_event__synthesize_stat_round(NULL, 0xdeadbeef, PERF_STAT_ROUND_TYPE__INTERVAL,
						   process_stat_round_event, NULL));

	return 0;
}

DEFINE_SUITE("Synthesize stat config", synthesize_stat_config);
DEFINE_SUITE("Synthesize stat", synthesize_stat);
DEFINE_SUITE("Synthesize stat round", synthesize_stat_round);

static struct aggr_cpu_id global_id(struct perf_stat_config *config __maybe_unused,
				    struct perf_cpu cpu)
{
	return aggr_cpu_id__global(cpu, NULL);
}

static int test__stat_merge_repeat(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	struct perf_stat_config config = {
		.aggr_mode = AGGR_GLOBAL,
		.aggr_get_id = global_id,
		.run_count = 2,
		.output = stderr,
	};
	struct evlist *evlist = evlist__new_dummy();
	struct target target = {};
	struct evsel *first, *second;
	int ret = TEST_FAIL;

	if (!evlist)
		return ret;

	if (evlist__add_dummy(evlist) || evlist__create_maps(evlist, &target))
		goto out;

	config.aggr_map = cpu_aggr_map__new(evlist__core(evlist)->user_requested_cpus,
					    aggr_cpu_id__global, NULL, false);
	if (!config.aggr_map || evlist__alloc_stats(&config, evlist, false))
		goto out;

	/* Force merge of two counters. */
	first = evlist__first(evlist);
	second = evlist__last(evlist);
	second->first_wildcard_match = first;

	/* Two runs with total 100 and 120 should give mean of 110 and stddev of 10. */
	for (int i = 0; i < config.run_count; i++) {
		evlist__reset_aggr_stats(evlist);
		perf_counts(first->counts, 0, 0)->val = i ? 70 : 30;
		perf_counts(second->counts, 0, 0)->val = i ? 50 : 70;

		if (perf_stat_process_counter(&config, first) ||
		    perf_stat_process_counter(&config, second))
			goto out_stats;

		perf_stat_merge_counters(&config, evlist);
	}

	evlist__copy_res_stats(&config, evlist);

	if (first->stats->aggr[0].counts.val != 110 ||
	    stddev_stats(&first->stats->res_stats) != 10) {
		pr_debug("Expected mean 110 and standard error 10, got %llu and %g\n",
			 (unsigned long long)first->stats->aggr[0].counts.val,
			 stddev_stats(&first->stats->res_stats));
		goto out_stats;
	}

	ret = TEST_OK;
out_stats:
	evlist__free_stats(evlist);
out:
	free(config.aggr_map);
	evlist__put(evlist);
	return ret;
}

DEFINE_SUITE("Repeated stat with merged counters", stat_merge_repeat);
