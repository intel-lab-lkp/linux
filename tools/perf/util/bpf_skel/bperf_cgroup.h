/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/* Data structures shared between BPF and tools. */
#ifndef __BPERF_CGROUP_H
#define __BPERF_CGROUP_H

/*
 * These constants bound the loop bounds and per-event bitmaps in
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
/* 64-bit words needed for per-event bitmaps */
#define BPERF_CGROUP__MASK_WORDS        ((BPERF_CGROUP__MAX_EVENTS + 63) / 64)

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
 * struct bperf_cgroup_val - Per-cgroup per-event counter reading.
 * @counter: Accumulated event counter value for this (cgroup, event, cpu).
 * @running: Accumulated event running time in nanoseconds.
 * @ena_adj: Signed delta between this event's enabled time and the shared
 *           cgrp_runtime.enabled on active switches (and inactive switches when
 *           exclude_guest differs from the CPU's reference event), keeping
 *           per-event enabled time exact without touching matching inactive
 *           events in cgrp_readings.
 */
struct bperf_cgroup_val {
	__u64 counter;
	__u64 running;
	__s64 ena_adj;
};

/**
 * struct bperf_cgrp_runtime - Per-cgroup enabled runtime and reader seqlock.
 * @enabled: Accumulated cgroup enabled time in nanoseconds on this CPU.
 * @seq:     Seqlock counter (odd while a switch is updating this cgroup's
 *           events during a live interval read; even when quiescent).
 */
struct bperf_cgrp_runtime {
	__u64 enabled;
	__u64 seq;
};

#endif /* __BPERF_CGROUP_H */
