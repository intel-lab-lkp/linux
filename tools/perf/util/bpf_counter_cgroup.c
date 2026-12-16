// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2021 Facebook */
/* Copyright (c) 2021 Google */

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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

static void setup_rodata(struct bperf_cgroup_bpf *sk, struct evlist *evlist)
{
	int evlist_size = evlist__nr_entries(evlist);
	int num_events = evlist_size / nr_cgroups;
	int map_size, total_cpus = cpu__max_cpu().cpu;
	struct evsel *evsel;

	sk->rodata->num_events = num_events;

	if (cgroup_is_v2("perf_event") > 0)
		sk->rodata->use_cgroup_v2 = 1;

	BUG_ON(evlist_size % nr_cgroups != 0);

	evlist__for_each_entry(evlist, evsel) {
		int idx = evsel->core.idx;

		if (idx < 0 || idx >= num_events)
			continue;
		if (bperf_cgrp__is_pinned(evsel) &&
		    idx < BPERF_CGROUP__MAX_EVENTS)
			sk->rodata->pinned_mask[idx >> 6] |= 1ULL << (idx & 63);
	}

	/* we need one copy of events per cpu for reading */
	map_size = total_cpus * num_events;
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
	/* previous result is saved in a per-cpu array sized to num_events */
	bpf_map__set_max_entries(sk->maps.prev_readings, num_events);
	/* per-cgroup enabled runtime is stored once per cgroup (per-cpu) */
	bpf_map__set_max_entries(sk->maps.cgrp_runtime, nr_cgroups);
	/* cgroup result needs all events (per-cpu) */
	map_size = evlist_size;
	bpf_map__set_max_entries(sk->maps.cgrp_readings, map_size);
}

static bool bperf_use_iter;

static void bperf_cgrp__select_progs(struct bperf_cgroup_bpf *sk, bool use_iter)
{
	bpf_program__set_autoload(sk->progs.on_cgrp_switch, use_iter);
	bpf_program__set_autoload(sk->progs.trigger_read, use_iter);
	bpf_program__set_autoload(sk->progs.on_cgrp_switch_legacy, !use_iter);
	bpf_program__set_autoload(sk->progs.trigger_read_legacy, !use_iter);
}

static struct bpf_program *
bperf_cgrp__on_switch_prog(struct bperf_cgroup_bpf *sk)
{
	return bperf_use_iter ? sk->progs.on_cgrp_switch :
				sk->progs.on_cgrp_switch_legacy;
}

static struct bpf_program *
bperf_cgrp__trigger_prog(struct bperf_cgroup_bpf *sk)
{
	return bperf_use_iter ? sk->progs.trigger_read :
				sk->progs.trigger_read_legacy;
}

/* Kernel-internal errno 524 returned by verifier when kfuncs lack JIT. */
#define BPERF_BPF_KFUNC_UNSUPP 524

/*
 * Probe whether bpf_iter_num kfuncs are usable at runtime (requires libbpf
 * >= 1.2 at build time, Linux 6.4+ vmlinux BTF, BPF JIT enabled, and arch
 * kfunc JIT support). A single minimal load probe catches missing
 * bpf_iter_num_new in vmlinux BTF, bpf_jit_enable=0, and architectures where
 * bpf_add_kfunc_call() rejects kfuncs with -ENOTSUPP.
 */
static bool bperf_cgrp__probe_iter(void)
{
	struct bperf_cgroup_bpf *probe_skel = NULL;
	libbpf_print_fn_t prev_print;
	bool ok = false;
	int err;

	set_max_rlimit();

	prev_print = libbpf_set_print(NULL);
	probe_skel = bperf_cgroup_bpf__open();
	if (!probe_skel)
		goto out;

	if (!probe_skel->rodata->has_bpf_iter_num) {
		pr_debug("bperf_cgroup: built without bpf_iter_num support\n");
		goto out;
	}

	probe_skel->rodata->num_events = 1;
	if (cgroup_is_v2("perf_event") > 0)
		probe_skel->rodata->use_cgroup_v2 = 1;

	bpf_program__set_autoload(probe_skel->progs.on_cgrp_switch, true);
	bpf_program__set_autoload(probe_skel->progs.trigger_read, false);
	bpf_program__set_autoload(probe_skel->progs.on_cgrp_switch_legacy,
				  false);
	bpf_program__set_autoload(probe_skel->progs.trigger_read_legacy, false);

	err = bperf_cgroup_bpf__load(probe_skel);
	if (err == 0) {
		ok = true;
	} else if (err == -EPERM) {
		/*
		 * Unprivileged caller: report iterator cap so cmd_stat() does
		 * not print a misleading 128-event limit warning and lets the
		 * main BPF load surface the permission failure.
		 */
		pr_debug("bperf_cgroup: bpf_iter_num probe hit permission error (%d)\n",
			 err);
		ok = true;
	} else if (err == -BPERF_BPF_KFUNC_UNSUPP || err == -EOPNOTSUPP) {
		pr_debug("bperf_cgroup: kernel does not support bpf_iter_num kfuncs (%d)\n",
			 err);
	} else {
		pr_debug("bperf_cgroup: bpf_iter_num probe load failed (%d)\n",
			 err);
	}

out:
	bperf_cgroup_bpf__destroy(probe_skel);
	libbpf_set_print(prev_print);
	return ok;
}

int bperf_cgroup__max_events(void)
{
	static int max_events;

	if (!max_events) {
		max_events = bperf_cgrp__probe_iter() ?
			     BPERF_CGROUP__MAX_EVENTS :
			     BPERF_CGROUP__MAX_EVENTS_LEGACY;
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
	int max_per_cgrp = bperf_use_iter ? BPERF_CGROUP__MAX_EVENTS :
					    BPERF_CGROUP__MAX_EVENTS_LEGACY;
	int err;
	struct bperf_cgroup_bpf *test_skel = bperf_cgroup_bpf__open();

	if (!test_skel) {
		pr_err("Failed to open cgroup skeleton\n");
		return;
	}
	test_skel->rodata->num_events = max_per_cgrp;
	if (cgroup_is_v2("perf_event") > 0)
		test_skel->rodata->use_cgroup_v2 = 1;
	bperf_cgrp__select_progs(test_skel, bperf_use_iter);
	err = bperf_cgroup_bpf__load(test_skel);
	if (err) {
		pr_err("Failed to load cgroup skeleton with max events %d.\n",
		       max_per_cgrp);
	}
	bperf_cgroup_bpf__destroy(test_skel);
#endif
}

/*
 * Populate per-event exclude_guest flags after leader perf_events are opened
 * (since evsel__open_per_cpu() can adjust attr.exclude_guest per PMU) and
 * before attaching on_cgrp_switch.
 */
static void bperf_cgrp__init_excl_guest_cfg(struct bperf_cgroup_bpf *sk,
					    struct evlist *evlist,
					    int num_events)
{
	struct evsel *evsel;
	unsigned int nr_excl_guest = 0, nr_incl_guest = 0;

	evlist__for_each_entry(evlist, evsel) {
		int idx = evsel->core.idx;

		if (idx < 0 || idx >= num_events ||
		    idx >= BPERF_CGROUP__MAX_EVENTS)
			continue;
		if (!evsel->supported || bperf_cgrp__is_pinned(evsel))
			continue;

		if (evsel->core.attr.exclude_guest) {
			sk->bss->event_cfg.excl_guest_mask[idx >> 6] |=
				1ULL << (idx & 63);
			nr_excl_guest++;
		} else {
			nr_incl_guest++;
		}
	}

	if (nr_excl_guest && nr_incl_guest) {
		sk->bss->event_cfg.has_mixed_excl_guest = 1;
		sk->bss->event_cfg.prefer_excl_guest =
			nr_excl_guest >= nr_incl_guest;
	}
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

	/*
	 * Use the kfunc-free legacy programs whenever num_events fits within
	 * BPERF_CGROUP__MAX_EVENTS_LEGACY so <= 128 events never require a
	 * kfunc probe or fallback reload on any kernel; only use bpf_iter_num
	 * programs for > 128 events (already probed by cmd_stat()).
	 */
	bperf_use_iter = num_events > BPERF_CGROUP__MAX_EVENTS_LEGACY;

	skel = bperf_cgroup_bpf__open();
	if (!skel) {
		pr_err("Failed to open cgroup skeleton\n");
		err = -1;
		goto out;
	}
	setup_rodata(skel, evlist);
	bperf_cgrp__select_progs(skel, bperf_use_iter);

	err = bperf_cgroup_bpf__load(skel);
	if (err) {
		pr_err("Failed to load cgroup skeleton\n");
		bperf_cgroup_bpf__destroy(skel);
		skel = NULL;
		goto out;
	}

	test_max_events_program_load();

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

	bperf_cgrp__init_excl_guest_cfg(skel, evlist, num_events);

	err = -1;
	cgrp_switch = evsel__new(&cgrp_switch_attr);
	if (evsel__open_per_cpu(cgrp_switch, evlist__core(evlist)->all_cpus, -1) < 0) {
		pr_err("Failed to open cgroup switches event\n");
		goto out;
	}

	perf_cpu_map__for_each_cpu(cpu, i, evlist__core(evlist)->all_cpus) {
		link = bpf_program__attach_perf_event(bperf_cgrp__on_switch_prog(skel),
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
	prog_fd = bpf_program__fd(bperf_cgrp__trigger_prog(skel));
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
	int prog_fd = bpf_program__fd(bperf_cgrp__trigger_prog(skel));
	int ret = 0;

	perf_cpu_map__for_each_cpu(cpu, idx, evlist__core(evlist)->all_cpus) {
		int err = bperf_trigger_reading(prog_fd, cpu.cpu);

		/* Ignore offline CPUs; flag real test_run failures for quiesce. */
		if (err && err != -ENXIO)
			ret = err;
	}

	return ret;
}

static int bperf_cgrp__enable(struct evsel *evsel)
{
	if (evsel->core.idx)
		return 0;

	bperf_cgrp__sync_counters(evsel->evlist);

	__atomic_store_n(&skel->bss->enabled, 1, __ATOMIC_RELEASE);
	return 0;
}

static int bperf_cgrp__disable(struct evsel *evsel)
{
	if (evsel->core.idx)
		return 0;

	bperf_cgrp__sync_counters(evsel->evlist);

	__atomic_store_n(&skel->bss->enabled, 0, __ATOMIC_RELEASE);
	return 0;
}

static void bperf_cgrp__sleep_us(long usec)
{
	struct timespec rem = {
		.tv_sec = usec / 1000000,
		.tv_nsec = (usec % 1000000) * 1000,
	};

	while (nanosleep(&rem, &rem) == -1 && errno == EINTR)
		;
}

static void bperf_cgrp__reread_backoff(int retry)
{
	if (retry == 0)
		sched_yield();
	else
		bperf_cgrp__sleep_us(20);
}

static void bperf_cgrp__store_counts(struct evsel *evsel, int cpu_map_idx,
				     const struct bperf_cgroup_val *val,
				     __u64 rt_enabled)
{
	struct perf_counts_values *counts = perf_counts(evsel->counts,
							cpu_map_idx, 0);
	__u64 run = val->running;
	__u64 ena;

	if (bperf_cgrp__is_pinned(evsel)) {
		ena = run;
	} else {
		if (val->ena_adj >= 0) {
			ena = rt_enabled + (__u64)val->ena_adj;
		} else {
			__u64 neg = (__u64)(-(val->ena_adj + 1)) + 1;

			ena = rt_enabled > neg ? rt_enabled - neg : 0;
		}
		if (run > ena)
			ena = run;
		if (evsel->prev_raw_counts) {
			__u64 prev_ena = perf_counts(evsel->prev_raw_counts,
						     cpu_map_idx, 0)->ena;

			if (ena < prev_ena)
				ena = prev_ena;
		}
	}

	counts->val = val->counter;
	counts->ena = ena;
	counts->run = run;
}

static bool bperf_cgrp__rt_consistent(const struct bperf_cgrp_runtime *rt_start,
				      const struct bperf_cgrp_runtime *rt_end,
				      int slot)
{
	return !(rt_start[slot].seq & 1) &&
	       rt_start[slot].seq == rt_end[slot].seq &&
	       rt_start[slot].enabled == rt_end[slot].enabled;
}

#define BPERF_CGRP_REREAD_MAX_RETRIES		8
#define BPERF_CGRP_SEQ_BATCH			16
#define BPERF_CGRP_PERCPU_REREAD_THRESHOLD	4
#define BPERF_CGRP_PERCPU_MIN_RATIO		16

static bool bperf_cgrp__has_bpf_f_cpu(int runtime_map_fd, int probe_cpu)
{
	static int supported = -1;

	if (supported < 0) {
		struct bperf_cgrp_runtime rt;
		__u64 flags = BPF_F_CPU | ((__u64)(__u32)probe_cpu << 32);
		__u32 key = 0;

		if (bpf_map_lookup_elem_flags(runtime_map_fd, &key, &rt,
					      flags) == 0)
			supported = 1;
		else
			supported = 0;
	}
	return supported == 1;
}

/*
 * Per-CPU dirty re-read using BPF_F_CPU (Linux 7.0+) when only a single CPU
 * (or a small fraction of a high-CPU host) is dirty, copying single-CPU
 * entries for those logical CPUs instead of all CPUs.
 */
static int bperf_cgrp__reread_dirty_percpu(int reading_map_fd,
					   int runtime_map_fd,
					   struct evsel *batch_first,
					   int batch_events, __u32 cgrp_idx,
					   int nr_possible,
					   const struct bperf_cgrp_runtime *rt_end,
					   const bool *dirty_cpus)
{
	int slot;

	for (slot = 0; slot < nr_possible; slot++) {
		struct perf_cpu cpu;
		__u64 flags;
		struct bperf_cgrp_runtime rt0 = rt_end[slot], rt1;
		struct evsel *ev = batch_first;
		int k;

		if (!dirty_cpus[slot])
			continue;

		cpu = perf_cpu_map__cpu(bperf_possible_cpus, slot);
		flags = BPF_F_CPU | ((__u64)(__u32)cpu.cpu << 32);

		for (k = 0; k < batch_events; k++) {
			__u32 idx = ev->core.idx;
			int cpu_map_idx = perf_cpu_map__idx(ev->core.cpus, cpu);
			bool ok = false;
			int retry;

			if (!ev->supported || cpu_map_idx < 0)
				goto next_ev;

			for (retry = 0; retry < BPERF_CGRP_REREAD_MAX_RETRIES;
			     retry++) {
				struct bperf_cgroup_val val;
				int err;

				if (rt0.seq & 1) {
					err = bpf_map_lookup_elem_flags(runtime_map_fd,
									&cgrp_idx,
									&rt0,
									flags);
					if (err)
						return err;
					if (rt0.seq & 1) {
						bperf_cgrp__reread_backoff(retry);
						continue;
					}
				}

				__atomic_thread_fence(__ATOMIC_ACQUIRE);
				err = bpf_map_lookup_elem_flags(reading_map_fd,
								&idx, &val,
								flags);
				if (err)
					return err;
				__atomic_thread_fence(__ATOMIC_ACQUIRE);
				err = bpf_map_lookup_elem_flags(runtime_map_fd,
								&cgrp_idx, &rt1,
								flags);
				if (err)
					return err;

				if (rt0.seq == rt1.seq &&
				    rt0.enabled == rt1.enabled) {
					bperf_cgrp__store_counts(ev,
								 cpu_map_idx,
								 &val,
								 rt1.enabled);
					ok = true;
					break;
				}
				rt0 = rt1;
			}

			if (!ok) {
				if (ev->prev_raw_counts)
					*perf_counts(ev->counts, cpu_map_idx, 0) =
						*perf_counts(ev->prev_raw_counts,
							     cpu_map_idx, 0);
				else
					return -EAGAIN;
			}
next_ev:
			if (k + 1 < batch_events)
				ev = evsel__next(ev);
		}
	}

	return 0;
}

/*
 * Re-read a batch of events on CPUs whose cgrp_runtime.seq changed during the
 * initial pass, refreshing odd-seq runtime snapshots before reading counts and
 * restoring prev_raw_counts on retry exhaustion so torn counts are never saved.
 */
static int bperf_cgrp__reread_dirty(int reading_map_fd, int runtime_map_fd,
				    struct evsel *batch_first, int batch_events,
				    __u32 cgrp_idx, int nr_possible,
				    int nr_dirty,
				    struct bperf_cgroup_val *values,
				    struct bperf_cgrp_runtime *rt_prev,
				    struct bperf_cgrp_runtime *rt_cur,
				    const bool *dirty_cpus, bool *pending)
{
	struct evsel *ev = batch_first;
	int k;

	if (nr_possible > 1 &&
	    (nr_dirty == 1 ||
	     (nr_dirty <= BPERF_CGRP_PERCPU_REREAD_THRESHOLD &&
	      nr_possible >= nr_dirty * BPERF_CGRP_PERCPU_MIN_RATIO)) &&
	    bperf_cgrp__has_bpf_f_cpu(runtime_map_fd,
				      perf_cpu_map__cpu(bperf_possible_cpus,
							0).cpu))
		return bperf_cgrp__reread_dirty_percpu(reading_map_fd,
						       runtime_map_fd,
						       batch_first,
						       batch_events, cgrp_idx,
						       nr_possible, rt_prev,
						       dirty_cpus);

	for (k = 0; k < batch_events; k++) {
		__u32 idx = ev->core.idx;
		unsigned int i;
		struct perf_cpu cpu;
		int remaining = 0, retry;

		if (ev->supported) {
			memset(pending, 0, nr_possible * sizeof(*pending));
			perf_cpu_map__for_each_cpu(cpu, i, ev->core.cpus) {
				int slot = bperf_cgrp__cpu_slot(cpu);

				if (slot >= 0 && dirty_cpus[slot]) {
					pending[slot] = true;
					remaining++;
				}
			}
		}

		for (retry = 0; retry < BPERF_CGRP_REREAD_MAX_RETRIES &&
		     remaining > 0; retry++) {
			struct bperf_cgrp_runtime *tmp;
			bool any_odd = false, any_even = false;
			int slot, err;

			for (slot = 0; slot < nr_possible; slot++) {
				if (pending[slot] && (rt_prev[slot].seq & 1)) {
					any_odd = true;
					break;
				}
			}

			if (any_odd) {
				err = bpf_map_lookup_elem(runtime_map_fd,
							  &cgrp_idx, rt_prev);
				if (err)
					return err;
				for (slot = 0; slot < nr_possible; slot++) {
					if (pending[slot] &&
					    !(rt_prev[slot].seq & 1)) {
						any_even = true;
						break;
					}
				}
				if (!any_even) {
					bperf_cgrp__reread_backoff(retry);
					continue;
				}
			}

			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			err = bpf_map_lookup_elem(reading_map_fd, &idx, values);
			if (err)
				return err;
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			err = bpf_map_lookup_elem(runtime_map_fd, &cgrp_idx,
						  rt_cur);
			if (err)
				return err;

			perf_cpu_map__for_each_cpu(cpu, i, ev->core.cpus) {
				slot = bperf_cgrp__cpu_slot(cpu);
				if (slot < 0 || !pending[slot])
					continue;
				if (!bperf_cgrp__rt_consistent(rt_prev, rt_cur,
							       slot))
					continue;

				bperf_cgrp__store_counts(ev, i, &values[slot],
							 rt_cur[slot].enabled);
				pending[slot] = false;
				remaining--;
			}

			tmp = rt_prev;
			rt_prev = rt_cur;
			rt_cur = tmp;
		}

		if (remaining > 0) {
			if (!ev->prev_raw_counts)
				return -EAGAIN;
			perf_cpu_map__for_each_cpu(cpu, i, ev->core.cpus) {
				int slot = bperf_cgrp__cpu_slot(cpu);

				if (slot < 0 || !pending[slot])
					continue;
				*perf_counts(ev->counts, i, 0) =
					*perf_counts(ev->prev_raw_counts, i, 0);
			}
		}

		if (k + 1 < batch_events)
			ev = evsel__next(ev);
	}

	return 0;
}

static int bperf_cgrp__read(struct evsel *evsel)
{
	struct evlist *evlist = evsel->evlist;
	int nr_possible;
	int num_events = evlist__nr_entries(evlist) / nr_cgroups;
	struct perf_counts_values *counts;
	struct bperf_cgroup_val *values = NULL;
	struct bperf_cgrp_runtime *rt_start = NULL, *rt_end = NULL;
	bool *dirty_cpus = NULL, *pending = NULL;
	struct evsel *batch_first = NULL;
	int batch_count = 0;
	bool live, reading_set = false;
	int reading_map_fd, runtime_map_fd, err = 0;

	if (evsel->core.idx)
		return 0;

	nr_possible = bperf_possible_cpus ?
		      perf_cpu_map__nr(bperf_possible_cpus) : 0;
	if (!bperf_possible_cpus || nr_possible <= 0)
		return -EINVAL;

	live = __atomic_load_n(&skel->bss->enabled, __ATOMIC_ACQUIRE) != 0;

	values = calloc(nr_possible, sizeof(*values));
	rt_start = calloc(nr_possible, sizeof(*rt_start));
	if (live) {
		rt_end = calloc(nr_possible, sizeof(*rt_end));
		dirty_cpus = calloc(nr_possible, sizeof(*dirty_cpus));
		pending = calloc(nr_possible, sizeof(*pending));
	}
	if (!values || !rt_start ||
	    (live && (!rt_end || !dirty_cpus || !pending))) {
		err = -ENOMEM;
		goto out;
	}

	/*
	 * In interval mode (perf stat -I), enabled remains non-zero during
	 * bperf_cgrp__read(). Signal on_cgrp_switch() to bracket cgroup
	 * updates with cgrp_runtime.seq atomics before syncing all CPUs;
	 * bperf_cgrp__sync_counters() runs trigger_read on every CPU once so
	 * any prior unlocked switch has completed without repeating per-CPU
	 * IPIs for every cgroup. Keep reading toggled only at read start/end so
	 * its cacheline stays shared across CPUs during interval reads. If
	 * BPF_PROG_TEST_RUN fails (e.g. CONFIG_NET=n), wait briefly for
	 * in-flight IRQ-disabled switches to complete before reading maps.
	 */
	if (live) {
		__atomic_store_n(&skel->bss->reading, 1, __ATOMIC_RELEASE);
		reading_set = true;
	}

	if (bperf_cgrp__sync_counters(evsel->evlist))
		bperf_cgrp__sleep_us(2000);

	reading_map_fd = bpf_map__fd(skel->maps.cgrp_readings);
	runtime_map_fd = bpf_map__fd(skel->maps.cgrp_runtime);

	evlist__for_each_entry(evlist, evsel) {
		__u32 idx = evsel->core.idx;
		__u32 cgrp_idx = idx / num_events;
		int ev_in_cgrp = idx % num_events;
		unsigned int i;
		struct perf_cpu cpu;

		if (ev_in_cgrp == 0) {
			batch_first = evsel;
			batch_count = 0;
			err = bpf_map_lookup_elem(runtime_map_fd, &cgrp_idx,
						  rt_start);
			if (err) {
				pr_err("bpf runtime lookup failed: cgrp_idx=%u, cgrp=%s\n",
				       cgrp_idx, evsel->cgrp->name);
				goto out;
			}
			if (live)
				__atomic_thread_fence(__ATOMIC_ACQUIRE);
		} else if (!batch_first) {
			batch_first = evsel;
		}

		err = bpf_map_lookup_elem(reading_map_fd, &idx, values);
		if (err) {
			pr_err("bpf map lookup failed: idx=%u, event=%s, cgrp=%s\n",
			       idx, evsel__name(evsel), evsel->cgrp->name);
			goto out;
		}

		perf_cpu_map__for_each_cpu(cpu, i, evsel->core.cpus) {
			int slot;

			if (!evsel->supported) {
				counts = perf_counts(evsel->counts, i, 0);
				counts->val = 0;
				counts->ena = 0;
				counts->run = 0;
				continue;
			}

			slot = bperf_cgrp__cpu_slot(cpu);
			if (slot < 0)
				continue;

			bperf_cgrp__store_counts(evsel, i, &values[slot],
						 rt_start[slot].enabled);
		}

		batch_count++;

		/*
		 * Verify runtime seq stayed even and unchanged across each
		 * batch of up to BPERF_CGRP_SEQ_BATCH events. In interval mode
		 * (perf stat -I), batching keeps the consistency window narrow
		 * for large event sets and limits dirty re-reads to only the
		 * affected batch.
		 */
		if (live && (batch_count == BPERF_CGRP_SEQ_BATCH ||
			     ev_in_cgrp + 1 == num_events)) {
			int nr_dirty = 0;
			int slot;

			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			err = bpf_map_lookup_elem(runtime_map_fd, &cgrp_idx,
						  rt_end);
			if (err) {
				pr_err("bpf runtime lookup failed: cgrp_idx=%u, cgrp=%s\n",
				       cgrp_idx, evsel->cgrp->name);
				goto out;
			}

			for (slot = 0; slot < nr_possible; slot++) {
				dirty_cpus[slot] = !bperf_cgrp__rt_consistent(rt_start,
									      rt_end,
									      slot);
				if (dirty_cpus[slot])
					nr_dirty++;
			}

			if (nr_dirty > 0) {
				err = bperf_cgrp__reread_dirty(reading_map_fd,
							       runtime_map_fd,
							       batch_first,
							       batch_count,
							       cgrp_idx,
							       nr_possible,
							       nr_dirty,
							       values, rt_end,
							       rt_start,
							       dirty_cpus,
							       pending);
				if (err)
					goto out;
				if (ev_in_cgrp + 1 < num_events) {
					err = bpf_map_lookup_elem(runtime_map_fd,
								  &cgrp_idx,
								  rt_start);
					if (err) {
						pr_err("bpf runtime lookup failed: cgrp_idx=%u, cgrp=%s\n",
						       cgrp_idx,
						       evsel->cgrp->name);
						goto out;
					}
					__atomic_thread_fence(__ATOMIC_ACQUIRE);
				}
			} else if (ev_in_cgrp + 1 < num_events) {
				struct bperf_cgrp_runtime *tmp = rt_start;

				rt_start = rt_end;
				rt_end = tmp;
				__atomic_thread_fence(__ATOMIC_ACQUIRE);
			}

			batch_first = NULL;
			batch_count = 0;
		}
	}

out:
	if (reading_set)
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
