// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2021 Facebook */
/* Copyright (c) 2021 Google */

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <linux/err.h>
#include <linux/perf_event.h>
#include <api/fs/fs.h>
#include <bpf/bpf.h>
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
static struct perf_cpu_map *bperf_possible_cpus;
static int *bperf_cpu_to_slot;
static int bperf_cpu_to_slot_len;

static void bperf_cgrp__free_cpu_slots(void)
{
	free(bperf_cpu_to_slot);
	bperf_cpu_to_slot = NULL;
	bperf_cpu_to_slot_len = 0;
	perf_cpu_map__put(bperf_possible_cpus);
	bperf_possible_cpus = NULL;
}

/*
 * Cache the possible-CPU map matching the dense for_each_possible_cpu() slot
 * order returned by full-map bpf_map_lookup_elem() on PERCPU_ARRAY maps, plus
 * an O(1) logical-CPU-to-slot lookup table for bperf_cgrp__read().
 */
static int bperf_cgrp__init_cpu_slots(void)
{
	struct perf_cpu_map *cpus = NULL;
	struct perf_cpu cpu;
	char *buf = NULL;
	size_t size;
	int max_cpu = -1, slot;
	unsigned int idx;

	bperf_cgrp__free_cpu_slots();

	if (!sysfs__read_str("devices/system/cpu/possible", &buf, &size)) {
		if (buf && buf[0] != '\0')
			cpus = perf_cpu_map__new(buf);
		free(buf);
	}
	if (!cpus || perf_cpu_map__has_any_cpu_or_is_empty(cpus)) {
		char fallback[32];
		int nr = cpu__max_cpu().cpu;

		perf_cpu_map__put(cpus);
		cpus = NULL;
		if (nr > 0) {
			snprintf(fallback, sizeof(fallback), "0-%d", nr - 1);
			cpus = perf_cpu_map__new(fallback);
		}
	}
	if (!cpus || perf_cpu_map__has_any_cpu_or_is_empty(cpus)) {
		perf_cpu_map__put(cpus);
		return -ENOMEM;
	}

	perf_cpu_map__for_each_cpu(cpu, idx, cpus) {
		if (cpu.cpu > max_cpu)
			max_cpu = cpu.cpu;
	}
	if (max_cpu < 0) {
		perf_cpu_map__put(cpus);
		return -EINVAL;
	}

	bperf_cpu_to_slot = malloc((max_cpu + 1) * sizeof(*bperf_cpu_to_slot));
	if (!bperf_cpu_to_slot) {
		perf_cpu_map__put(cpus);
		return -ENOMEM;
	}
	bperf_cpu_to_slot_len = max_cpu + 1;
	for (slot = 0; slot < bperf_cpu_to_slot_len; slot++)
		bperf_cpu_to_slot[slot] = -1;

	perf_cpu_map__for_each_cpu(cpu, idx, cpus) {
		if (cpu.cpu >= 0)
			bperf_cpu_to_slot[cpu.cpu] = (int)idx;
	}

	bperf_possible_cpus = cpus;
	return 0;
}

static inline int bperf_cgrp__cpu_slot(struct perf_cpu cpu)
{
	if (cpu.cpu < 0 || cpu.cpu >= bperf_cpu_to_slot_len)
		return -1;
	return bperf_cpu_to_slot[cpu.cpu];
}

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
	/* previous result is saved in a per-cpu array */
	map_size = evlist_size / nr_cgroups;
	bpf_map__set_max_entries(sk->maps.prev_readings, map_size);
	/* cgroup result needs all events (per-cpu) */
	map_size = evlist_size;
	bpf_map__set_max_entries(sk->maps.cgrp_readings, map_size);
}

static void test_max_events_program_load(void)
{
#ifndef NDEBUG
	/*
	 * Test that the program verifies with the maximum number of events. If
	 * this test fails unfortunately perf needs recompiling with a lower
	 * BPERF_CGROUP__MAX_EVENTS to avoid BPF verifier issues.
	 */
	int err, max_events = BPERF_CGROUP__MAX_EVENTS * nr_cgroups;
	struct bperf_cgroup_bpf *test_skel = bperf_cgroup_bpf__open();

	if (!test_skel) {
		pr_err("Failed to open cgroup skeleton\n");
		return;
	}
	setup_rodata(test_skel, max_events);
	err = bperf_cgroup_bpf__load(test_skel);
	if (err) {
		pr_err("Failed to load cgroup skeleton with max events %d.\n",
			BPERF_CGROUP__MAX_EVENTS);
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

	err = bperf_cgrp__init_cpu_slots();
	if (err)
		return err;

	test_max_events_program_load();

	skel = bperf_cgroup_bpf__open();
	if (!skel) {
		pr_err("Failed to open cgroup skeleton\n");
		err = -1;
		goto out;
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
	if (err)
		bperf_cgrp__free_cpu_slots();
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

static int bperf_cgrp__read(struct evsel *evsel)
{
	struct evlist *evlist = evsel->evlist;
	int nr_possible;
	struct perf_counts_values *counts;
	struct bpf_perf_event_value *values;
	int reading_map_fd, err = 0;

	if (evsel->core.idx)
		return 0;

	nr_possible = bperf_possible_cpus ?
		      perf_cpu_map__nr(bperf_possible_cpus) : 0;
	if (!bperf_possible_cpus || nr_possible <= 0)
		return -EINVAL;

	bperf_cgrp__sync_counters(evsel->evlist);

	values = calloc(nr_possible, sizeof(*values));
	if (values == NULL)
		return -ENOMEM;

	reading_map_fd = bpf_map__fd(skel->maps.cgrp_readings);

	evlist__for_each_entry(evlist, evsel) {
		__u32 idx = evsel->core.idx;
		unsigned int i;
		struct perf_cpu cpu;

		err = bpf_map_lookup_elem(reading_map_fd, &idx, values);
		if (err) {
			pr_err("bpf map lookup failed: idx=%u, event=%s, cgrp=%s\n",
			       idx, evsel__name(evsel), evsel->cgrp->name);
			goto out;
		}

		perf_cpu_map__for_each_cpu(cpu, i, evsel->core.cpus) {
			int slot = bperf_cgrp__cpu_slot(cpu);

			if (slot < 0)
				continue;

			counts = perf_counts(evsel->counts, i, 0);
			counts->val = values[slot].counter;
			counts->ena = values[slot].enabled;
			counts->run = values[slot].running;
		}
	}

out:
	free(values);
	return err;
}

static int bperf_cgrp__destroy(struct evsel *evsel)
{
	if (evsel->core.idx)
		return 0;

	bperf_cgroup_bpf__destroy(skel);
	evsel__put(cgrp_switch);  // it'll destroy on_switch progs too
	bperf_cgrp__free_cpu_slots();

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
