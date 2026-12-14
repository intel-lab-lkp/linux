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

/* consolidated per-cpu timestamp, ancestor snapshot, and prev event values */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cpu_state));
	__uint(max_entries, 1);
} cpu_state SEC(".maps");

/*
 * Decoupled per-cgroup wall-clock enabled runtime and seqlock (per-cpu).
 * Updated once per monitored ancestor cgroup per switch, avoiding O(N)
 * enabled-time updates for multiplexed-out events while allowing userspace
 * interval reads (perf stat -I) to detect concurrent switch updates.
 */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cgrp_runtime));
	__uint(max_entries, 1);
} cgrp_runtime SEC(".maps");

/*
 * Aggregated (counter, running) values for each (cgroup, event) (per-cpu).
 * Read from user-space and paired with cgrp_runtime for multiplexing scaling.
 */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cgroup_val));
	__uint(max_entries, 1);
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
int reading;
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

static __always_inline __u32 get_cgroup_v2_idx(__u32 *cgrps, __u32 size)
{
	register __u32 i = 0;
	__u32 *elem;
	__u32 cnt;

	for (cnt = 0; i < BPERF_CGROUP__MAX_LEVELS; i++) {
		__u64 cgrp_id;

		barrier_var(i);
		cgrp_id = bpf_get_current_ancestor_cgroup_id(i);
		if (cgrp_id == 0)
			break;

		/* convert cgroup-id to a map index */
		elem = bpf_map_lookup_elem(&cgrp_idx, &cgrp_id);
		if (!elem)
			continue;

		cgrps[cnt++] = *elem;
		if (cnt == size)
			break;
	}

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
 */
static __noinline __u32 get_cgroup_ancestors(struct bperf_cgrp_ancestors *out)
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

			/*
			 * Use bpf_get_current_ancestor_cgroup_id() rather than
			 * BPF_CORE_READ() so cgroup v2 stays compatible with
			 * lockdown=confidentiality (which denies
			 * bpf_probe_read_kernel()). Re-check leaf_id before
			 * caching so concurrent task migration via
			 * css_set_move_task() cannot poison the entry.
			 */
			tmp.cnt = get_cgroup_v2_idx(tmp.idx,
						    BPERF_CGROUP__MAX_LEVELS);
			if (bpf_get_current_cgroup_id() == leaf_id)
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
		cgrp_cache_insert(set, leaf_id, &tmp);
		*out = tmp;
		return tmp.cnt;
	}
}

/*
 * Mark monitored ancestors' cgrp_runtime.seq odd before updating cgrp_readings
 * so live userspace interval reads (perf stat -I) detect concurrent switches.
 */
static __always_inline void
begin_cgrp_runtime(struct bperf_cpu_state *state, __u32 cgrp_cnt)
{
	__u32 c;

	for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
		__u32 cgrp;
		struct bperf_cgrp_runtime *rt;

		barrier_var(c);
		if (c >= cgrp_cnt)
			break;

		cgrp = state->anc.idx[c];
		rt = bpf_map_lookup_elem(&cgrp_runtime, &cgrp);
		if (rt) {
			/* Full barrier orders seq (odd) before reading updates */
			__u64 seq = __sync_fetch_and_add(&rt->seq, 1);

			barrier_var(seq);
		}
	}
}

/*
 * Accumulate enabled runtime once per monitored ancestor and (when seqlock is
 * active) advance cgrp_runtime.seq back to even to publish consistent totals.
 */
static __always_inline void
end_cgrp_runtime(struct bperf_cpu_state *state, __u32 cgrp_cnt,
		 __u64 d_ena, bool seqlock)
{
	__u32 c;

	if (!seqlock && !d_ena)
		return;

	for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
		__u32 cgrp;
		struct bperf_cgrp_runtime *rt;

		barrier_var(c);
		if (c >= cgrp_cnt)
			break;

		cgrp = state->anc.idx[c];
		rt = bpf_map_lookup_elem(&cgrp_runtime, &cgrp);
		if (rt) {
			if (d_ena)
				rt->enabled += d_ena;
			if (seqlock) {
				/* Full barrier orders updates before seq (even) */
				__u64 seq = __sync_fetch_and_add(&rt->seq, 1);

				barrier_var(seq);
			}
		}
	}
}

/*
 * Compute elapsed monotonic time since the previous call on this CPU.
 * Reserve 0 as the unseeded sentinel so the first call seeds prev_now only.
 */
static __always_inline __u64
bperf_cgroup_delta_ena(struct bperf_cpu_state *state)
{
	__u64 now = bpf_ktime_get_ns();
	__u64 prev_now = state->prev_now;

	if (!now)
		now = 1;
	state->prev_now = now;
	return (prev_now && now > prev_now) ? now - prev_now : 0;
}

static __always_inline void
process_event(struct bperf_cpu_state *state, __u32 cgrp_cnt,
	      __u32 base, __u32 idx, __u64 delta_ena)
{
	struct bpf_perf_event_value val;
	struct bperf_cgroup_val *prev_val;
	__u64 delta_cnt, delta_run;
	__u32 c;
	long err;

	if (idx >= BPERF_CGROUP__MAX_EVENTS)
		return;

	/* read from global perf_event array */
	err = bpf_perf_event_read_value(&events, base + idx, &val, sizeof(val));
	if (err)
		return;

	prev_val = &state->prev[idx];
	delta_cnt = val.counter - prev_val->counter;
	delta_run = val.running - prev_val->running;

	if (delta_run == 0 && delta_cnt == 0)
		return;

	if (cgrp_cnt) {
		/*
		 * For active never-multiplexed events (delta_run > 0 and
		 * running == enabled), use the shared delta_ena when available
		 * so run == ena stays exact despite microsecond loop-offset
		 * skew across separate reads.
		 */
		__u64 accum_run = (delta_ena && delta_run &&
				   val.running == val.enabled) ?
				  delta_ena : delta_run;

		for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
			__u32 key;
			struct bperf_cgroup_val *cgrp_val;

			barrier_var(c);
			if (c >= cgrp_cnt)
				break;

			key = state->anc.idx[c] * num_events + idx;
			cgrp_val = bpf_map_lookup_elem(&cgrp_readings, &key);
			if (cgrp_val) {
				cgrp_val->counter += delta_cnt;
				cgrp_val->running += accum_run;
			}
		}
	}

	prev_val->counter = val.counter;
	prev_val->running = val.running;
}

/*
 * Global BPF subprog wrapper kept out-of-line so the legacy 128-event bounded
 * loop stays within the BPF verifier instruction limit under clang and bpf-gcc.
 */
__noinline int bperf_process_event_legacy(__u64 base, __u64 idx,
					  __u64 delta_ena)
{
	struct bperf_cpu_state *state;
	__u32 zero = 0, cgrp_cnt;

	if (idx >= BPERF_CGROUP__MAX_EVENTS_LEGACY)
		return 0;

	state = bpf_map_lookup_elem(&cpu_state, &zero);
	if (!state)
		return 0;

	cgrp_cnt = state->anc.cnt;
	if (cgrp_cnt > BPERF_CGROUP__MAX_LEVELS)
		cgrp_cnt = BPERF_CGROUP__MAX_LEVELS;

	process_event(state, cgrp_cnt, (__u32)base, (__u32)idx, delta_ena);
	return 0;
}

static __always_inline int bperf_cgroup_count(void)
{
	__u32 zero = 0;
	__u32 cpu = bpf_get_smp_processor_id();
	__u32 base = cpu * num_events;
	struct bperf_cpu_state *state;
	__u32 cgrp_cnt = 0;
	__u64 delta_ena;
	bool seqlock;

	state = bpf_map_lookup_elem(&cpu_state, &zero);
	if (!state)
		return 0;

	if (enabled && state->prev_now) {
		cgrp_cnt = get_cgroup_ancestors(&state->anc);
		if (cgrp_cnt > BPERF_CGROUP__MAX_LEVELS)
			cgrp_cnt = BPERF_CGROUP__MAX_LEVELS;
	}

	delta_ena = bperf_cgroup_delta_ena(state);

	/* Snapshot once so begin/end seqlock increments always stay paired. */
	seqlock = cgrp_cnt && reading;
	barrier_var(seqlock);

	if (seqlock)
		begin_cgrp_runtime(state, cgrp_cnt);

	if (bpf_ksym_exists(bpf_iter_num_new)) {
		int i;

		bpf_for(i, 0, num_events) {
			if ((__u32)i >= BPERF_CGROUP__MAX_EVENTS)
				break;

			process_event(state, cgrp_cnt, base, (__u32)i,
				      delta_ena);
		}
	} else {
		__u32 idx;

		state->anc.cnt = cgrp_cnt;

		for (idx = 0; idx < BPERF_CGROUP__MAX_EVENTS_LEGACY; idx++) {
			barrier_var(idx);
			if (idx == num_events)
				break;

			bperf_process_event_legacy(base, idx, delta_ena);
		}
	}

	if (cgrp_cnt)
		end_cgrp_runtime(state, cgrp_cnt, delta_ena, seqlock);
	return 0;
}

// This will be attached to cgroup-switches event for each cpu
SEC("perf_event")
int BPF_PROG(on_cgrp_switch)
{
	return bperf_cgroup_count();
}

SEC("raw_tp/sched_switch")
int BPF_PROG(trigger_read)
{
	return bperf_cgroup_count();
}

char LICENSE[] SEC("license") = "Dual BSD/GPL";
