// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#include "nvme_pmu.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <internal/threadmap.h>
#include <internal/xyarray.h>
#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/string.h>
#include <perf/evsel.h>
#include <perf/threadmap.h>

#include "debug.h"
#include "evlist.h"
#include "evsel.h"
#include "parse-events.h"
#include "pmus.h"
#include "tests.h"
#include "thread_map.h"

#ifdef HAVE_LIBNVME_SUPPORT

enum test_encoding_mode {
	TEST_ENCODING_NAME,
	TEST_ENCODING_ALIAS_PMU,
	TEST_ENCODING_EVENT_TERM,
	TEST_ENCODING_RAW_CONFIG,
	TEST_ENCODING_WITH_NAME_QUALIFIER,
};

static const struct test_event {
	const char *name;
	const char *unit;
	double scale;
	uint64_t config;
} test_events[] = {
	{
		"smart_temperature",
		"K",
		1.0,
		NVME_SMART(2, temperature),
	},
	{
		"smart_data_units_read",
		"B",
		512000.0,
		NVME_SMART(16, data_units_read),
	},
	{
		"endurance_percent_used",
		"",
		1.0,
		NVME_ENDURANCE(1, percent_used),
	},
	{
		"endurance_data_units_read",
		"B",
		1000000000.0,
		NVME_ENDURANCE(16, data_units_read),
	},
	{
		"fdp_hbmw",
		"B",
		1.0,
		NVME_FDP(16, hbmw),
	},
	{
		"error_count",
		"",
		1.0,
		NVME_ERROR(8, error_count),
	},
	{
		"zns_nrzid",
		"",
		1.0,
		NVME_ZNS(2, nrzid),
	},
};

static int do_test(size_t i, bool with_pmu, enum test_encoding_mode mode)
{
	struct evlist *evlist = evlist__new();
	struct evsel *evsel;
	struct parse_events_error err;
	int ret;
	char str[128];
	bool found = false;

	if (!evlist) {
		pr_err("evlist allocation failed\n");
		return TEST_FAIL;
	}

	if (!with_pmu) {
		strlcpy(str, test_events[i].name, sizeof(str));
	} else {
		switch (mode) {
		case TEST_ENCODING_NAME:
			snprintf(str, sizeof(str), "nvme_a_test_nvme_pmu/%s/",
				 test_events[i].name);
			break;
		case TEST_ENCODING_ALIAS_PMU:
			snprintf(str, sizeof(str), "nvme1234/%s/", test_events[i].name);
			break;
		case TEST_ENCODING_EVENT_TERM:
			snprintf(str, sizeof(str), "nvme_a_test_nvme_pmu/event=%s/",
				 test_events[i].name);
			break;
		case TEST_ENCODING_RAW_CONFIG:
			snprintf(str, sizeof(str), "nvme_a_test_nvme_pmu/config=0x%" PRIx64 "/",
				 test_events[i].config);
			break;
		case TEST_ENCODING_WITH_NAME_QUALIFIER:
			snprintf(str, sizeof(str),
				 "nvme_a_test_nvme_pmu/%s,name=custom_nvme_event/",
				 test_events[i].name);
			break;
		default:
			ret = TEST_FAIL;
			goto out_put;
		}
	}

	pr_debug("Testing '%s'\n", str);
	parse_events_error__init(&err);
	ret = parse_events(evlist, str, &err);
	if (ret) {
		pr_debug("FAILED %s:%d failed to parse event '%s', err %d\n",
			 __FILE__, __LINE__, str, ret);
		parse_events_error__print(&err, str);
		ret = TEST_FAIL;
		goto out;
	}

	ret = TEST_OK;
	if (with_pmu ? (evlist__nr_entries(evlist) != 1)
		     : (evlist__nr_entries(evlist) < 1)) {
		pr_debug("FAILED %s:%d Unexpected number of events for '%s' of %d\n",
			 __FILE__, __LINE__, str, evlist__nr_entries(evlist));
		ret = TEST_FAIL;
		goto out;
	}

	evlist__for_each_entry(evlist, evsel) {
		if (!evsel->pmu || !evsel->pmu->name ||
		    strcmp(evsel->pmu->name, "nvme_a_test_nvme_pmu"))
			continue;

		if (evsel->core.attr.config != test_events[i].config) {
			pr_debug("FAILED %s:%d Unexpected config for '%s', %"
				 PRIu64 " != %" PRIu64 "\n",
				 __FILE__, __LINE__, str,
				 (uint64_t)evsel->core.attr.config,
				 test_events[i].config);
			ret = TEST_FAIL;
			goto out;
		}
		if (!evsel->unit || strcmp(evsel->unit, test_events[i].unit) != 0 ||
		    evsel->scale != test_events[i].scale) {
			pr_debug("FAILED %s:%d Unexpected unit/scale for '%s', '%s'/%g != '%s'/%g\n",
				 __FILE__, __LINE__, str,
				 evsel->unit ?: "(null)", evsel->scale,
				 test_events[i].unit, test_events[i].scale);
			ret = TEST_FAIL;
			goto out;
		}
		if (mode == TEST_ENCODING_WITH_NAME_QUALIFIER &&
		    strcmp(evsel__name(evsel), "custom_nvme_event") != 0) {
			pr_debug("FAILED %s:%d Unexpected custom name '%s'\n",
				 __FILE__, __LINE__, evsel__name(evsel));
			ret = TEST_FAIL;
			goto out;
		}
		found = true;
	}

	if (!found) {
		pr_debug("FAILED %s:%d Didn't find nvme event '%s' in parsed evsels\n",
			 __FILE__, __LINE__, str);
		ret = TEST_FAIL;
	}

out:
	parse_events_error__exit(&err);
out_put:
	evlist__put(evlist);
	return ret;
}

static int test__nvme_pmu(bool with_pmu)
{
	struct perf_pmu *pmu = perf_pmus__add_test_nvme_pmu("nvme1234", "a_test_nvme_pmu");
	int ret = TEST_OK;

	if (!pmu)
		return TEST_FAIL;

	for (size_t i = 0; i < ARRAY_SIZE(test_events); i++) {
		ret = do_test(i, with_pmu, TEST_ENCODING_NAME);
		if (ret != TEST_OK)
			break;

		if (with_pmu) {
			ret = do_test(i, with_pmu, TEST_ENCODING_ALIAS_PMU);
			if (ret != TEST_OK)
				break;

			ret = do_test(i, with_pmu, TEST_ENCODING_EVENT_TERM);
			if (ret != TEST_OK)
				break;

			ret = do_test(i, with_pmu, TEST_ENCODING_RAW_CONFIG);
			if (ret != TEST_OK)
				break;

			ret = do_test(i, with_pmu, TEST_ENCODING_WITH_NAME_QUALIFIER);
			if (ret != TEST_OK)
				break;
		}
	}

	list_del(&pmu->list);
	perf_pmu__delete(pmu);
	return ret;
}

static int test__nvme_pmu_invalid_terms(struct test_suite *test __maybe_unused,
					int subtest __maybe_unused)
{
	static const char * const invalid_events[] = {
		"nvme_a_test_nvme_pmu/nonexistent_event/",
		"nvme_a_test_nvme_pmu/call-graph=fp/",
		"nvme_a_test_nvme_pmu/config=0xffffffff/",
		"nvme_a_test_nvme_pmu/name=only_name/",
		"nvme_a_test_nvme_pmu/smart_temperature,error_count/",
		"nvme_a_test_nvme_pmu/smart_temperature=2/",
	};
	struct perf_pmu *pmu = perf_pmus__add_test_nvme_pmu("nvme1234", "a_test_nvme_pmu");
	int ret = TEST_OK;

	if (!pmu)
		return TEST_FAIL;

	for (size_t i = 0; i < ARRAY_SIZE(invalid_events); i++) {
		struct evlist *evlist = evlist__new();
		struct parse_events_error err;
		int parse_ret;

		if (!evlist) {
			ret = TEST_FAIL;
			break;
		}
		parse_events_error__init(&err);
		parse_ret = parse_events(evlist, invalid_events[i], &err);
		if (parse_ret == 0 || list_empty(&err.list)) {
			pr_debug("FAILED %s:%d Unexpected parse result %d for invalid event '%s'\n",
				 __FILE__, __LINE__, parse_ret, invalid_events[i]);
			parse_events_error__exit(&err);
			evlist__put(evlist);
			ret = TEST_FAIL;
			break;
		}
		parse_events_error__exit(&err);
		evlist__put(evlist);
	}

	list_del(&pmu->list);
	perf_pmu__delete(pmu);
	return ret;
}

static int test__nvme_pmu_open_and_enable(struct test_suite *test __maybe_unused,
					  int subtest __maybe_unused)
{
	struct perf_pmu *pmu = perf_pmus__add_test_nvme_pmu("nvme1234", "a_test_nvme_pmu");
	struct evlist *evlist = NULL;
	struct perf_thread_map *threads = NULL;
	struct evsel *evsel;
	struct parse_events_error err;
	int ret = TEST_FAIL, open_ret, devnull_fd;

	if (!pmu)
		return TEST_FAIL;

	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	open_ret = parse_events(evlist, "nvme_a_test_nvme_pmu/smart_temperature/", &err);
	parse_events_error__exit(&err);
	if (open_ret)
		goto out;

	evsel = evlist__first(evlist);
	threads = thread_map__new_by_tid(getpid());
	if (!evsel || !threads)
		goto out;

	/* Sampling must be rejected with errno == EINVAL and err_thread untouched. */
	threads->err_thread = -1;
	evsel->core.attr.sample_period = 100;
	errno = 0;
	open_ret = evsel__open_per_thread(evsel, threads);
	if (open_ret != -EINVAL || errno != EINVAL || threads->err_thread != -1) {
		pr_debug("FAILED %s:%d Unexpected sampling open result %d errno %d err_thread %d\n",
			 __FILE__, __LINE__, open_ret, errno, threads->err_thread);
		goto out;
	}
	evsel->core.attr.sample_period = 0;

	/* Missing /dev/nvme1234 must set errno == ENOENT and leave err_thread == -1. */
	errno = 0;
	open_ret = evsel__open_per_thread(evsel, threads);
	if (open_ret != -ENOENT || errno != ENOENT || threads->err_thread != -1) {
		pr_debug("FAILED %s:%d Unexpected missing-dev open result %d errno %d err_thread %d\n",
			 __FILE__, __LINE__, open_ret, errno, threads->err_thread);
		goto out;
	}

	/*
	 * Character device fds reject PERF_EVENT_IOC_ENABLE/DISABLE with -ENOTTY;
	 * verify evsel enable/disable handles NVMe evsels without ioctl errors.
	 */
	devnull_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (devnull_fd < 0)
		goto out;
	*(int *)xyarray__entry(evsel->core.fd, 0, 0) = devnull_fd;
	evsel->disabled = true;

	if (evsel__enable(evsel) != 0 || evsel->disabled) {
		pr_debug("FAILED %s:%d evsel__enable failed\n", __FILE__, __LINE__);
		goto out;
	}
	if (evsel__disable(evsel) != 0 || !evsel->disabled) {
		pr_debug("FAILED %s:%d evsel__disable failed\n", __FILE__, __LINE__);
		goto out;
	}
	if (evsel__enable_cpu(evsel, 0) != 0 || evsel__disable_cpu(evsel, 0) != 0) {
		pr_debug("FAILED %s:%d evsel__enable_cpu/disable_cpu failed\n", __FILE__, __LINE__);
		goto out;
	}

	/*
	 * Verify mixed groups of NVMe and software events split cleanly rather
	 * than leaving the software event as a non-leader PERF_FORMAT_GROUP member.
	 */
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__put(evlist);
	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	open_ret = parse_events(evlist, "{nvme_a_test_nvme_pmu/smart_temperature/,faults}", &err);
	parse_events_error__exit(&err);
	if (open_ret || evlist__nr_entries(evlist) != 2) {
		pr_debug("FAILED %s:%d Unexpected mixed group parse result %d nr %d\n",
			 __FILE__, __LINE__, open_ret, evlist__nr_entries(evlist));
		goto out;
	}
	evlist__for_each_entry(evlist, evsel) {
		if (!evsel__is_group_leader(evsel) || evsel->core.nr_members != 1) {
			pr_debug("FAILED %s:%d Mixed group event '%s' was not split\n",
				 __FILE__, __LINE__, evsel__name(evsel));
			goto out;
		}
	}

	ret = TEST_OK;
out:
	if (evlist) {
		evlist__for_each_entry(evlist, evsel)
			evsel__close(evsel);
		evlist__put(evlist);
	}
	perf_thread_map__put(threads);
	list_del(&pmu->list);
	perf_pmu__delete(pmu);
	return ret;
}

static int test__nvme_pmu_without_pmu(struct test_suite *test __maybe_unused,
				      int subtest __maybe_unused)
{
	return test__nvme_pmu(/*with_pmu=*/false);
}

static int test__nvme_pmu_with_pmu(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	return test__nvme_pmu(/*with_pmu=*/true);
}

#else

static int test__nvme_pmu_without_pmu(struct test_suite *test __maybe_unused,
				      int subtest __maybe_unused)
{
	return TEST_SKIP;
}

static int test__nvme_pmu_with_pmu(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	return TEST_SKIP;
}

static int test__nvme_pmu_invalid_terms(struct test_suite *test __maybe_unused,
					int subtest __maybe_unused)
{
	return TEST_SKIP;
}

static int test__nvme_pmu_open_and_enable(struct test_suite *test __maybe_unused,
					  int subtest __maybe_unused)
{
	return TEST_SKIP;
}

#endif

static struct test_case tests__nvme_pmu[] = {
	TEST_CASE_REASON("Parsing without PMU name", nvme_pmu_without_pmu, "not compiled in"),
	TEST_CASE_REASON("Parsing with PMU name", nvme_pmu_with_pmu, "not compiled in"),
	TEST_CASE_REASON("Rejecting invalid event terms", nvme_pmu_invalid_terms,
			 "not compiled in"),
	TEST_CASE_REASON("Open error handling and enable/disable", nvme_pmu_open_and_enable,
			 "not compiled in"),
	{	.name = NULL, }
};

struct test_suite suite__nvme_pmu = {
	.desc = "NVMe PMU",
	.test_cases = tests__nvme_pmu,
};
