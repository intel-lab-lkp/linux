// SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause)
// Copyright (c) 2021 Facebook
// Copyright (c) 2021 Google
#include "vmlinux.h"
#include "bperf_cgroup.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>

// NOTE: many of map and global data will be modified before loading
//       from the userspace (perf tool) using the skeleton helpers.

/*
 * Single set of global perf events to measure, laid out contiguously per CPU
 * at [cpu * num_events, (cpu + 1) * num_events).
 */
struct {
	__uint(type, BPF_MAP_TYPE_PERF_EVENT_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(int));
	__uint(max_entries, 1);
} events SEC(".maps");

// from cgroup id to event index
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(key_size, sizeof(__u64));
	__uint(value_size, sizeof(__u32));
	__uint(max_entries, 1);
} cgrp_idx SEC(".maps");

/* per-cpu 2-way set-associative cache from leaf cgroup id to ancestors */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cgrp_cache_set));
	__uint(max_entries, 1);
} cgrp_ancestors SEC(".maps");

// per-cpu event snapshots to calculate delta
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bpf_perf_event_value));
	__uint(max_entries, 1);
} prev_readings SEC(".maps");

/**
 * struct bperf_cpu_state - Per-CPU scratch state for cgroup switches.
 * @anc: Monitored ancestor cgroups for the current cgroup switch.
 */
struct bperf_cpu_state {
	struct bperf_cgrp_ancestors anc;
};

/* per-cpu scratch state (single entry) */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cpu_state));
	__uint(max_entries, 1);
} cpu_state SEC(".maps");

// aggregated event values for each cgroup (per-cpu)
// will be read from the user-space
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bpf_perf_event_value));
} cgrp_readings SEC(".maps");

/* new kernel cgroup definition */
struct cgroup___new {
	int level;
	struct cgroup *ancestors[];
} __attribute__((preserve_access_index));

/* old kernel cgroup definition */
struct cgroup___old {
	int level;
	u64 ancestor_ids[];
} __attribute__((preserve_access_index));

const volatile __u32 num_events = 1;
const volatile __u32 cgrp_cache_mask;
const volatile int use_cgroup_v2 = 0;

int enabled = 0;
int perf_subsys_id = -1;

/* Keep out-of-line so compilers do not hoist CO-RE relocations out of loops. */
static __noinline __u64 get_cgroup_v1_ancestor_id(struct cgroup *cgrp, int level)
{
	/* recast pointer to capture new type for compiler */
	struct cgroup___new *cgrp_new = (void *)cgrp;

	if (bpf_core_field_exists(cgrp_new->ancestors)) {
		return BPF_CORE_READ(cgrp_new, ancestors[level], kn, id);
	} else {
		/* recast pointer to capture old type for compiler */
		struct cgroup___old *cgrp_old = (void *)cgrp;

		return BPF_CORE_READ(cgrp_old, ancestor_ids[level]);
	}
}

static __always_inline __u32 get_cgroup_v1_idx(struct cgroup *cgrp, int level,
					       __u32 *cgrps, __u32 size)
{
	register __u32 i = 0;
	__u32 *elem;
	__u32 cnt;

	for (cnt = 0; i < BPERF_CGROUP__MAX_LEVELS; i++) {
		__u64 cgrp_id;

		barrier_var(i);
		if ((int)i > level)
			break;

		/* convert cgroup-id to a map index */
		cgrp_id = get_cgroup_v1_ancestor_id(cgrp, i);
		elem = bpf_map_lookup_elem(&cgrp_idx, &cgrp_id);
		if (!elem)
			continue;

		cgrps[cnt++] = *elem;
		if (cnt == size)
			break;
	}

	return cnt;
}

static __always_inline __u32 get_cgroup_v2_idx(__u32 *cgrps, __u32 size,
					       __u64 leaf_id, bool *consistent)
{
	register __u32 i = 0;
	__u64 mismatch = 0;
	__u32 *elem;
	__u32 cnt;

	for (cnt = 0; i < BPERF_CGROUP__MAX_LEVELS; i++) {
		__u64 cgrp_id;

		barrier_var(i);
		cgrp_id = bpf_get_current_ancestor_cgroup_id(i);
		mismatch |= bpf_get_current_cgroup_id() ^ leaf_id;
		if (cgrp_id == 0) {
			/* Reached end without matching leaf_id: task migrated. */
			mismatch |= 1;
			break;
		}

		/* convert cgroup-id to a map index */
		elem = bpf_map_lookup_elem(&cgrp_idx, &cgrp_id);
		if (elem) {
			cgrps[cnt++] = *elem;
			if (cnt == size)
				break;
		}

		if (cgrp_id == leaf_id)
			break;
	}

	*consistent = (mismatch == 0);
	return cnt;
}

/* Map leaf cgroup ID to a per-CPU 2-way cache set via 64-bit Fibonacci hash. */
static __always_inline struct bperf_cgrp_cache_set *
lookup_cgrp_cache_set(__u64 leaf_id)
{
	__u32 slot = (__u32)((leaf_id * 0x9e3779b97f4a7c15ULL) >> 32) &
		     cgrp_cache_mask;

	return bpf_map_lookup_elem(&cgrp_ancestors, &slot);
}

static __always_inline bool
cgrp_cache_lookup(struct bperf_cgrp_cache_set *set, __u64 leaf_id,
		  struct bperf_cgrp_ancestors *out, __u32 *cnt_out)
{
	__u32 cnt;

	if (!set)
		return false;

	if (set->way[0].leaf_id == leaf_id) {
		*out = set->way[0].anc;
		set->victim = 1;
	} else if (set->way[1].leaf_id == leaf_id) {
		*out = set->way[1].anc;
		set->victim = 0;
	} else {
		return false;
	}

	cnt = out->cnt;
	*cnt_out = cnt > BPERF_CGROUP__MAX_LEVELS ?
		   BPERF_CGROUP__MAX_LEVELS : cnt;
	return true;
}

static __always_inline void
cgrp_cache_insert(struct bperf_cgrp_cache_set *set, __u64 leaf_id,
		  const struct bperf_cgrp_ancestors *anc)
{
	struct bperf_cgrp_cache_entry *entry;

	if (!set)
		return;

	if (set->victim & 1) {
		entry = &set->way[1];
		set->victim = 0;
	} else {
		entry = &set->way[0];
		set->victim = 1;
	}
	entry->leaf_id = leaf_id;
	entry->anc = *anc;
}

/*
 * Return monitored ancestor cgroup indices for the current task's leaf cgroup.
 * Safe without locking because on_cgrp_switch (IRQs disabled) and trigger_read
 * (preempt disabled / hardirq IPI) never nest on the same CPU.
 *
 * Only on_cgrp_switch (allow_insert == true) inserts into cgrp_ancestors on
 * misses: it runs with IRQs disabled, which blocks perf_cgroup_attach()'s
 * synchronous IPI under cgroup_mutex so a concurrent task migration cannot
 * complete A->B and start B->A (ABA) during the walk. trigger_read runs with
 * IRQs enabled on the local CPU and only reads cached entries.
 */
static __noinline __u32 get_cgroup_ancestors(struct bperf_cgrp_ancestors *out,
					     bool allow_insert)
{
	struct bperf_cgrp_cache_set *set;
	struct task_struct *p;
	struct cgroup *cgrp;
	__u64 leaf_id;
	int level;
	__u32 cnt;

	if (use_cgroup_v2) {
		leaf_id = bpf_get_current_cgroup_id();
		if (leaf_id == 0)
			return 0;

		set = lookup_cgrp_cache_set(leaf_id);
		if (cgrp_cache_lookup(set, leaf_id, out, &cnt))
			return cnt;

		{
			struct bperf_cgrp_ancestors tmp = {};
			bool consistent;

			/*
			 * Use bpf_get_current_ancestor_cgroup_id() rather than
			 * BPF_CORE_READ() so cgroup v2 stays compatible with
			 * lockdown=confidentiality (which denies
			 * bpf_probe_read_kernel()). Check leaf_id at each
			 * level and only cache from IRQ-disabled
			 * on_cgrp_switch() so concurrent migration cannot
			 * poison the entry.
			 */
			tmp.cnt = get_cgroup_v2_idx(tmp.idx,
						    BPERF_CGROUP__MAX_LEVELS,
						    leaf_id, &consistent);
			if (allow_insert && consistent)
				cgrp_cache_insert(set, leaf_id, &tmp);
			*out = tmp;
			return tmp.cnt;
		}
	}

	p = (void *)bpf_get_current_task();
	if (perf_subsys_id == -1) {
#if __has_builtin(__builtin_preserve_enum_value)
		perf_subsys_id = bpf_core_enum_value(enum cgroup_subsys_id,
						     perf_event_cgrp_id);
#else
		perf_subsys_id = perf_event_cgrp_id;
#endif
	}
	cgrp = BPF_CORE_READ(p, cgroups, subsys[perf_subsys_id], cgroup);
	if (!cgrp)
		return 0;

	level = BPF_CORE_READ(cgrp, level);
	if (level < 0)
		return 0;

	leaf_id = get_cgroup_v1_ancestor_id(cgrp, level);
	if (leaf_id == 0)
		return 0;

	set = lookup_cgrp_cache_set(leaf_id);
	if (cgrp_cache_lookup(set, leaf_id, out, &cnt))
		return cnt;

	{
		struct bperf_cgrp_ancestors tmp = {};

		tmp.cnt = get_cgroup_v1_idx(cgrp, level, tmp.idx,
					    BPERF_CGROUP__MAX_LEVELS);
		if (allow_insert)
			cgrp_cache_insert(set, leaf_id, &tmp);
		*out = tmp;
		return tmp.cnt;
	}
}

static __always_inline void
process_event(struct bperf_cpu_state *state, __u32 cgrp_cnt,
	      __u32 base, __u32 idx)
{
	struct bpf_perf_event_value val, delta, *prev_val, *cgrp_val;
	__u32 c, key, cgrp;
	long err;

	if (idx >= BPERF_CGROUP__MAX_EVENTS)
		return;

	/* this is per-cpu array for diff */
	key = idx;
	prev_val = bpf_map_lookup_elem(&prev_readings, &key);
	if (!prev_val)
		return;

	/* read from global perf_event array */
	err = bpf_perf_event_read_value(&events, base + idx, &val, sizeof(val));
	if (err)
		return;

	if (cgrp_cnt) {
		delta.counter = val.counter - prev_val->counter;
		delta.enabled = val.enabled - prev_val->enabled;
		delta.running = val.running - prev_val->running;

		for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
			barrier_var(c);
			if (c >= cgrp_cnt)
				break;

			cgrp = state->anc.idx[c];

			/* aggregate the result by cgroup */
			key = cgrp * num_events + idx;
			cgrp_val = bpf_map_lookup_elem(&cgrp_readings, &key);
			if (cgrp_val) {
				cgrp_val->counter += delta.counter;
				cgrp_val->enabled += delta.enabled;
				cgrp_val->running += delta.running;
			}
		}
	}

	*prev_val = val;
}

/*
 * Global BPF subprog wrapper kept out-of-line so the legacy 128-event bounded
 * loop stays within the BPF verifier instruction limit under clang and bpf-gcc.
 */
__noinline int bperf_process_event_legacy(struct bperf_cpu_state *state,
					  __u64 base, __u64 idx)
{
	__u32 cgrp_cnt;

	if (!state || idx >= BPERF_CGROUP__MAX_EVENTS)
		return 0;

	cgrp_cnt = state->anc.cnt;
	if (cgrp_cnt > BPERF_CGROUP__MAX_LEVELS)
		cgrp_cnt = BPERF_CGROUP__MAX_LEVELS;

	process_event(state, cgrp_cnt, (__u32)base, (__u32)idx);
	return 0;
}

static __always_inline int bperf_cgroup_count(bool allow_insert)
{
	register __u32 idx = 0;  /* to have it in a register to pass BPF verifier */
	__u32 zero = 0;
	__u32 cpu = bpf_get_smp_processor_id();
	__u32 base = cpu * num_events;
	struct bperf_cpu_state *state;
	__u32 cgrp_cnt = 0;

	state = bpf_map_lookup_elem(&cpu_state, &zero);
	if (!state)
		return 0;

	if (enabled) {
		cgrp_cnt = get_cgroup_ancestors(&state->anc, allow_insert);
		if (cgrp_cnt > BPERF_CGROUP__MAX_LEVELS)
			cgrp_cnt = BPERF_CGROUP__MAX_LEVELS;
	}
	state->anc.cnt = cgrp_cnt;

	for ( ; idx < BPERF_CGROUP__MAX_EVENTS; idx++) {
		barrier_var(idx);
		if (idx == num_events)
			break;

		bperf_process_event_legacy(state, base, idx);
	}
	return 0;
}

// This will be attached to cgroup-switches event for each cpu
SEC("perf_event")
int BPF_PROG(on_cgrp_switch)
{
	return bperf_cgroup_count(true);
}

SEC("raw_tp/sched_switch")
int BPF_PROG(trigger_read)
{
	return bperf_cgroup_count(false);
}

char LICENSE[] SEC("license") = "Dual BSD/GPL";
