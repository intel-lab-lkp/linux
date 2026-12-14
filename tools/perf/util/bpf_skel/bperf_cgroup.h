/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/* Data structures shared between BPF and tools. */
#ifndef __BPERF_CGROUP_H
#define __BPERF_CGROUP_H

// These constants impact code size of bperf_cgroup.bpf.c that may result in BPF
// verifier issues. They are exposed to control the size and also to disable BPF
// counters when the number of user events is too large.

// max cgroup hierarchy level: arbitrary
#define BPERF_CGROUP__MAX_LEVELS  10
// max events per cgroup: arbitrary
#define BPERF_CGROUP__MAX_EVENTS  128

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

#endif /* __BPERF_CGROUP_H */
