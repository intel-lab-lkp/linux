// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <internal/xyarray.h>
#include "counts.h"
#include "cpumap.h"
#include "debug.h"
#include "evlist.h"
#include "evsel.h"
#include "parse-events.h"
#include "stat.h"
#include "target.h"
#include "tests.h"
#include "thread_map.h"
#include "tool_pmu.h"

static int do_test(enum tool_pmu_event ev, bool with_pmu)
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

	if (with_pmu)
		snprintf(str, sizeof(str), "tool/%s/", tool_pmu__event_to_str(ev));
	else
		snprintf(str, sizeof(str), "%s", tool_pmu__event_to_str(ev));

	parse_events_error__init(&err);
	ret = parse_events(evlist, str, &err);
	if (ret) {
		if (!tool_pmu__event_to_str(ev)) {
			ret = TEST_OK;
			goto out;
		}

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
		if (perf_pmu__is_tool(evsel->pmu)) {
			if (evsel->core.attr.config != ev) {
				pr_debug("FAILED %s:%d Unexpected config for '%s', %lld != %d\n",
					__FILE__, __LINE__, str, evsel->core.attr.config, ev);
				ret = TEST_FAIL;
				goto out;
			}
			found = true;
		}
	}

	if (!found && tool_pmu__event_to_str(ev)) {
		pr_debug("FAILED %s:%d Didn't find tool event '%s' in parsed evsels\n",
			 __FILE__, __LINE__, str);
		ret = TEST_FAIL;
	}

out:
	parse_events_error__exit(&err);
	evlist__put(evlist);
	return ret;
}

static int test__tool_pmu_without_pmu(struct test_suite *test __maybe_unused,
				      int subtest __maybe_unused)
{
	int i;

	tool_pmu__for_each_event(i) {
		int ret = do_test(i, /*with_pmu=*/false);

		if (ret != TEST_OK)
			return ret;
	}
	return TEST_OK;
}

static int test__tool_pmu_with_pmu(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	int i;

	tool_pmu__for_each_event(i) {
		int ret = do_test(i, /*with_pmu=*/true);

		if (ret != TEST_OK)
			return ret;
	}
	return TEST_OK;
}

static int test__tool_pmu_incremental_open_unwind(struct test_suite *test __maybe_unused,
						  int subtest __maybe_unused)
{
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct perf_cpu_map *cpus = NULL;
	struct perf_thread_map *threads = NULL;
	struct evsel *evsel;
	int ret = TEST_FAIL, fd0 = -1;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, "tool/user_time/", &err)) {
		parse_events_error__exit(&err);
		evlist__put(evlist);
		return TEST_FAIL;
	}
	parse_events_error__exit(&err);

	evsel = evlist__first(evlist);
	cpus = perf_cpu_map__new("0,1");
	threads = thread_map__new_by_tid(getpid());
	if (!cpus || !threads)
		goto out;

	/* Step 1: Open CPU index 0 successfully */
	if (evsel__open_per_cpu_and_thread(evsel, cpus, 0, threads) < 0) {
		pr_debug("Failed to open CPU index 0\n");
		goto out;
	}

	fd0 = (*(int *)xyarray__entry(evsel->core.fd, 0, 0));
	if (fd0 < 0 || fcntl(fd0, F_GETFD) < 0) {
		pr_debug("CPU index 0 FD is invalid (%d)\n", fd0);
		goto out;
	}

	/* Step 2: Intentionally trigger failure on CPU index 1 */
	evsel->core.attr.sample_period = 1; /* Not supported for tool PMU -> -EINVAL */
	if (evsel__open_per_cpu_and_thread(evsel, cpus, 1, threads) >= 0) {
		pr_debug("Unexpected success opening CPU index 1 with sample_period=1\n");
		goto out;
	}

	/*
	 * Step 3: Check that CPU index 0's FD was NOT destroyed by CPU index 1's unwind.
	 */
	if ((*(int *)xyarray__entry(evsel->core.fd, 0, 0)) != fd0) {
		pr_debug("FAILED: CPU 0 FD overwritten: FD(evsel, 0, 0)=%d, expected %d\n",
			 (*(int *)xyarray__entry(evsel->core.fd, 0, 0)), fd0);
		goto out;
	}

	if (fcntl(fd0, F_GETFD) < 0) {
		pr_debug("FAILED: CPU 0 FD %d was closed by error unwind! errno=%d (%s)\n",
			 fd0, errno, strerror(errno));
		goto out;
	}

	ret = TEST_OK;
out:
	evsel__close(evsel);
	perf_cpu_map__put(cpus);
	perf_thread_map__put(threads);
	evlist__put(evlist);
	return ret;
}

static int write_temp_file(int fd, const char *contents)
{
	size_t len = strlen(contents);

	if (ftruncate(fd, 0) < 0)
		return -1;
	if (lseek(fd, 0, SEEK_SET) < 0)
		return -1;
	if (write(fd, contents, len) != (ssize_t)len)
		return -1;
	return 0;
}

struct sleeper_thread_args {
	int ready_fd;
	int stop_fd;
};

static void *sleeper_thread_fn(void *arg)
{
	struct sleeper_thread_args *args = arg;
	char ch = '1';
	ssize_t n;

	do {
		n = write(args->ready_fd, &ch, 1);
	} while (n < 0 && errno == EINTR);
	close(args->ready_fd);

	if (n == 1) {
		while (read(args->stop_fd, &ch, 1) < 0 && errno == EINTR)
			;
	}
	return NULL;
}

static int check_multithread_memory_dedup(struct perf_cpu_map *cpus)
{
	struct evlist *evlist = NULL;
	struct perf_thread_map *mt_threads = NULL;
	struct parse_events_error err;
	struct sleeper_thread_args args;
	struct evsel *evsel;
	int ready_pipe[2] = { -1, -1 }, stop_pipe[2] = { -1, -1 };
	pthread_t th;
	bool th_started = false;
	int nthreads, non_zero = 0, ret = TEST_FAIL;
	u64 total_rss = 0;
	ssize_t n;
	char ch;

	if (pipe(ready_pipe) < 0 || pipe(stop_pipe) < 0)
		goto out;

	args.ready_fd = ready_pipe[1];
	args.stop_fd = stop_pipe[0];
	if (pthread_create(&th, NULL, sleeper_thread_fn, &args) != 0)
		goto out;
	th_started = true;
	/* Ownership of ready_pipe[1] transferred to worker thread. */
	ready_pipe[1] = -1;

	do {
		n = read(ready_pipe[0], &ch, 1);
	} while (n < 0 && errno == EINTR);
	if (n != 1)
		goto out;

	mt_threads = thread_map__new_by_pid(getpid());
	if (!mt_threads)
		goto out;
	nthreads = perf_thread_map__nr(mt_threads);
	if (nthreads < 2) {
		pr_debug("Expected >= 2 threads for getpid(), got %d\n", nthreads);
		goto out;
	}

	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	if (parse_events(evlist, "memory_rss", &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	perf_evlist__set_maps(evlist__core(evlist), cpus, mt_threads);
	evsel = evlist__first(evlist);
	if (evsel__alloc_counts(evsel) < 0 ||
	    evsel__open(evsel, cpus, mt_threads) < 0)
		goto out;

	for (int t = 0; t < nthreads; t++) {
		u64 val;

		if (evsel__read_counter(evsel, 0, t) < 0)
			goto out;
		val = perf_counts(evsel->counts, 0, t)->val;
		if (val > 0)
			non_zero++;
		total_rss += val;
	}

	if (non_zero != 1 || total_rss == 0) {
		pr_debug("Expected 1 non-zero thread slot for memory_rss, got %d (sum=%llu)\n",
			 non_zero, (unsigned long long)total_rss);
		goto out;
	}

	ret = TEST_OK;
out:
	if (stop_pipe[1] >= 0) {
		close(stop_pipe[1]);
		stop_pipe[1] = -1;
	}
	if (th_started)
		pthread_join(th, NULL);
	if (ready_pipe[0] >= 0)
		close(ready_pipe[0]);
	if (ready_pipe[1] >= 0)
		close(ready_pipe[1]);
	if (stop_pipe[0] >= 0)
		close(stop_pipe[0]);
	if (evlist) {
		evlist__for_each_entry(evlist, evsel)
			evsel__close(evsel);
		evlist__put(evlist);
	}
	perf_thread_map__put(mt_threads);
	return ret;
}

static int check_missing_thread_memory(struct perf_cpu_map *cpus)
{
	struct evlist *evlist = NULL;
	struct perf_thread_map *dead_threads = NULL, *mixed_threads = NULL;
	struct parse_events_error err;
	struct evsel *evsel;
	pid_t dead_pid, pids[2];
	int status, open_ret, ret = TEST_FAIL;

	dead_pid = fork();
	if (dead_pid < 0)
		return TEST_FAIL;
	if (dead_pid == 0)
		_exit(0);
	while (waitpid(dead_pid, &status, 0) < 0 && errno == EINTR)
		;

	evlist = evlist__new();
	if (!evlist)
		goto out;

	parse_events_error__init(&err);
	if (parse_events(evlist, "memory_rss", &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	/* Vanished single thread must return -ESRCH (not -ENOENT). */
	dead_threads = thread_map__new_by_tid(dead_pid);
	if (!dead_threads)
		goto out;

	evsel = evlist__first(evlist);
	errno = 0;
	open_ret = evsel__open(evsel, cpus, dead_threads);
	if (open_ret != -ESRCH || errno != ESRCH) {
		pr_debug("Expected -ESRCH opening memory_rss on dead pid %d, got %d (errno=%d)\n",
			 dead_pid, open_ret, errno);
		goto out;
	}
	evsel__close(evsel);

	/* With ignore_missing_thread, vanished thread is pruned and live thread succeeds. */
	pids[0] = dead_pid;
	pids[1] = getpid();
	mixed_threads = perf_thread_map__new_array(2, pids);
	if (!mixed_threads)
		goto out;

	perf_evlist__set_maps(evlist__core(evlist), cpus, mixed_threads);
	evsel->ignore_missing_thread = true;
	if (evsel__alloc_counts(evsel) < 0 ||
	    evsel__open(evsel, cpus, mixed_threads) < 0) {
		pr_debug("Failed to ignore vanished thread %d when opening memory_rss\n", dead_pid);
		goto out;
	}

	if (perf_thread_map__nr(mixed_threads) != 1 ||
	    perf_thread_map__pid(mixed_threads, 0) != getpid()) {
		pr_debug("Unexpected thread map after pruning vanished thread: nr=%d pid=%d\n",
			 perf_thread_map__nr(mixed_threads),
			 perf_thread_map__pid(mixed_threads, 0));
		goto out;
	}

	if (evsel__read_counter(evsel, 0, 0) < 0 ||
	    perf_counts(evsel->counts, 0, 0)->val == 0) {
		pr_debug("Failed to read memory_rss for remaining live thread\n");
		goto out;
	}

	ret = TEST_OK;
out:
	if (evlist) {
		evlist__for_each_entry(evlist, evsel)
			evsel__close(evsel);
		evlist__put(evlist);
	}
	perf_thread_map__put(mixed_threads);
	perf_thread_map__put(dead_threads);
	return ret;
}

/*
 * Memory events must not sample /proc while disabled: an initially disabled
 * group reports nothing, disabling captures one snapshot per group member
 * that is reported once, and later reads while still disabled hold the
 * previous value.
 */
static int check_disabled_memory(struct perf_cpu_map *cpus)
{
	struct evlist *evlist = evlist__new();
	struct perf_thread_map *threads = NULL;
	struct parse_events_error err;
	struct evsel *evsel, *leader, *member;
	int ret = TEST_FAIL;
	u64 rss_snap, data_snap;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, "{memory_rss,memory_data}", &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	threads = thread_map__new_by_tid(getpid());
	if (!threads)
		goto out;
	perf_evlist__set_maps(evlist__core(evlist), cpus, threads);
	if (evlist__alloc_stats(NULL, evlist, /*alloc_raw=*/true) < 0)
		goto out;

	leader = evlist__first(evlist);
	member = evsel__next(leader);
	if (!leader || !member)
		goto out;

	leader->core.attr.disabled = 1;
	evlist__for_each_entry(evlist, evsel) {
		evsel->core.attr.read_format |= PERF_FORMAT_ID | PERF_FORMAT_GROUP;
		if (evsel__open(evsel, cpus, threads) < 0 || !evsel->disabled)
			goto out;
	}

	/* Initially disabled: no /proc sample, no run accounted. */
	evlist__for_each_entry(evlist, evsel) {
		struct perf_counts_values *count = perf_counts(evsel->counts, 0, 0);

		if (evsel__read_counter(evsel, 0, 0) < 0 || count->val != 0 || count->run != 0) {
			pr_debug("%s sampled while initially disabled: val=%llu run=%llu\n",
				 evsel__name(evsel),
				 (unsigned long long)count->val,
				 (unsigned long long)count->run);
			goto out;
		}
	}

	/* Enable and read leader: compatible sibling must be pre-loaded. */
	if (evsel__enable(leader) < 0 || evsel__read_counter(leader, 0, 0) < 0 ||
	    !perf_counts__is_loaded(member->counts, 0, 0) ||
	    perf_counts(leader->counts, 0, 0)->val == 0 ||
	    perf_counts(leader->counts, 0, 0)->run != 1 ||
	    perf_counts(member->counts, 0, 0)->val == 0 ||
	    perf_counts(member->counts, 0, 0)->run != 1)
		goto out;
	perf_counts__set_loaded(member->counts, 0, 0, false);
	*perf_counts(leader->prev_raw_counts, 0, 0) = *perf_counts(leader->counts, 0, 0);
	*perf_counts(member->prev_raw_counts, 0, 0) = *perf_counts(member->counts, 0, 0);

	/* Disable captures snapshots across the group that are reported once. */
	if (evsel__disable(leader) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0 ||
	    evsel__read_counter(member, 0, 0) < 0 ||
	    perf_counts(leader->counts, 0, 0)->val == 0 ||
	    perf_counts(leader->counts, 0, 0)->run != 2 ||
	    perf_counts(member->counts, 0, 0)->val == 0 ||
	    perf_counts(member->counts, 0, 0)->run != 2)
		goto out;
	rss_snap = perf_counts(leader->counts, 0, 0)->val;
	data_snap = perf_counts(member->counts, 0, 0)->val;
	*perf_counts(leader->prev_raw_counts, 0, 0) = *perf_counts(leader->counts, 0, 0);
	*perf_counts(member->prev_raw_counts, 0, 0) = *perf_counts(member->counts, 0, 0);

	/* Further reads while disabled hold the previous value. */
	if (evsel__read_counter(leader, 0, 0) < 0 ||
	    evsel__read_counter(member, 0, 0) < 0 ||
	    perf_counts(leader->counts, 0, 0)->val != rss_snap ||
	    perf_counts(leader->counts, 0, 0)->run != 2 ||
	    perf_counts(member->counts, 0, 0)->val != data_snap ||
	    perf_counts(member->counts, 0, 0)->run != 2) {
		pr_debug("memory group sampled while disabled: rss=(%llu,%llu) data=(%llu,%llu)\n",
			 (unsigned long long)perf_counts(leader->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(leader->counts, 0, 0)->run,
			 (unsigned long long)perf_counts(member->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(member->counts, 0, 0)->run);
		goto out;
	}

	ret = TEST_OK;
out:
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__free_stats(evlist);
	evlist__put(evlist);
	perf_thread_map__put(threads);
	return ret;
}

static int test__tool_pmu_memory_events(struct test_suite *test __maybe_unused,
					int subtest __maybe_unused)
{
	bool has_smaps_rollup = access("/proc/self/smaps_rollup", R_OK) == 0;
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct perf_cpu_map *cpus = NULL;
	struct perf_thread_map *threads = NULL, *sys_threads = NULL;
	struct evsel *evsel;
	u64 pid_rss = 0, pid_pss = 0, pid_uss = 0, pid_size = 0, pid_text = 0, pid_data = 0;
	u64 sys_size = 0;
	const char *events = has_smaps_rollup ?
		"{memory_uss,memory_pss,memory_rss,memory_size,memory_text,memory_data}" :
		"{memory_rss,memory_size,memory_text,memory_data}";
	int ret = TEST_FAIL;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, events, &err)) {
		parse_events_error__exit(&err);
		evlist__put(evlist);
		return TEST_FAIL;
	}
	parse_events_error__exit(&err);

	cpus = perf_cpu_map__new_int(0);
	threads = thread_map__new_by_tid(getpid());
	if (!cpus || !threads)
		goto out;
	perf_evlist__set_maps(evlist__core(evlist), cpus, threads);
	if (evlist__alloc_stats(NULL, evlist, /*alloc_raw=*/true) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		evsel->core.attr.read_format |= PERF_FORMAT_ID | PERF_FORMAT_GROUP;
		if (evsel__open(evsel, cpus, threads) < 0) {
			pr_debug("Failed to open %s per-process\n",
				 evsel__name(evsel));
			goto out;
		}
	}

	/*
	 * Verify counter-group reads pre-load compatible siblings from each
	 * procfs source (smaps_rollup and statm) without cross-loading them.
	 */
	for (int round = 0; round < 2; round++) {
		evlist__for_each_entry(evlist, evsel) {
			enum tool_pmu_event ev = evsel__tool_event(evsel);
			bool expect_loaded = (ev != TOOL_PMU__EVENT_MEMORY_USS &&
					      ev != TOOL_PMU__EVENT_MEMORY_RSS);
			struct perf_counts_values *count;

			if (perf_counts__is_loaded(evsel->counts, 0, 0) != expect_loaded) {
				pr_debug("Unexpected loaded state for %s: got %d, expected %d\n",
					 evsel__name(evsel),
					 perf_counts__is_loaded(evsel->counts, 0, 0),
					 expect_loaded);
				goto out;
			}
			if (!expect_loaded && evsel__read_counter(evsel, 0, 0) < 0) {
				pr_debug("Failed to read %s per-process\n", evsel__name(evsel));
				goto out;
			}
			perf_counts__set_loaded(evsel->counts, 0, 0, false);
			count = perf_counts(evsel->counts, 0, 0);
			if (ev == TOOL_PMU__EVENT_MEMORY_RSS)
				pid_rss = count->val;
			else if (ev == TOOL_PMU__EVENT_MEMORY_PSS)
				pid_pss = count->val;
			else if (ev == TOOL_PMU__EVENT_MEMORY_USS)
				pid_uss = count->val;
			else if (ev == TOOL_PMU__EVENT_MEMORY_SIZE)
				pid_size = count->val;
			else if (ev == TOOL_PMU__EVENT_MEMORY_TEXT)
				pid_text = count->val;
			else if (ev == TOOL_PMU__EVENT_MEMORY_DATA)
				pid_data = count->val;
			else
				goto out;
		}
	}

	/* Verify interval --summary averages instantaneous memory gauges. */
	evlist__for_each_entry(evlist, evsel) {
		struct perf_counts_values *prev;

		if (evsel__tool_event(evsel) != TOOL_PMU__EVENT_MEMORY_RSS)
			continue;
		prev = perf_counts(evsel->prev_raw_counts, 0, 0);
		prev->val = 600;
		prev->run = 3;
		prev->ena = 3;
		evlist__copy_prev_raw_counts(evlist);
		if (perf_counts(evsel->counts, 0, 0)->val != 200) {
			pr_debug("Expected mean 200 for memory_rss summary, got %llu\n",
				 (unsigned long long)perf_counts(evsel->counts, 0, 0)->val);
			goto out;
		}
	}
	evlist__reset_prev_raw_counts(evlist);

	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);

	if (pid_rss == 0 || pid_size < pid_rss || pid_text == 0 || pid_data == 0 ||
	    (has_smaps_rollup && (pid_pss == 0 || pid_uss > pid_pss))) {
		pr_debug("Unexpected per-pid memory values: rss=%llu pss=%llu uss=%llu size=%llu text=%llu data=%llu\n",
			 (unsigned long long)pid_rss, (unsigned long long)pid_pss,
			 (unsigned long long)pid_uss, (unsigned long long)pid_size,
			 (unsigned long long)pid_text, (unsigned long long)pid_data);
		goto out;
	}

	/* Verify system-wide aggregation on memory_size. */
	sys_threads = perf_thread_map__new_dummy();
	if (!sys_threads)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		if (evsel__tool_event(evsel) != TOOL_PMU__EVENT_MEMORY_SIZE)
			continue;
		evsel->pid_stat = false;
		evsel->core.system_wide = true;
		if (evsel__open(evsel, cpus, sys_threads) < 0)
			goto out;
		if (evsel__read_counter(evsel, 0, 0) < 0)
			goto out;
		sys_size = perf_counts(evsel->counts, 0, 0)->val;
		evsel__close(evsel);
	}

	if (sys_size < pid_size) {
		pr_debug("System-wide memory_size (%llu) < pid memory_size (%llu)\n",
			 (unsigned long long)sys_size, (unsigned long long)pid_size);
		goto out;
	}

	if (check_multithread_memory_dedup(cpus) != TEST_OK)
		goto out;

	if (check_missing_thread_memory(cpus) != TEST_OK)
		goto out;

	if (check_disabled_memory(cpus) != TEST_OK)
		goto out;

	ret = TEST_OK;
out:
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__free_stats(evlist);
	perf_thread_map__put(sys_threads);
	perf_thread_map__put(threads);
	perf_cpu_map__put(cpus);
	evlist__put(evlist);
	return ret;
}

static int test__tool_pmu_net_events(struct test_suite *test __maybe_unused,
				     int subtest __maybe_unused)
{
	static const char snap1[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    1000   10  0  0  0  0  0  0    2000   20  0  0  0  0  0   5\n"
		"  if\xff:     200    2  0  0  0  0  0  0     400    4  0  0  0  0  0   1\n"
		"  eth0:123456789012  100  0  0  0  0  0  0    3000   30  0  0  0  0  0   7\n";
	static const char snap2[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    1500   12  0  0  0  0  0  0    2250   20  0  0  0  0  0   8\n"
		"  if\xff:     250    3  0  0  0  0  0  0     500    5  0  0  0  0  0   2\n"
		"  eth0:123456789612  105  0  0  0  0  0  0    3750   30  0  0  0  0  0  11\n";
	static const char snap3[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    9999   99  0  0  0  0  0  0    9999   99  0  0  0  0  0  99\n"
		"  if\xff:    9999   99  0  0  0  0  0  0    9999   99  0  0  0  0  0  99\n"
		"  eth0:123456799999  999  0  0  0  0  0  0    9999   99  0  0  0  0  0  99\n";
	/* Interface removal (eth0 gone) must not underflow interval reads. */
	static const char snap4[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:   10100  100  0  0  0  0  0  0   10000  100  0  0  0  0  0  99\n"
		"  if\xff:    9999   99  0  0  0  0  0  0    9999   99  0  0  0  0  0  99\n";
	static const char snap5[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:   10350  105  0  0  0  0  0  0   10200  102  0  0  0  0  0  99\n"
		"  if\xff:   10049  100  0  0  0  0  0  0   10050  101  0  0  0  0  0  99\n";
	const char *events =
		"{net_rx_bytes,net_rx_packets,net_tx_bytes,net_tx_compressed}";
	char tmp_path[] = "/tmp/perf-tool-net-XXXXXX";
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct perf_cpu_map *cpus = NULL;
	struct perf_thread_map *pid_threads = NULL, *sys_threads = NULL;
	struct evsel *evsel, *leader;
	int ret = TEST_FAIL, tmp_fd = -1;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, events, &err)) {
		parse_events_error__exit(&err);
		evlist__put(evlist);
		return TEST_FAIL;
	}
	parse_events_error__exit(&err);

	cpus = perf_cpu_map__new_int(0);
	pid_threads = thread_map__new_by_tid(getpid());
	sys_threads = perf_thread_map__new_dummy();
	if (!cpus || !pid_threads || !sys_threads)
		goto out;

	/* Per-process open must fail with EINVAL. */
	leader = evlist__first(evlist);
	errno = 0;
	if (evsel__open(leader, cpus, pid_threads) != -EINVAL || errno != EINVAL) {
		pr_debug("Expected -EINVAL opening net_rx_bytes per-process\n");
		goto out;
	}

	if (access("/proc/net/dev", R_OK) != 0) {
		ret = TEST_SKIP;
		goto out;
	}

	tmp_fd = mkstemp(tmp_path);
	if (tmp_fd < 0)
		goto out;
	unlink(tmp_path);

	if (write_temp_file(tmp_fd, snap1) < 0)
		goto out;

	perf_evlist__set_maps(evlist__core(evlist), cpus, sys_threads);
	leader->core.attr.disabled = 1;
	evlist__for_each_entry(evlist, evsel) {
		int fd;

		evsel->supported = true;
		evsel->core.system_wide = true;
		evsel->core.attr.read_format |= PERF_FORMAT_ID | PERF_FORMAT_GROUP;
		perf_cpu_map__put(evsel->core.cpus);
		evsel->core.cpus = perf_cpu_map__get(cpus);
		perf_thread_map__put(evsel->core.threads);
		evsel->core.threads = perf_thread_map__get(sys_threads);
		if (evsel__alloc_counts(evsel) < 0)
			goto out;
		if (evsel__open(evsel, cpus, sys_threads) < 0 || !evsel->disabled)
			goto out;
		fd = *(int *)xyarray__entry(evsel->core.fd, 0, 0);
		if (fd < 0 || dup2(tmp_fd, fd) < 0)
			goto out;

		/* Reading while initially disabled must return 0. */
		if (evsel__read_counter(evsel, 0, 0) < 0 ||
		    perf_counts(evsel->counts, 0, 0)->val != 0)
			goto out;
	}

	evlist__enable(evlist);

	if (write_temp_file(tmp_fd, snap2) < 0)
		goto out;

	evlist__disable(evlist);

	/* Traffic occurring while disabled must not change accumulated counts. */
	if (write_temp_file(tmp_fd, snap3) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		enum tool_pmu_event ev = evsel__tool_event(evsel);
		u64 got, expected;

		if (evsel__read_counter(evsel, 0, 0) < 0)
			goto out;
		got = perf_counts(evsel->counts, 0, 0)->val;
		if (ev == TOOL_PMU__EVENT_NET_RX_BYTES)
			expected = 1150;
		else if (ev == TOOL_PMU__EVENT_NET_RX_PACKETS)
			expected = 8;
		else if (ev == TOOL_PMU__EVENT_NET_TX_BYTES)
			expected = 1100;
		else if (ev == TOOL_PMU__EVENT_NET_TX_COMPRESSED)
			expected = 8;
		else
			goto out;
		if (got != expected) {
			pr_debug("Mismatch for %s: got %llu, expected %llu\n",
				 evsel__name(evsel), (unsigned long long)got,
				 (unsigned long long)expected);
			goto out;
		}
	}

	/*
	 * Re-enable the group on snap3, then drop eth0 in snap4 and advance
	 * remaining interfaces in snap5; reading the leader must pre-load all
	 * siblings monotonically without 64-bit underflow.
	 */
	evlist__enable(evlist);

	if (write_temp_file(tmp_fd, snap4) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		enum tool_pmu_event ev = evsel__tool_event(evsel);
		u64 got;

		if (evsel != leader && !perf_counts__is_loaded(evsel->counts, 0, 0)) {
			pr_debug("Expected %s to be pre-loaded by group read\n",
				 evsel__name(evsel));
			goto out;
		}
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
		got = perf_counts(evsel->counts, 0, 0)->val;
		if ((ev == TOOL_PMU__EVENT_NET_RX_BYTES && got != 1150) ||
		    (ev == TOOL_PMU__EVENT_NET_TX_BYTES && got != 1100)) {
			pr_debug("Unexpected count after interface removal for %s: %llu\n",
				 evsel__name(evsel), (unsigned long long)got);
			goto out;
		}
	}

	if (write_temp_file(tmp_fd, snap5) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		enum tool_pmu_event ev = evsel__tool_event(evsel);
		u64 got;

		if (evsel != leader && !perf_counts__is_loaded(evsel->counts, 0, 0)) {
			pr_debug("Expected %s to be pre-loaded by group read\n",
				 evsel__name(evsel));
			goto out;
		}
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
		got = perf_counts(evsel->counts, 0, 0)->val;
		if ((ev == TOOL_PMU__EVENT_NET_RX_BYTES && got != 1450) ||
		    (ev == TOOL_PMU__EVENT_NET_TX_BYTES && got != 1351)) {
			pr_debug("Unexpected count after post-removal traffic for %s: %llu\n",
				 evsel__name(evsel), (unsigned long long)got);
			goto out;
		}
	}

	ret = TEST_OK;
out:
	if (tmp_fd >= 0)
		close(tmp_fd);
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	perf_thread_map__put(sys_threads);
	perf_thread_map__put(pid_threads);
	perf_cpu_map__put(cpus);
	evlist__put(evlist);
	return ret;
}

static int test__tool_pmu_schedstat_events(struct test_suite *test __maybe_unused,
					   int subtest __maybe_unused)
{
	static const char snap1[] =
		"version 17\n"
		"timestamp 4295733968\n"
		"cpu0 4294967294 0 100 50 80 40 1000000 200000 300\n"
		"domain0 SMT 0000003 0 0 0\n"
		"cpu1 20 0 200 60 90 45 5000000 400000 700\n";
	static const char snap2[] =
		"version 17\n"
		"timestamp 4295734068\n"
		"cpu\n"
		"cpu99 1 0\x20\n"
		"cpu0 5 0 110 55 85 42 1250000 210000 315\n"
		"domain0 SMT 0000003 0 0 0\n"
		"cpu1 20 0 220 70 95 48 5750000 420000 725\n";
	static const char snap3[] =
		"version 17\n"
		"timestamp 4295734168\n"
		"cpu0 1000 0 110 55 85 42 1250000 210000 315\n"
		"cpu1 20 0 220 70 95 48 5750000 420000 725\n";
	static const char snap4[] =
		"version 17\n"
		"timestamp 4295734268\n"
		"cpu0 4294967000 0 110 55 85 42 1250000 210000 315\n"
		"cpu1 30 0 220 70 95 48 5750000 420000 725\n";
	static const char snap5[] =
		"version 17\n"
		"timestamp 4295734368\n"
		"cpu0 5000 0 110 55 85 42 1250000 210000 315\n"
		"cpu1 35 0 220 70 95 48 5750000 420000 725\n";
	static const char snap6_offline[] =
		"version 17\n"
		"timestamp 4295734468\n"
		"cpu0 5010 0 110 55 85 42 1250000 210000 315\n";
	static const char snap7_reonline[] =
		"version 17\n"
		"timestamp 4295734568\n"
		"cpu0 5015 0 110 55 85 42 1250000 210000 315\n"
		"cpu1 50 0 220 70 95 48 5750000 420000 725\n";
	static const char snap8_after_reonline[] =
		"version 17\n"
		"timestamp 4295734668\n"
		"cpu0 5015 0 110 55 85 42 1250000 210000 315\n"
		"cpu1 62 0 220 70 95 48 5750000 420000 725\n";
	static const char snap_bad_ver[] =
		"version 99\n"
		"timestamp 4295734768\n"
		"cpu0 5020 0 110 55 85 42 1250000 210000 315\n";
	char tmp_path[] = "/tmp/perf-tool-sched-XXXXXX";
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct perf_cpu_map *cpus = NULL;
	struct perf_thread_map *pid_threads = NULL, *sys_threads = NULL;
	struct evsel *evsel, *leader;
	const char *events =
		"{schedstat_yield,schedstat_yield,schedstat_runtime,schedstat_timeslices}";
	int ret = TEST_FAIL, tmp_fd = -1;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, events, &err)) {
		parse_events_error__exit(&err);
		evlist__put(evlist);
		return TEST_FAIL;
	}
	parse_events_error__exit(&err);

	cpus = perf_cpu_map__new("0,1");
	pid_threads = thread_map__new_by_tid(getpid());
	sys_threads = perf_thread_map__new_dummy();
	if (!cpus || !pid_threads || !sys_threads)
		goto out;

	/* Per-process open must fail with EINVAL. */
	leader = evlist__first(evlist);
	errno = 0;
	if (evsel__open(leader, cpus, pid_threads) != -EINVAL || errno != EINVAL) {
		pr_debug("Expected -EINVAL opening schedstat_yield per-process\n");
		goto out;
	}

	if (access("/proc/schedstat", R_OK) != 0) {
		ret = TEST_SKIP;
		goto out;
	}

	tmp_fd = mkstemp(tmp_path);
	if (tmp_fd < 0)
		goto out;
	unlink(tmp_path);

	if (write_temp_file(tmp_fd, snap1) < 0)
		goto out;

	perf_evlist__set_maps(evlist__core(evlist), cpus, sys_threads);
	leader->core.attr.disabled = 1;
	evlist__for_each_entry(evlist, evsel) {
		int fd;

		evsel->supported = true;
		evsel->core.system_wide = true;
		evsel->core.attr.read_format |= PERF_FORMAT_ID | PERF_FORMAT_GROUP;
		perf_cpu_map__put(evsel->core.cpus);
		evsel->core.cpus = perf_cpu_map__get(cpus);
		perf_thread_map__put(evsel->core.threads);
		evsel->core.threads = perf_thread_map__get(sys_threads);
		if (evsel__alloc_counts(evsel) < 0)
			goto out;
		if (evsel__open(evsel, cpus, sys_threads) < 0 || !evsel->disabled)
			goto out;
		fd = *(int *)xyarray__entry(evsel->core.fd, 0, 0);
		if (fd < 0 || dup2(tmp_fd, fd) < 0)
			goto out;
		if (*(int *)xyarray__entry(evsel->core.fd, 1, 0) != -1)
			goto out;
	}

	evlist__enable(evlist);

	if (write_temp_file(tmp_fd, snap2) < 0)
		goto out;

	evlist__disable(evlist);

	evlist__for_each_entry(evlist, evsel) {
		enum tool_pmu_event ev = evsel__tool_event(evsel);
		u64 c0, c1, exp0, exp1;

		if (evsel__read_counter(evsel, 0, 0) < 0 ||
		    evsel__read_counter(evsel, 1, 0) < 0)
			goto out;
		c0 = perf_counts(evsel->counts, 0, 0)->val;
		c1 = perf_counts(evsel->counts, 1, 0)->val;
		if (ev == TOOL_PMU__EVENT_SCHEDSTAT_YIELD) {
			exp0 = 7;
			exp1 = 0;
		} else if (ev == TOOL_PMU__EVENT_SCHEDSTAT_RUNTIME) {
			exp0 = 250000;
			exp1 = 750000;
		} else if (ev == TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES) {
			exp0 = 15;
			exp1 = 25;
		} else {
			goto out;
		}
		if (c0 != exp0 || c1 != exp1) {
			pr_debug("Mismatch for %s: got (%llu, %llu), expected (%llu, %llu)\n",
				 evsel__name(evsel),
				 (unsigned long long)c0, (unsigned long long)c1,
				 (unsigned long long)exp0, (unsigned long long)exp1);
			goto out;
		}
	}

	/*
	 * Verify multi-interval 32-bit wraparound past 2^32 stays monotonic,
	 * reading CPU 0 of the leader pre-loads CPU 1 and all group siblings,
	 * CPU hot-unplug/re-online preserves counts without poisoning online
	 * CPUs, and unsupported /proc/schedstat versions fail with -EINVAL.
	 */
	if (write_temp_file(tmp_fd, snap3) < 0)
		goto out;
	evlist__enable(evlist);

	if (write_temp_file(tmp_fd, snap4) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0)
		goto out;
	evlist__for_each_entry(evlist, evsel) {
		if ((evsel != leader && !perf_counts__is_loaded(evsel->counts, 0, 0)) ||
		    !perf_counts__is_loaded(evsel->counts, 1, 0)) {
			pr_debug("Expected %s CPUs to be pre-loaded by group read\n",
				 evsel__name(evsel));
			goto out;
		}
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
		perf_counts__set_loaded(evsel->counts, 1, 0, false);
	}
	if (perf_counts(leader->counts, 0, 0)->val != 4294966007ULL ||
	    perf_counts(leader->counts, 1, 0)->val != 10 ||
	    perf_counts(evsel__next(leader)->counts, 0, 0)->val != 4294966007ULL ||
	    perf_counts(evsel__next(leader)->counts, 1, 0)->val != 10) {
		pr_debug("Unexpected pre-wrap schedstat_yield: (%llu, %llu)\n",
			 (unsigned long long)perf_counts(leader->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(leader->counts, 1, 0)->val);
		goto out;
	}

	if (write_temp_file(tmp_fd, snap5) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0)
		goto out;
	evlist__for_each_entry(evlist, evsel) {
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
		perf_counts__set_loaded(evsel->counts, 1, 0, false);
	}
	if (perf_counts(leader->counts, 0, 0)->val != 4294971303ULL ||
	    perf_counts(leader->counts, 1, 0)->val != 15) {
		pr_debug("Unexpected post-wrap schedstat_yield: (%llu, %llu)\n",
			 (unsigned long long)perf_counts(leader->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(leader->counts, 1, 0)->val);
		goto out;
	}

	if (write_temp_file(tmp_fd, snap6_offline) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0)
		goto out;
	evlist__for_each_entry(evlist, evsel) {
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
		perf_counts__set_loaded(evsel->counts, 1, 0, false);
	}
	if (perf_counts(leader->counts, 0, 0)->val != 4294971313ULL ||
	    perf_counts(leader->counts, 1, 0)->val != 15) {
		pr_debug("Unexpected hot-unplug schedstat_yield: (%llu, %llu)\n",
			 (unsigned long long)perf_counts(leader->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(leader->counts, 1, 0)->val);
		goto out;
	}

	if (write_temp_file(tmp_fd, snap7_reonline) < 0 ||
	    evsel__read_counter(leader, 0, 0) < 0)
		goto out;
	evlist__for_each_entry(evlist, evsel) {
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
		perf_counts__set_loaded(evsel->counts, 1, 0, false);
	}
	if (perf_counts(leader->counts, 0, 0)->val != 4294971318ULL ||
	    perf_counts(leader->counts, 1, 0)->val != 15) {
		pr_debug("Unexpected re-online schedstat_yield: (%llu, %llu)\n",
			 (unsigned long long)perf_counts(leader->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(leader->counts, 1, 0)->val);
		goto out;
	}

	if (write_temp_file(tmp_fd, snap8_after_reonline) < 0 ||
	    evsel__read_counter(leader, 1, 0) < 0 ||
	    perf_counts(leader->counts, 1, 0)->val != 27) {
		pr_debug("Unexpected post-reonline schedstat_yield cpu1: %llu\n",
			 (unsigned long long)perf_counts(leader->counts, 1, 0)->val);
		goto out;
	}

	if (write_temp_file(tmp_fd, snap_bad_ver) < 0 ||
	    evsel__read_counter(leader, 0, 0) != -EINVAL) {
		pr_debug("Expected -EINVAL for unsupported /proc/schedstat version\n");
		goto out;
	}

	ret = TEST_OK;
out:
	if (tmp_fd >= 0)
		close(tmp_fd);
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	perf_thread_map__put(sys_threads);
	perf_thread_map__put(pid_threads);
	perf_cpu_map__put(cpus);
	evlist__put(evlist);
	return ret;
}

static int run_mixed_group_case(const char *group_str, const char *cpu_list,
				int c0, int c1, int net_fd, int sched_fd)
{
	static const char net_snap1[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    1000   10  0  0  0  0  0  0    2000   20  0  0  0  0  0   0\n";
	static const char net_snap2[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    1600   15  0  0  0  0  0  0    2000   20  0  0  0  0  0   0\n";
	struct target target = {
		.system_wide = true,
		.cpu_list = cpu_list,
	};
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct evsel *evsel, *net_evsel = NULL, *sched_evsel = NULL;
	char sched_snap1[256], sched_snap2[256];
	int ret = TEST_FAIL;

	if (!evlist)
		return TEST_FAIL;

	snprintf(sched_snap1, sizeof(sched_snap1),
		 "version 17\ncpu%d 10 0 0 0 0 0 0 0 0\ncpu%d 20 0 0 0 0 0 0 0 0\n",
		 c0, c1);
	snprintf(sched_snap2, sizeof(sched_snap2),
		 "version 17\ncpu%d 13 0 0 0 0 0 0 0 0\ncpu%d 27 0 0 0 0 0 0 0 0\n",
		 c0, c1);

	parse_events_error__init(&err);
	if (parse_events(evlist, group_str, &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	if (evlist__create_maps(evlist, &target) < 0)
		goto out;

	if (write_temp_file(net_fd, net_snap1) < 0 ||
	    write_temp_file(sched_fd, sched_snap1) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		enum tool_pmu_event ev = evsel__tool_event(evsel);

		evsel->supported = true;
		evsel->core.system_wide = true;
		/* Only group leaders set attr.disabled = 1 in perf stat/evsel__config. */
		if (evsel__is_group_leader(evsel))
			evsel->core.attr.disabled = 1;
		if (evsel__alloc_counts(evsel) < 0 ||
		    evsel__open(evsel, evsel->core.cpus, evsel->core.threads) < 0)
			goto out;
		if (!evsel->disabled)
			goto out;

		if (ev == TOOL_PMU__EVENT_NET_RX_BYTES) {
			int fd;

			net_evsel = evsel;
			if (perf_cpu_map__nr(evsel->core.cpus) != 1)
				goto out;
			fd = *(int *)xyarray__entry(evsel->core.fd, 0, 0);
			if (fd < 0 || dup2(net_fd, fd) < 0)
				goto out;
		} else if (ev == TOOL_PMU__EVENT_SCHEDSTAT_YIELD) {
			int fd;

			sched_evsel = evsel;
			if (perf_cpu_map__nr(evsel->core.cpus) != 2)
				goto out;
			fd = *(int *)xyarray__entry(evsel->core.fd, 0, 0);
			if (fd < 0 || dup2(sched_fd, fd) < 0)
				goto out;
			if (*(int *)xyarray__entry(evsel->core.fd, 1, 0) != -1)
				goto out;
		} else {
			goto out;
		}
	}

	if (!net_evsel || !sched_evsel)
		goto out;

	/* Both leader and member must read 0 while the group is still disabled. */
	if (evsel__read_counter(net_evsel, 0, 0) < 0 ||
	    evsel__read_counter(sched_evsel, 0, 0) < 0 ||
	    evsel__read_counter(sched_evsel, 1, 0) < 0 ||
	    perf_counts(net_evsel->counts, 0, 0)->val != 0 ||
	    perf_counts(sched_evsel->counts, 0, 0)->val != 0 ||
	    perf_counts(sched_evsel->counts, 1, 0)->val != 0)
		goto out;

	evlist__enable(evlist);

	if (write_temp_file(net_fd, net_snap2) < 0 ||
	    write_temp_file(sched_fd, sched_snap2) < 0)
		goto out;

	evlist__disable(evlist);

	if (evsel__read_counter(net_evsel, 0, 0) < 0 ||
	    evsel__read_counter(sched_evsel, 0, 0) < 0 ||
	    evsel__read_counter(sched_evsel, 1, 0) < 0)
		goto out;

	if (perf_counts(net_evsel->counts, 0, 0)->val != 600 ||
	    perf_counts(sched_evsel->counts, 0, 0)->val != 3 ||
	    perf_counts(sched_evsel->counts, 1, 0)->val != 7) {
		pr_debug("Unexpected mixed group counts for %s: net=%llu sched=(%llu, %llu)\n",
			 group_str,
			 (unsigned long long)perf_counts(net_evsel->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(sched_evsel->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(sched_evsel->counts, 1, 0)->val);
		goto out;
	}

	ret = TEST_OK;
out:
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__put(evlist);
	return ret;
}

static int run_partial_overlap_group_case(const char *cpu_list, int c0, int c1,
					  int leader_cpu)
{
	char sched_path[] = "/tmp/perf-tool-grp-partial-XXXXXX";
	struct target target = {
		.system_wide = true,
		.cpu_list = cpu_list,
	};
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct evsel *evsel, *leader_evsel = NULL, *member_evsel = NULL;
	char sched_snap1[256], sched_snap2[256];
	int sched_fd = -1, ret = TEST_FAIL;
	u64 exp_leader = leader_cpu == c0 ? 3 : 7;

	if (!evlist)
		return TEST_FAIL;

	sched_fd = mkstemp(sched_path);
	if (sched_fd < 0)
		goto out;
	unlink(sched_path);

	snprintf(sched_snap1, sizeof(sched_snap1),
		 "version 17\n"
		 "cpu%d 10 0 0 0 0 0 1000 0 0\n"
		 "cpu%d 20 0 0 0 0 0 2000 0 0\n",
		 c0, c1);
	snprintf(sched_snap2, sizeof(sched_snap2),
		 "version 17\n"
		 "cpu%d 13 0 0 0 0 0 1400 0 0\n"
		 "cpu%d 27 0 0 0 0 0 2900 0 0\n",
		 c0, c1);

	parse_events_error__init(&err);
	if (parse_events(evlist, "{schedstat_yield,schedstat_runtime}", &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	if (evlist__create_maps(evlist, &target) < 0)
		goto out;

	if (write_temp_file(sched_fd, sched_snap1) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		enum tool_pmu_event ev = evsel__tool_event(evsel);
		int fd;

		evsel->supported = true;
		evsel->core.system_wide = true;
		if (evsel__is_group_leader(evsel)) {
			struct perf_cpu_map *subset = perf_cpu_map__new_int(leader_cpu);

			if (!subset)
				goto out;
			perf_cpu_map__put(evsel->core.cpus);
			evsel->core.cpus = subset;
			evsel->core.attr.disabled = 1;
			leader_evsel = evsel;
		} else {
			member_evsel = evsel;
		}
		if (evsel__alloc_counts(evsel) < 0 ||
		    evsel__open(evsel, evsel->core.cpus, evsel->core.threads) < 0)
			goto out;
		if (!evsel->disabled)
			goto out;
		if (ev != TOOL_PMU__EVENT_SCHEDSTAT_YIELD &&
		    ev != TOOL_PMU__EVENT_SCHEDSTAT_RUNTIME)
			goto out;
		fd = *(int *)xyarray__entry(evsel->core.fd, 0, 0);
		if (fd < 0 || dup2(sched_fd, fd) < 0)
			goto out;
	}

	if (!leader_evsel || !member_evsel)
		goto out;

	evlist__enable(evlist);

	if (write_temp_file(sched_fd, sched_snap2) < 0)
		goto out;

	evlist__disable(evlist);

	if (evsel__read_counter(leader_evsel, 0, 0) < 0 ||
	    evsel__read_counter(member_evsel, 0, 0) < 0 ||
	    evsel__read_counter(member_evsel, 1, 0) < 0)
		goto out;

	if (perf_counts(leader_evsel->counts, 0, 0)->val != exp_leader ||
	    perf_counts(member_evsel->counts, 0, 0)->val != 400 ||
	    perf_counts(member_evsel->counts, 1, 0)->val != 900) {
		pr_debug("Unexpected partial-overlap counts (leader_cpu=%d): leader=%llu member=(%llu, %llu)\n",
			 leader_cpu,
			 (unsigned long long)perf_counts(leader_evsel->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(member_evsel->counts, 0, 0)->val,
			 (unsigned long long)perf_counts(member_evsel->counts, 1, 0)->val);
		goto out;
	}

	ret = TEST_OK;
out:
	if (sched_fd >= 0)
		close(sched_fd);
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__put(evlist);
	return ret;
}

static int run_orphaned_tool_member_case(const char *cpu_list, int net_fd)
{
	static const char net_snap1[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    1000   10  0  0  0  0  0  0    2000   20  0  0  0  0  0   0\n";
	static const char net_snap2[] =
		"Inter-|   Receive |  Transmit\n"
		" face |bytes packets errs drop fifo frame compressed multicast|bytes packets...\n"
		"    lo:    1600   15  0  0  0  0  0  0    2000   20  0  0  0  0  0   0\n";
	struct target target = {
		.system_wide = true,
		.cpu_list = cpu_list,
	};
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct evsel *evsel, *net_evsel = NULL;
	int ret = TEST_FAIL;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, "{schedstat_yield,net_rx_bytes}", &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	if (evlist__create_maps(evlist, &target) < 0)
		goto out;

	if (write_temp_file(net_fd, net_snap1) < 0)
		goto out;

	evlist__for_each_entry(evlist, evsel) {
		if (evsel__is_group_leader(evsel)) {
			/* Simulate a leader that failed to open (core.fd == NULL). */
			evsel->core.attr.disabled = 1;
			evsel->supported = false;
			continue;
		}
		net_evsel = evsel;
		evsel->supported = true;
		evsel->core.system_wide = true;
		if (evsel__alloc_counts(evsel) < 0 ||
		    evsel__open(evsel, evsel->core.cpus, evsel->core.threads) < 0)
			goto out;
		if (!evsel->disabled)
			goto out;
		if (dup2(net_fd, *(int *)xyarray__entry(evsel->core.fd, 0, 0)) < 0)
			goto out;
	}

	if (!net_evsel)
		goto out;

	evlist__enable(evlist);
	if (net_evsel->disabled)
		goto out;

	if (write_temp_file(net_fd, net_snap2) < 0)
		goto out;

	evlist__disable(evlist);
	if (!net_evsel->disabled)
		goto out;

	if (evsel__read_counter(net_evsel, 0, 0) < 0 ||
	    perf_counts(net_evsel->counts, 0, 0)->val != 600) {
		pr_debug("Unexpected orphaned tool member count: %llu\n",
			 (unsigned long long)perf_counts(net_evsel->counts, 0, 0)->val);
		goto out;
	}

	ret = TEST_OK;
out:
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__put(evlist);
	return ret;
}

/*
 * Verify grouping memory_*, net_*, or schedstat_* with duration_time does not
 * confuse struct evsel's anonymous tool-event union across enable/disable/read.
 */
static int run_duration_time_group_case(const char *group_str, const char *cpu_list)
{
	struct target target = {
		.system_wide = true,
		.cpu_list = cpu_list,
	};
	struct evlist *evlist = evlist__new();
	struct parse_events_error err;
	struct evsel *evsel, *leader;
	int ret = TEST_FAIL;

	if (!evlist)
		return TEST_FAIL;

	parse_events_error__init(&err);
	if (parse_events(evlist, group_str, &err)) {
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);

	if (evlist__create_maps(evlist, &target) < 0)
		goto out;

	leader = evlist__first(evlist);
	leader->core.attr.disabled = 1;
	evlist__for_each_entry(evlist, evsel) {
		evsel->supported = true;
		evsel->core.system_wide = true;
		evsel->core.attr.read_format |= PERF_FORMAT_ID | PERF_FORMAT_GROUP;
		if (evsel__alloc_counts(evsel) < 0 ||
		    evsel__open(evsel, evsel->core.cpus, evsel->core.threads) < 0)
			goto out;
	}

	evlist__enable(evlist);
	evlist__for_each_entry(evlist, evsel) {
		if (evsel__read_counter(evsel, 0, 0) < 0)
			goto out;
		perf_counts__set_loaded(evsel->counts, 0, 0, false);
	}
	evlist__disable(evlist);
	evlist__for_each_entry(evlist, evsel) {
		if (evsel__read_counter(evsel, 0, 0) < 0)
			goto out;
	}
	/* Re-enable after duration_time has non-zero accumulated_time. */
	evlist__enable(evlist);
	evlist__disable(evlist);

	ret = TEST_OK;
out:
	evlist__for_each_entry(evlist, evsel)
		evsel__close(evsel);
	evlist__put(evlist);
	return ret;
}

static int test__tool_pmu_mixed_group_events(struct test_suite *test __maybe_unused,
					     int subtest __maybe_unused)
{
	char net_path[] = "/tmp/perf-tool-grp-net-XXXXXX";
	char sched_path[] = "/tmp/perf-tool-grp-sched-XXXXXX";
	struct perf_cpu_map *online = NULL;
	char cpu_list[64];
	int net_fd = -1, sched_fd = -1, c0, c1, ret = TEST_FAIL;

	if (access("/proc/net/dev", R_OK) != 0 ||
	    access("/proc/schedstat", R_OK) != 0)
		return TEST_SKIP;

	online = cpu_map__online();
	if (!online || perf_cpu_map__nr(online) < 2) {
		perf_cpu_map__put(online);
		return TEST_SKIP;
	}
	c0 = perf_cpu_map__cpu(online, 0).cpu;
	c1 = perf_cpu_map__cpu(online, 1).cpu;
	perf_cpu_map__put(online);
	snprintf(cpu_list, sizeof(cpu_list), "%d,%d", c0, c1);

	net_fd = mkstemp(net_path);
	if (net_fd < 0)
		goto out;
	unlink(net_path);

	sched_fd = mkstemp(sched_path);
	if (sched_fd < 0)
		goto out;
	unlink(sched_path);

	if (run_mixed_group_case("{schedstat_yield,net_rx_bytes}",
				 cpu_list, c0, c1, net_fd, sched_fd) != TEST_OK)
		goto out;
	if (run_mixed_group_case("{net_rx_bytes,schedstat_yield}",
				 cpu_list, c0, c1, net_fd, sched_fd) != TEST_OK)
		goto out;
	if (run_partial_overlap_group_case(cpu_list, c0, c1, c0) != TEST_OK)
		goto out;
	if (run_partial_overlap_group_case(cpu_list, c0, c1, c1) != TEST_OK)
		goto out;
	if (run_orphaned_tool_member_case(cpu_list, net_fd) != TEST_OK)
		goto out;
	if (run_duration_time_group_case("{memory_rss,duration_time}", cpu_list) != TEST_OK)
		goto out;
	if (run_duration_time_group_case("{net_rx_bytes,duration_time}", cpu_list) != TEST_OK)
		goto out;
	if (run_duration_time_group_case("{schedstat_yield,duration_time}", cpu_list) != TEST_OK)
		goto out;

	ret = TEST_OK;
out:
	if (net_fd >= 0)
		close(net_fd);
	if (sched_fd >= 0)
		close(sched_fd);
	return ret;
}

static struct test_case tests__tool_pmu[] = {
	TEST_CASE("Parsing without PMU name", tool_pmu_without_pmu),
	TEST_CASE("Parsing with PMU name", tool_pmu_with_pmu),
	TEST_CASE("Incremental open error unwind boundary", tool_pmu_incremental_open_unwind),
	TEST_CASE("Memory events", tool_pmu_memory_events),
	TEST_CASE("Network events", tool_pmu_net_events),
	TEST_CASE("Schedstat events", tool_pmu_schedstat_events),
	TEST_CASE("Mixed CPU-map tool groups", tool_pmu_mixed_group_events),
	{	.name = NULL, }
};

struct test_suite suite__tool_pmu = {
	.desc = "Tool PMU",
	.test_cases = tests__tool_pmu,
};
