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

#include "counts.h"
#include "cpumap.h"
#include "debug.h"
#include "evlist.h"
#include "evsel.h"
#include "parse-events.h"
#include "pmus.h"
#include "target.h"
#include "tests.h"
#include "thread_map.h"

#ifdef HAVE_LIBNVME_SUPPORT
#include <libnvme.h>
#include <perf/cpumap.h>

#define NVME_SMART(size, field) \
	NVME_CONFIG(NVME_LOG_SMART, size, offsetof(struct nvme_smart_log, field))
#define NVME_ENDURANCE(size, field) \
	NVME_CONFIG(NVME_LOG_ENDURANCE, size, offsetof(struct nvme_endurance_group_log, field))
#define NVME_FDP(size, field) \
	NVME_CONFIG(NVME_LOG_FDP, size, offsetof(struct nvme_fdp_stats_log, field))
#define NVME_ERROR(size, field) \
	NVME_CONFIG(NVME_LOG_ERROR, size, offsetof(struct nvme_error_log_page, field))
#define NVME_ZNS(size, field) \
	NVME_CONFIG(NVME_LOG_ZNS, size, offsetof(struct nvme_zns_changed_zone_log, field))

enum test_encoding_mode {
	TEST_ENCODING_NAME,
	TEST_ENCODING_ALIAS_PMU,
	TEST_ENCODING_EVENT_TERM,
	TEST_ENCODING_RAW_CONFIG,
	TEST_ENCODING_WITH_NAME_QUALIFIER,
	TEST_ENCODING_WITH_ENDGID,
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
		512000.0,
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
		case TEST_ENCODING_WITH_ENDGID:
			snprintf(str, sizeof(str),
				 "nvme_a_test_nvme_pmu/%s,endgid=2/",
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
		if (mode == TEST_ENCODING_WITH_ENDGID) {
			if (evsel->core.attr.config1 != 2) {
				pr_debug("FAILED %s:%d Unexpected config1 %" PRIu64 " for '%s'\n",
					 __FILE__, __LINE__,
					 (uint64_t)evsel->core.attr.config1, str);
				ret = TEST_FAIL;
				goto out;
			}
		} else if (evsel->core.attr.config1 != 0) {
			pr_debug("FAILED %s:%d Expected zero config1, got %" PRIu64 " for '%s'\n",
				 __FILE__, __LINE__,
				 (uint64_t)evsel->core.attr.config1, str);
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

			if (((test_events[i].config >> 24) & 0xFF) == NVME_LOG_ENDURANCE ||
			    ((test_events[i].config >> 24) & 0xFF) == NVME_LOG_FDP) {
				ret = do_test(i, with_pmu, TEST_ENCODING_WITH_ENDGID);
				if (ret != TEST_OK)
					break;
			}
		}
	}

	if (ret == TEST_OK && with_pmu) {
		struct perf_pmu *num_pmu = perf_pmus__add_test_nvme_pmu("nvme1235", "nvme1235");

		if (!num_pmu) {
			ret = TEST_FAIL;
		} else {
			if (strcmp(num_pmu->name, "nvme_1235") != 0 ||
			    !num_pmu->alias_name ||
			    strcmp(num_pmu->alias_name, "nvme1235") != 0 ||
			    pmu_name_len_no_suffix(num_pmu->name) != 4) {
				pr_debug("FAILED %s:%d Unexpected numeric NVMe PMU name '%s' alias '%s'\n",
					 __FILE__, __LINE__,
					 num_pmu->name ?: "(null)",
					 num_pmu->alias_name ?: "(null)");
				ret = TEST_FAIL;
			}
			list_del(&num_pmu->list);
			perf_pmu__delete(num_pmu);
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
		"nvme_a_test_nvme_pmu/smart_temperature,cpu=0-3/",
		"nvme_a_test_nvme_pmu/endurance_percent_used,endgid=0/",
		"nvme_a_test_nvme_pmu/endurance_percent_used,endgid=65536/",
		"nvme_a_test_nvme_pmu/endurance_percent_used,endgid=1,endgid=2/",
		"nvme_a_test_nvme_pmu/endurance_percent_used,endgid/",
		"nvme_a_test_nvme_pmu/smart_temperature,endgid=1/",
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
	 * verify NVMe enable/disable bypasses perf_event ioctls, leaves
	 * never-enabled reads uncounted (ena == 0, run == 0), and propagates
	 * NVMe log read errors from disable to read.
	 */
	devnull_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (devnull_fd < 0)
		goto out;
	*(int *)xyarray__entry(evsel->core.fd, 0, 0) = devnull_fd;
	evsel->disabled = true;

	if (evsel__alloc_counts(evsel) < 0)
		goto out;
	if (evsel__nvme_pmu_read(evsel, 0, 0) != 0 ||
	    perf_counts(evsel->counts, 0, 0)->ena != 0 ||
	    perf_counts(evsel->counts, 0, 0)->run != 0) {
		pr_debug("FAILED %s:%d never-enabled NVMe read reported counted\n",
			 __FILE__, __LINE__);
		goto out;
	}
	if (evsel__disable(evsel) != 0 || !evsel->disabled ||
	    evsel__disable_cpu(evsel, 0) != 0) {
		pr_debug("FAILED %s:%d inactive evsel__disable failed\n", __FILE__, __LINE__);
		goto out;
	}
	if (evsel__enable(evsel) != 0 || evsel->disabled ||
	    evsel__enable_cpu(evsel, 0) != 0) {
		pr_debug("FAILED %s:%d evsel__enable failed\n", __FILE__, __LINE__);
		goto out;
	}
	if (evsel__disable(evsel) != -ENOTTY ||
	    evsel__nvme_pmu_read(evsel, 0, 0) != -ENOTTY) {
		pr_debug("FAILED %s:%d active disable read error was not propagated\n",
			 __FILE__, __LINE__);
		goto out;
	}

	/*
	 * Verify a disable error on an NVMe group leader still disables
	 * remaining NVMe members instead of aborting early.
	 */
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__put(evlist);
	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	open_ret = parse_events(evlist,
		"{nvme_a_test_nvme_pmu/smart_temperature/,nvme_a_test_nvme_pmu/smart_temperature/}",
		&err);
	parse_events_error__exit(&err);
	if (open_ret || evlist__nr_entries(evlist) != 2)
		goto out;

	{
		struct evsel *leader = evlist__first(evlist);
		struct evsel *member = evlist__last(evlist);
		int fd1, fd2;

		/* Allocate state/fd via failed open on missing device, then inject /dev/null. */
		evsel__open_per_thread(leader, threads);
		leader->supported = true;
		evsel__open_per_thread(member, threads);
		member->supported = true;
		fd1 = open("/dev/null", O_RDONLY | O_CLOEXEC);
		fd2 = open("/dev/null", O_RDONLY | O_CLOEXEC);
		if (fd1 < 0 || fd2 < 0 || !leader->core.fd || !member->core.fd) {
			if (fd1 >= 0)
				close(fd1);
			if (fd2 >= 0)
				close(fd2);
			goto out;
		}
		*(int *)xyarray__entry(leader->core.fd, 0, 0) = fd1;
		*(int *)xyarray__entry(member->core.fd, 0, 0) = fd2;
		leader->disabled = true;
		member->disabled = true;
		if (evsel__alloc_counts(leader) < 0 || evsel__alloc_counts(member) < 0)
			goto out;
		if (evsel__enable(leader) != 0 || leader->disabled || member->disabled) {
			pr_debug("FAILED %s:%d Group enable failed for gauge NVMe events\n",
				 __FILE__, __LINE__);
			goto out;
		}
		/*
		 * Both leader and member fail NVMe ioctl on /dev/null during
		 * disable; leader's error must not skip disabling member.
		 */
		if (evsel__disable(leader) != -ENOTTY ||
		    !leader->disabled || !member->disabled ||
		    evsel__nvme_pmu_read(leader, 0, 0) != -ENOTTY ||
		    evsel__nvme_pmu_read(member, 0, 0) != -ENOTTY) {
			pr_debug("FAILED %s:%d Group disable did not disable remaining NVMe member\n",
				 __FILE__, __LINE__);
			goto out;
		}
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

static int test__nvme_pmu_scoping_and_fallback(struct test_suite *test __maybe_unused,
					       int subtest __maybe_unused)
{
	struct perf_pmu *pmu = perf_pmus__add_test_nvme_pmu("nvme1234", "a_test_nvme_pmu");
	struct evlist *evlist = NULL;
	struct perf_thread_map *threads = NULL;
	struct perf_cpu_map *online = NULL;
	struct evsel *evsel, *leader, *member;
	struct parse_events_error err;
	char cpu_str[32];
	struct target target = {};
	char msg[128], orig_name[128];
	pid_t pids[2] = { getpid(), getpid() };
	int target_cpu, ret = TEST_FAIL, parse_ret, open_ret;

	if (!pmu)
		return TEST_FAIL;

	online = cpu_map__online();
	if (!online || perf_cpu_map__nr(online) == 0)
		goto out;

	target_cpu = perf_cpu_map__cpu(online, perf_cpu_map__nr(online) - 1).cpu;
	snprintf(cpu_str, sizeof(cpu_str), "%d", target_cpu);
	target.cpu_list = cpu_str;

	/*
	 * Verify reads_only_on_cpu_idx0 keeps NVMe events on the requested
	 * CPU under -C (avoiding dropped events in -A/--per-core) while
	 * preserving the full thread map (avoiding OOB in --per-thread).
	 */
	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	parse_ret = parse_events(evlist, "nvme_a_test_nvme_pmu/smart_temperature/", &err);
	parse_events_error__exit(&err);
	if (parse_ret || evlist__nr_entries(evlist) != 1)
		goto out;

	if (evlist__create_maps(evlist, &target) < 0)
		goto out;

	if (evlist__nr_entries(evlist) != 1) {
		pr_debug("FAILED %s:%d NVMe event was dropped under -C %s\n",
			 __FILE__, __LINE__, cpu_str);
		goto out;
	}
	evsel = evlist__first(evlist);
	if (!evsel->core.reads_only_on_cpu_idx0 || evsel->core.system_wide ||
	    evsel->core.is_pmu_uncore ||
	    perf_cpu_map__nr(evsel->core.cpus) != 1 ||
	    perf_cpu_map__cpu(evsel->core.cpus, 0).cpu != target_cpu) {
		pr_debug("FAILED %s:%d Unexpected NVMe CPU/scoping maps\n", __FILE__, __LINE__);
		goto out;
	}

	/* Multi-thread user map must be preserved on evsel->core.threads for --per-thread. */
	threads = perf_thread_map__new_array(2, pids);
	if (!threads)
		goto out;
	perf_evlist__set_maps(evlist__core(evlist),
			      evlist__core(evlist)->user_requested_cpus, threads);
	if (perf_thread_map__nr(evsel->core.threads) != 2) {
		pr_debug("FAILED %s:%d Expected 2 threads, got %d\n",
			 __FILE__, __LINE__, perf_thread_map__nr(evsel->core.threads));
		goto out;
	}

	/* Unopened / :R-like NULL core.fd read must fail cleanly without crashing. */
	if (evsel__alloc_counts(evsel) < 0)
		goto out;
	if (evsel__nvme_pmu_read(evsel, 0, 0) != -EINVAL) {
		pr_debug("FAILED %s:%d Expected -EINVAL on NULL core.fd read\n",
			 __FILE__, __LINE__);
		goto out;
	}

	/* evsel__fallback() must not mutate NVMe event names. */
	strlcpy(orig_name, evsel__name(evsel), sizeof(orig_name));
	if (evsel__fallback(evsel, &target, EOPNOTSUPP, msg, sizeof(msg)) ||
	    evsel__fallback(evsel, &target, EACCES, msg, sizeof(msg)) ||
	    strcmp(evsel__name(evsel), orig_name) != 0) {
		pr_debug("FAILED %s:%d evsel__fallback mutated NVMe event '%s'\n",
			 __FILE__, __LINE__, evsel__name(evsel));
		goto out;
	}

	/* Broken NVMe group leader must cause NVMe member open to fail with -EINVAL. */
	evlist__put(evlist);
	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	parse_ret = parse_events(evlist,
		"{nvme_a_test_nvme_pmu/smart_temperature/,nvme_a_test_nvme_pmu/smart_power_cycles/}",
		&err);
	parse_events_error__exit(&err);
	if (parse_ret || evlist__nr_entries(evlist) != 2)
		goto out;

	leader = evlist__first(evlist);
	member = evlist__last(evlist);
	leader->supported = false;
	errno = 0;
	open_ret = evsel__open_per_thread(member, threads);
	if (open_ret != -EINVAL || errno != EINVAL) {
		pr_debug("FAILED %s:%d Expected -EINVAL for broken NVMe group leader, got %d (%d)\n",
			 __FILE__, __LINE__, open_ret, errno);
		goto out;
	}

	ret = TEST_OK;
out:
	if (evlist) {
		evlist__for_each_entry(evlist, evsel)
			evsel__close(evsel);
		evlist__put(evlist);
	}
	perf_cpu_map__put(online);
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

static int test__nvme_pmu_scoping_and_fallback(struct test_suite *test __maybe_unused,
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
	TEST_CASE_REASON("Scoping, fallback, and group leaders",
			 nvme_pmu_scoping_and_fallback, "not compiled in"),
	{	.name = NULL, }
};

struct test_suite suite__nvme_pmu = {
	.desc = "NVMe PMU",
	.test_cases = tests__nvme_pmu,
};
