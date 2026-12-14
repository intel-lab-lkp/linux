/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/* Data structures shared between BPF and tools. */
#ifndef __BPERF_CGROUP_H
#define __BPERF_CGROUP_H

/*
 * These constants bound the per-CPU state map size and loop bounds in
 * bperf_cgroup.bpf.c. Kernels with open-coded BPF numeric iterators
 * (bpf_iter_num_new, Linux 6.4+) verify up to BPERF_CGROUP__MAX_EVENTS in
 * O(1) verifier states; older kernels fall back to a bounded loop capped at
 * BPERF_CGROUP__MAX_EVENTS_LEGACY.
 */

/* max cgroup hierarchy level: arbitrary */
#define BPERF_CGROUP__MAX_LEVELS        10
/* max events per cgroup when bpf_iter_num_new is available */
#define BPERF_CGROUP__MAX_EVENTS        1024
/* max events per cgroup on older kernels using the bounded loop fallback */
#define BPERF_CGROUP__MAX_EVENTS_LEGACY 128

/**
 * struct bperf_cgrp_ancestors - Cached monitored ancestor cgroups for a leaf.
 * @cnt: Number of valid entries in @idx (at most BPERF_CGROUP__MAX_LEVELS).
 * @idx: Monitored cgroup map indices from root toward the leaf cgroup.
 */
struct bperf_cgrp_ancestors {
	__u32 cnt;
	__u32 idx[BPERF_CGROUP__MAX_LEVELS];
};

/**
 * struct bperf_cgrp_cache_entry - One way of the per-CPU cgroup ancestor cache.
 * @leaf_id: Leaf cgroup ID matching @anc (0 means empty slot).
 * @anc:     Monitored ancestor cgroup indices for @leaf_id.
 */
struct bperf_cgrp_cache_entry {
	__u64 leaf_id;
	struct bperf_cgrp_ancestors anc;
};

/**
 * struct bperf_cgrp_cache_set - 2-way set in the per-CPU cgroup ancestor cache.
 * @way:    Two associative cache ways for this set.
 * @victim: Next way index (0 or 1) to replace on a cache miss (2-way LRU).
 * @pad:    Reserved alignment padding.
 */
struct bperf_cgrp_cache_set {
	struct bperf_cgrp_cache_entry way[2];
	__u32 victim;
	__u32 pad;
};

/**
 * struct bperf_cgrp_runtime - Per-cgroup wall-clock enabled runtime and seq.
 * @enabled: Cumulative time (ns) this cgroup was enabled on this CPU.
 * @seq:     Seqlock counter (odd while a cgroup switch is updating readings
 *           for this cgroup on this CPU, even once runtime + readings match).
 */
struct bperf_cgrp_runtime {
	__u64 enabled;
	__u64 seq;
};

/**
 * struct bperf_cgroup_val - Aggregated counter and running time for one event.
 * @counter: Cumulative event count.
 * @running: Cumulative time (ns) the event was actively scheduled on a PMU.
 */
struct bperf_cgroup_val {
	__u64 counter;
	__u64 running;
};

/**
 * struct bperf_cpu_state - Consolidated per-CPU state for bperf_cgroup.
 * @prev_now: Previous per-CPU monotonic timestamp (ns) used to compute each
 *            interval's delta_ena for cgrp_runtime, or 0 until this CPU's
 *            initial baseline snapshot has been seeded.
 * @anc: Per-CPU snapshot of the current cgroup's monitored ancestor indices.
 * @prev: Last observed (counter, running) snapshot per event index, used to
 *        compute per-interval deltas on each cgroup switch.
 */
struct bperf_cpu_state {
	__u64 prev_now;
	struct bperf_cgrp_ancestors anc;
	struct bperf_cgroup_val prev[BPERF_CGROUP__MAX_EVENTS];
};

#endif /* __BPERF_CGROUP_H */
