// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2021 Facebook */
/* Copyright (c) 2021 Google */

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <linux/err.h>
#include <linux/perf_event.h>
#include <api/fs/fs.h>
#include <bpf/bpf.h>
#include <bpf/btf.h>
#include <perf/bpf_perf.h>

#include "affinity.h"
#include "bpf_counter.h"
#include "cgroup.h"
#include "counts.h"
#include "debug.h"
#include "evsel.h"
#include "evlist.h"
#include "target.h"
#include "cpumap.h"
#include "thread_map.h"

#include "bpf_skel/bperf_cgroup.h"
#include "bpf_skel/bperf_cgroup.skel.h"

static struct perf_event_attr cgrp_switch_attr = {
	.type = PERF_TYPE_SOFTWARE,
	.config = PERF_COUNT_SW_CGROUP_SWITCHES,
	.size = sizeof(cgrp_switch_attr),
	.sample_period = 1,
	.disabled = 1,
};

static struct evsel *cgrp_switch;
static struct bperf_cgroup_bpf *skel;

#define FD(evt, cpu) (*(int *)xyarray__entry(evt->core.fd, cpu, 0))

static void setup_rodata(struct bperf_cgroup_bpf *sk, int evlist_size)
{
	int map_size, total_cpus = cpu__max_cpu().cpu;

	sk->rodata->num_events = evlist_size / nr_cgroups;

	if (cgroup_is_v2("perf_event") > 0)
		sk->rodata->use_cgroup_v2 = 1;

	BUG_ON(evlist_size % nr_cgroups != 0);

	/* we need one copy of events per cpu for reading */
	map_size = total_cpus * evlist_size / nr_cgroups;
	bpf_map__set_max_entries(sk->maps.events, map_size);
	bpf_map__set_max_entries(sk->maps.cgrp_idx, nr_cgroups);
	/*
	 * Per-CPU 2-way set-associative cache from leaf cgroup id to
	 * monitored ancestor indices (512..4096 leaf cgroups per CPU).
	 */
	map_size = 256;
	while (map_size < 2048 && map_size < nr_cgroups)
		map_size <<= 1;
	sk->rodata->cgrp_cache_mask = map_size - 1;
	bpf_map__set_max_entries(sk->maps.cgrp_ancestors, map_size);
	/* per-cgroup enabled runtime is stored once per cgroup (per-cpu) */
	bpf_map__set_max_entries(sk->maps.cgrp_runtime, nr_cgroups);
	/* cgroup result needs all events (per-cpu) */
	map_size = evlist_size;
	bpf_map__set_max_entries(sk->maps.cgrp_readings, map_size);
}

int bperf_cgroup__max_events(void)
{
	static int max_events;

	if (!max_events) {
		struct btf *btf = btf__load_vmlinux_btf();

		if (!IS_ERR_OR_NULL(btf) &&
		    btf__find_by_name_kind(btf, "bpf_iter_num_new",
					   BTF_KIND_FUNC) > 0)
			max_events = BPERF_CGROUP__MAX_EVENTS;
		else
			max_events = BPERF_CGROUP__MAX_EVENTS_LEGACY;

		if (!IS_ERR_OR_NULL(btf))
			btf__free(btf);
	}
	return max_events;
}

static void test_max_events_program_load(void)
{
#ifndef NDEBUG
	/*
	 * Test that the program verifies with the maximum number of events. If
	 * this test fails unfortunately perf needs recompiling with a lower
	 * BPERF_CGROUP__MAX_EVENTS to avoid BPF verifier issues.
	 *
	 * Verification depends only on rodata->num_events and use_cgroup_v2, so
	 * leave per-CPU/hash maps at minimal max_entries to avoid large
	 * transient per-CPU allocations when nr_cgroups is high.
	 */
	int max_per_cgrp = bperf_cgroup__max_events();
	int err;
	struct bperf_cgroup_bpf *test_skel = bperf_cgroup_bpf__open();

	if (!test_skel) {
		pr_err("Failed to open cgroup skeleton\n");
		return;
	}
	test_skel->rodata->num_events = max_per_cgrp;
	if (cgroup_is_v2("perf_event") > 0)
		test_skel->rodata->use_cgroup_v2 = 1;
	err = bperf_cgroup_bpf__load(test_skel);
	if (err) {
		pr_err("Failed to load cgroup skeleton with max events %d.\n",
		       max_per_cgrp);
	}
	bperf_cgroup_bpf__destroy(test_skel);
#endif
}

static int bperf_load_program(struct evlist *evlist)
{
	struct bpf_link *link;
	struct evsel *evsel;
	struct cgroup *cgrp, *leader_cgrp;
	unsigned int i;
	struct perf_cpu cpu;
	int num_events;
	int map_fd, prog_fd, err;

	set_max_rlimit();

	if (nr_cgroups == 0 || evlist__nr_entries(evlist) % nr_cgroups != 0) {
		pr_err("Invalid cgroup or event count\n");
		return -EINVAL;
	}
	num_events = evlist__nr_entries(evlist) / nr_cgroups;

	test_max_events_program_load();

	skel = bperf_cgroup_bpf__open();
	if (!skel) {
		pr_err("Failed to open cgroup skeleton\n");
		return -1;
	}
	setup_rodata(skel, evlist__nr_entries(evlist));

	err = bperf_cgroup_bpf__load(skel);
	if (err) {
		pr_err("Failed to load cgroup skeleton\n");
		goto out;
	}

	/*
	 * Populate global perf events and cgrp_idx before attaching
	 * on_cgrp_switch so early context switches see initialized maps.
	 */
	cgrp = NULL;
	i = 0;

	evlist__for_each_entry(evlist, evsel) {
		if (cgrp == NULL || evsel->cgrp == leader_cgrp) {
			unsigned int j;

			leader_cgrp = evsel->cgrp;
			evsel->cgrp = NULL;

			/* open single copy of the events w/o cgroup */
			err = evsel__open_per_cpu(evsel, evsel->core.cpus, -1);
			if (err == 0)
				evsel->supported = true;

			map_fd = bpf_map__fd(skel->maps.events);
			perf_cpu_map__for_each_cpu(cpu, j, evsel->core.cpus) {
				int fd = FD(evsel, j);
				__u32 idx = cpu.cpu * num_events + evsel->core.idx;

				bpf_map_update_elem(map_fd, &idx, &fd, BPF_ANY);
			}

			evsel->cgrp = leader_cgrp;
		}

		if (evsel->cgrp == cgrp)
			continue;

		cgrp = evsel->cgrp;

		if (read_cgroup_id(cgrp) < 0) {
			pr_debug("Failed to get cgroup id for %s\n", cgrp->name);
			cgrp->id = 0;
		}

		map_fd = bpf_map__fd(skel->maps.cgrp_idx);
		err = bpf_map_update_elem(map_fd, &cgrp->id, &i, BPF_ANY);
		if (err < 0) {
			pr_err("Failed to update cgroup index map\n");
			goto out;
		}

		i++;
	}

	/*
	 * Propagate supported flag from leaders to followers. Follower events
	 * are not opened, so their supported flag remains false.
	 */
	{
		struct evsel *leader;

		evlist__for_each_entry(evlist, evsel) {
			leader = evlist__find_evsel(evlist, evsel->core.idx % num_events);
			if (leader)
				evsel->supported = leader->supported;
		}
	}

	err = -1;
	cgrp_switch = evsel__new(&cgrp_switch_attr);
	if (evsel__open_per_cpu(cgrp_switch, evlist__core(evlist)->all_cpus, -1) < 0) {
		pr_err("Failed to open cgroup switches event\n");
		goto out;
	}

	perf_cpu_map__for_each_cpu(cpu, i, evlist__core(evlist)->all_cpus) {
		link = bpf_program__attach_perf_event(skel->progs.on_cgrp_switch,
						      FD(cgrp_switch, i));
		if (IS_ERR(link)) {
			pr_err("Failed to attach cgroup program\n");
			err = PTR_ERR(link);
			goto out;
		}
	}

	/*
	 * bperf uses BPF_PROG_TEST_RUN to get accurate reading. Check
	 * whether the kernel support it
	 */
	prog_fd = bpf_program__fd(skel->progs.trigger_read);
	err = bperf_trigger_reading(prog_fd, 0);
	if (err) {
		pr_warning("The kernel does not support test_run for raw_tp BPF programs.\n"
			   "Therefore, --for-each-cgroup might show inaccurate readings\n");
		err = 0;
	}

out:
	return err;
}

static int bperf_cgrp__load(struct evsel *evsel,
			    struct target *target __maybe_unused)
{
	static bool bperf_loaded = false;

	evsel->bperf_leader_prog_fd = -1;
	evsel->bperf_leader_link_fd = -1;

	if (!bperf_loaded && bperf_load_program(evsel->evlist))
		return -1;

	bperf_loaded = true;
	/* just to bypass bpf_counter_skip() */
	evsel->follower_skel = (struct bperf_follower_bpf *)skel;

	return 0;
}

static int bperf_cgrp__install_pe(struct evsel *evsel __maybe_unused,
				  int cpu_map_idx __maybe_unused,
				  int fd __maybe_unused)
{
	/* nothing to do */
	return 0;
}

/*
 * trigger the leader prog on each cpu, so the cgrp_reading map could get
 * the latest results.
 */
static int bperf_cgrp__sync_counters(struct evlist *evlist)
{
	struct perf_cpu cpu;
	unsigned int idx;
	int prog_fd = bpf_program__fd(skel->progs.trigger_read);

	perf_cpu_map__for_each_cpu(cpu, idx, evlist__core(evlist)->all_cpus)
		bperf_trigger_reading(prog_fd, cpu.cpu);

	return 0;
}

static int bperf_cgrp__enable(struct evsel *evsel)
{
	if (evsel->core.idx)
		return 0;

	bperf_cgrp__sync_counters(evsel->evlist);

	skel->bss->enabled = 1;
	return 0;
}

static int bperf_cgrp__disable(struct evsel *evsel)
{
	if (evsel->core.idx)
		return 0;

	bperf_cgrp__sync_counters(evsel->evlist);

	skel->bss->enabled = 0;
	return 0;
}

/*
 * Pinned events and their group siblings are never multiplexed: they are either
 * active (running == enabled) or frozen in PERF_EVENT_STATE_ERROR. Pairing them
 * with shared cgrp_runtime.enabled would spuriously scale counts after an error.
 */
static bool bperf_cgrp__is_pinned(const struct evsel *evsel)
{
	const struct evsel *leader = evsel__leader(evsel);

	return evsel->core.attr.pinned || (leader && leader->core.attr.pinned);
}

static bool bperf_cgrp__rt_consistent(const struct bperf_cgrp_runtime *rt_start,
				      const struct bperf_cgrp_runtime *rt_end,
				      int cpu)
{
	return !(rt_start[cpu].seq & 1) &&
	       rt_start[cpu].seq == rt_end[cpu].seq &&
	       rt_start[cpu].enabled == rt_end[cpu].enabled;
}

#define BPERF_CGRP_REREAD_MAX_RETRIES 4

/*
 * Re-read a cgroup's events on CPUs whose cgrp_runtime.seq changed during the
 * initial pass, reusing the prior runtime snapshot across events and retries to
 * keep the live seqlock window short.
 */
static int bperf_cgrp__reread_dirty(int reading_map_fd, int runtime_map_fd,
				    struct evsel *cgrp_first, int num_events,
				    __u32 cgrp_idx, int total_cpus,
				    struct bperf_cgroup_val *values,
				    struct bperf_cgrp_runtime *rt_prev,
				    struct bperf_cgrp_runtime *rt_cur,
				    const bool *dirty_cpus, bool *pending)
{
	struct evsel *ev = cgrp_first;
	int k;

	for (k = 0; k < num_events; k++) {
		__u32 idx = ev->core.idx;
		unsigned int i;
		struct perf_cpu cpu;
		int remaining = 0, retry;

		if (ev->supported) {
			memset(pending, 0, total_cpus * sizeof(*pending));
			perf_cpu_map__for_each_cpu(cpu, i, ev->core.cpus) {
				if (dirty_cpus[cpu.cpu]) {
					pending[cpu.cpu] = true;
					remaining++;
				}
			}
		}

		for (retry = 0; retry < BPERF_CGRP_REREAD_MAX_RETRIES &&
		     remaining > 0; retry++) {
			struct bperf_cgrp_runtime *tmp;
			int err;

			err = bpf_map_lookup_elem(reading_map_fd, &idx, values);
			if (err)
				return err;
			err = bpf_map_lookup_elem(runtime_map_fd, &cgrp_idx,
						  rt_cur);
			if (err)
				return err;

			perf_cpu_map__for_each_cpu(cpu, i, ev->core.cpus) {
				struct perf_counts_values *counts;
				__u64 ena, run;

				if (!pending[cpu.cpu])
					continue;
				if (!bperf_cgrp__rt_consistent(rt_prev, rt_cur,
							       cpu.cpu))
					continue;

				counts = perf_counts(ev->counts, i, 0);
				run = values[cpu.cpu].running;
				if (bperf_cgrp__is_pinned(ev)) {
					ena = run;
				} else {
					ena = rt_cur[cpu.cpu].enabled;
					if (run > ena)
						ena = run;
				}

				counts->val = values[cpu.cpu].counter;
				counts->ena = ena;
				counts->run = run;
				pending[cpu.cpu] = false;
				remaining--;
			}

			tmp = rt_prev;
			rt_prev = rt_cur;
			rt_cur = tmp;
		}

		if (k + 1 < num_events)
			ev = evsel__next(ev);
	}

	return 0;
}

static int bperf_cgrp__read(struct evsel *evsel)
{
	struct evlist *evlist = evsel->evlist;
	int total_cpus = cpu__max_cpu().cpu;
	int num_events = evlist__nr_entries(evlist) / nr_cgroups;
	struct perf_counts_values *counts;
	struct bperf_cgroup_val *values = NULL;
	struct bperf_cgrp_runtime *rt_start = NULL, *rt_end = NULL;
	bool *dirty_cpus = NULL, *pending = NULL;
	struct evsel *cgrp_first = NULL;
	bool live;
	int reading_map_fd, runtime_map_fd, err = 0;

	if (evsel->core.idx)
		return 0;

	/*
	 * In interval mode (perf stat -I), enabled remains non-zero during
	 * bperf_cgrp__read(). Signal on_cgrp_switch() to bracket cgroup
	 * updates with cgrp_runtime.seq atomics before syncing all CPUs;
	 * bperf_cgrp__sync_counters() runs trigger_read on every CPU, so any
	 * prior unlocked switch has completed before we begin reading maps.
	 */
	live = skel->bss->enabled != 0;
	if (live)
		__atomic_store_n(&skel->bss->reading, 1, __ATOMIC_RELEASE);

	bperf_cgrp__sync_counters(evsel->evlist);

	values = calloc(total_cpus, sizeof(*values));
	rt_start = calloc(total_cpus, sizeof(*rt_start));
	if (live) {
		rt_end = calloc(total_cpus, sizeof(*rt_end));
		dirty_cpus = calloc(total_cpus, sizeof(*dirty_cpus));
		pending = calloc(total_cpus, sizeof(*pending));
	}
	if (!values || !rt_start ||
	    (live && (!rt_end || !dirty_cpus || !pending))) {
		err = -ENOMEM;
		goto out;
	}

	reading_map_fd = bpf_map__fd(skel->maps.cgrp_readings);
	runtime_map_fd = bpf_map__fd(skel->maps.cgrp_runtime);

	evlist__for_each_entry(evlist, evsel) {
		__u32 idx = evsel->core.idx;
		__u32 cgrp_idx = idx / num_events;
		unsigned int i;
		struct perf_cpu cpu;

		if (idx % num_events == 0) {
			cgrp_first = evsel;
			err = bpf_map_lookup_elem(runtime_map_fd, &cgrp_idx,
						  rt_start);
			if (err) {
				pr_err("bpf runtime lookup failed: cgrp_idx=%u, cgrp=%s\n",
				       cgrp_idx, evsel->cgrp->name);
				goto out;
			}
		}

		err = bpf_map_lookup_elem(reading_map_fd, &idx, values);
		if (err) {
			pr_err("bpf map lookup failed: idx=%u, event=%s, cgrp=%s\n",
			       idx, evsel__name(evsel), evsel->cgrp->name);
			goto out;
		}

		perf_cpu_map__for_each_cpu(cpu, i, evsel->core.cpus) {
			__u64 ena, run;

			counts = perf_counts(evsel->counts, i, 0);
			if (!evsel->supported) {
				counts->val = 0;
				counts->ena = 0;
				counts->run = 0;
				continue;
			}

			run = values[cpu.cpu].running;
			if (bperf_cgrp__is_pinned(evsel)) {
				ena = run;
			} else {
				ena = rt_start[cpu.cpu].enabled;
				if (run > ena)
					ena = run;
			}

			counts->val = values[cpu.cpu].counter;
			counts->ena = ena;
			counts->run = run;
		}

		/*
		 * Verify runtime seq stayed even and unchanged across this
		 * cgroup's event reads. In interval mode (perf stat -I),
		 * on_cgrp_switch() can race on active CPUs; re-read only those
		 * CPUs per event with a tight seqlock check.
		 */
		if (live && (idx + 1) % num_events == 0) {
			bool any_dirty = false;
			int c;

			err = bpf_map_lookup_elem(runtime_map_fd, &cgrp_idx,
						  rt_end);
			if (err) {
				pr_err("bpf runtime lookup failed: cgrp_idx=%u, cgrp=%s\n",
				       cgrp_idx, evsel->cgrp->name);
				goto out;
			}

			for (c = 0; c < total_cpus; c++) {
				dirty_cpus[c] = !bperf_cgrp__rt_consistent(rt_start,
									   rt_end,
									   c);
				if (dirty_cpus[c])
					any_dirty = true;
			}

			if (any_dirty) {
				err = bperf_cgrp__reread_dirty(reading_map_fd,
							       runtime_map_fd,
							       cgrp_first,
							       num_events,
							       cgrp_idx,
							       total_cpus,
							       values, rt_end,
							       rt_start,
							       dirty_cpus,
							       pending);
				if (err)
					goto out;
			}
		}
	}

out:
	if (live)
		__atomic_store_n(&skel->bss->reading, 0, __ATOMIC_RELEASE);
	free(pending);
	free(dirty_cpus);
	free(rt_end);
	free(rt_start);
	free(values);
	return err;
}

static int bperf_cgrp__destroy(struct evsel *evsel)
{
	if (evsel->core.idx)
		return 0;

	bperf_cgroup_bpf__destroy(skel);
	evsel__put(cgrp_switch);  // it'll destroy on_switch progs too

	return 0;
}

struct bpf_counter_ops bperf_cgrp_ops = {
	.load       = bperf_cgrp__load,
	.enable     = bperf_cgrp__enable,
	.disable    = bperf_cgrp__disable,
	.read       = bperf_cgrp__read,
	.install_pe = bperf_cgrp__install_pe,
	.destroy    = bperf_cgrp__destroy,
};
