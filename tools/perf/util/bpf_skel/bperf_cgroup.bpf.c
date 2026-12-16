// SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause)
// Copyright (c) 2021 Facebook
// Copyright (c) 2021 Google
#include "vmlinux.h"
#include "bperf_cgroup.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>

#ifndef __aligned
#define __aligned(x) __attribute__((aligned(x)))
#endif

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
 * @delta_ena: Reference enabled-time delta for the current pass (may be
 *             populated mid-pass if @ref_idx self-heals).
 * @ref_idx:   Event index used as this CPU's reference enabled-time clock.
 * @seeded:    Non-zero once at least one valid event has seeded prev_readings
 *             on this CPU.
 * @ref_valid: Non-zero once @ref_idx holds a valid non-pinned reference event.
 * @ref_ok:         Non-zero if @ref_idx was readable in the current pass
 *                  (otherwise healed to the first readable non-pinned event).
 * @ref_excl_guest: exclude_guest flag of @ref_idx when mixed exclude_guest
 *                  events are present.
 * @anc:            Monitored ancestor cgroups for the current cgroup switch.
 */
struct bperf_cpu_state {
	__u64 delta_ena;
	__u32 ref_idx;
	__u8 seeded;
	__u8 ref_valid;
	__u8 ref_ok;
	__u8 ref_excl_guest;
	struct bperf_cgrp_ancestors anc;
};

/* per-cpu scratch state (single entry) */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cpu_state));
	__uint(max_entries, 1);
} cpu_state SEC(".maps");

/* per-cgroup enabled runtime and seqlock (updated O(depth) per switch) */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(__u32));
	__uint(value_size, sizeof(struct bperf_cgrp_runtime));
	__uint(max_entries, 1);
} cgrp_runtime SEC(".maps");

// aggregated event values for each cgroup (per-cpu)
// will be read from the user-space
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
/* Bitmask of pinned events and pinned group siblings (set before load). */
const volatile __u64 pinned_mask[BPERF_CGROUP__MASK_WORDS];

#ifdef bpf_for
const int has_bpf_iter_num SEC(".rodata") = 1;
#else
const int has_bpf_iter_num SEC(".rodata") = 0;
#endif

int enabled __aligned(64);
int perf_subsys_id = -1;
/*
 * Set to 1 while userspace reads cgroup maps in live interval mode (perf stat
 * -I) so on_cgrp_switch() brackets updates with cgrp_runtime.seq atomics.
 * Placed on its own cacheline away from enabled and event_cfg to avoid false
 * sharing and toggled only at read start/end so the line stays shared during
 * interval reads.
 */
int reading __aligned(64);

/*
 * Per-event exclude_guest configuration populated once after opening leader
 * perf_events (because evsel__open_per_cpu() can adjust attr.exclude_guest
 * per PMU) and before attaching on_cgrp_switch.
 */
struct {
	__u64 excl_guest_mask[BPERF_CGROUP__MASK_WORDS];
	__u8 has_mixed_excl_guest;
	__u8 prefer_excl_guest;
} event_cfg __aligned(64);

static __always_inline bool is_pinned_event(__u32 idx)
{
	__u32 word = idx >> 6;

	barrier_var(word);
	if (word >= BPERF_CGROUP__MASK_WORDS)
		return false;
	return (pinned_mask[word] & (1ULL << (idx & 63))) != 0;
}

static __always_inline __u8 is_excl_guest_event(__u32 idx)
{
	__u32 word = idx >> 6;

	barrier_var(word);
	if (word >= BPERF_CGROUP__MASK_WORDS)
		return 0;
	return (event_cfg.excl_guest_mask[word] & (1ULL << (idx & 63))) != 0;
}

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

/*
 * Open a per-cgroup seqlock write section before updating cgrp_readings when
 * userspace is actively reading during interval mode (reading != 0).
 */
static __always_inline void
begin_cgrp_runtime(struct bperf_cpu_state *state, __u32 cgrp_cnt)
{
	__u32 c;

	for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
		struct bperf_cgrp_runtime *rt;
		__u32 cgrp;

		barrier_var(c);
		if (c >= cgrp_cnt)
			break;

		cgrp = state->anc.idx[c];
		rt = bpf_map_lookup_elem(&cgrp_runtime, &cgrp);
		if (rt) {
			/* Full barrier orders seq (odd) before cgrp_readings */
			__u64 seq = __sync_fetch_and_add(&rt->seq, 1);

			barrier_var(seq);
		}
	}
}

/*
 * Accumulate enabled runtime once per monitored ancestor (O(depth)) and close
 * the seqlock write section if begin_cgrp_runtime() opened it.
 */
static __always_inline void
end_cgrp_runtime(struct bperf_cpu_state *state, __u32 cgrp_cnt,
		 __u64 d_ena, int do_seq)
{
	__u32 c;

	for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
		struct bperf_cgrp_runtime *rt;
		__u32 cgrp;

		barrier_var(c);
		if (c >= cgrp_cnt)
			break;

		cgrp = state->anc.idx[c];
		rt = bpf_map_lookup_elem(&cgrp_runtime, &cgrp);
		if (rt) {
			if (d_ena)
				rt->enabled += d_ena;
			if (do_seq) {
				/* Full barrier orders updates before seq (even) */
				__u64 seq = __sync_fetch_and_add(&rt->seq, 1);

				barrier_var(seq);
			}
		}
	}
}

static __always_inline void
process_event_val(struct bperf_cpu_state *state, __u32 cgrp_cnt,
		  __u32 idx, const struct bpf_perf_event_value *val)
{
	struct bpf_perf_event_value *prev_val;
	__u64 delta_cnt, delta_run;
	__u64 eff_delta_ena = 0;
	__s64 ena_adj = 0;
	bool pinned;
	__u32 key = idx;
	__u32 c;

	prev_val = bpf_map_lookup_elem(&prev_readings, &key);
	if (!prev_val)
		return;

	pinned = is_pinned_event(idx);

	if (cgrp_cnt == 0) {
		prev_val->counter = val->counter;
		prev_val->running = val->running;
		if (val->enabled > prev_val->enabled)
			prev_val->enabled = val->enabled;
		state->seeded = 1;
		if (!pinned) {
			__u8 ev_excl_guest = event_cfg.has_mixed_excl_guest ?
					     is_excl_guest_event(idx) : 0;

			if (!state->ref_valid ||
			    (event_cfg.has_mixed_excl_guest &&
			     state->ref_excl_guest != event_cfg.prefer_excl_guest &&
			     ev_excl_guest == event_cfg.prefer_excl_guest)) {
				state->ref_idx = idx;
				state->ref_excl_guest = ev_excl_guest;
				state->ref_valid = 1;
			}
		}
		return;
	}

	delta_cnt = val->counter - prev_val->counter;
	delta_run = val->running - prev_val->running;

	if (pinned) {
		/*
		 * Pinned events and their group siblings are never multiplexed
		 * (userspace sets ena = run), so skip cgrp_readings whenever
		 * counter and running are unchanged and never write ena_adj.
		 */
		if (delta_run == 0 && delta_cnt == 0)
			return;
	} else {
		__s64 delta_ena_ev = (__s64)(val->enabled - prev_val->enabled);
		__u8 ev_excl_guest = event_cfg.has_mixed_excl_guest ?
				     is_excl_guest_event(idx) : 0;
		bool diff_guest;
		__u64 delta_ena;

		if (!state->ref_ok) {
			state->ref_idx = idx;
			state->ref_excl_guest = ev_excl_guest;
			state->ref_valid = 1;
			state->ref_ok = 1;
			state->delta_ena = delta_ena_ev > 0 ?
					   (__u64)delta_ena_ev : 0;
		}
		delta_ena = state->delta_ena;
		diff_guest = event_cfg.has_mixed_excl_guest &&
			     ev_excl_guest != state->ref_excl_guest;

		if (delta_run == 0 && delta_cnt == 0) {
			if (!diff_guest) {
				/*
				 * Inactive events sharing ref_idx's
				 * exclude_guest clock domain skip cgrp_readings
				 * updates and inherit cgrp_runtime.enabled.
				 * Advance prev_val->enabled by delta_ena to
				 * track accounted enabled time without
				 * cumulative drift; if accounted time already
				 * reached val->enabled while delta_ena > 0
				 * (e.g., a coarse clock tick or loop-offset
				 * overshoot from a prior pass), continue once
				 * with eff_delta_ena = 0 to cancel delta_ena
				 * via ena_adj without decreasing cumulative
				 * enabled time.
				 */
				if (delta_ena_ev > 0 || !delta_ena) {
					prev_val->enabled += delta_ena;
					return;
				}
			} else if (delta_ena_ev == (__s64)delta_ena) {
				prev_val->enabled += delta_ena;
				return;
			}
		}

		/*
		 * Keep cumulative (cgrp_runtime.enabled + ena_adj) monotonic
		 * and >= running on every switch so perf stat -I interval
		 * deltas never underflow, advancing prev_val->enabled by the
		 * exact enabled time credited to this cgroup.
		 */
		eff_delta_ena = delta_ena_ev > 0 ? (__u64)delta_ena_ev : 0;
		if (eff_delta_ena < delta_run)
			eff_delta_ena = delta_run;
		ena_adj = (__s64)eff_delta_ena - (__s64)delta_ena;
	}

	for (c = 0; c < BPERF_CGROUP__MAX_LEVELS; c++) {
		struct bperf_cgroup_val *cgrp_val;

		barrier_var(c);
		if (c >= cgrp_cnt)
			break;

		key = state->anc.idx[c] * num_events + idx;
		cgrp_val = bpf_map_lookup_elem(&cgrp_readings, &key);
		if (cgrp_val) {
			cgrp_val->counter += delta_cnt;
			cgrp_val->running += delta_run;
			if (ena_adj)
				cgrp_val->ena_adj += ena_adj;
		}
	}

	prev_val->counter = val->counter;
	prev_val->running = val->running;
	if (pinned)
		prev_val->enabled = val->enabled;
	else
		prev_val->enabled += eff_delta_ena;
}

static __always_inline void
process_event(struct bperf_cpu_state *state, __u32 cgrp_cnt,
	      __u32 base, __u32 idx)
{
	struct bpf_perf_event_value val;
	long err;

	if (idx >= BPERF_CGROUP__MAX_EVENTS)
		return;

	/* read from global perf_event array */
	err = bpf_perf_event_read_value(&events, base + idx, &val, sizeof(val));
	if (err)
		return;

	process_event_val(state, cgrp_cnt, idx, &val);
}

/*
 * Global BPF subprog wrapper kept out-of-line so the legacy 128-event bounded
 * loop stays within the BPF verifier instruction limit under clang and bpf-gcc.
 */
__noinline int bperf_process_event_legacy(struct bperf_cpu_state *state,
					  __u64 base, __u64 idx)
{
	__u32 cgrp_cnt;

	if (!state || idx >= BPERF_CGROUP__MAX_EVENTS_LEGACY)
		return 0;

	cgrp_cnt = state->anc.cnt;
	if (cgrp_cnt > BPERF_CGROUP__MAX_LEVELS)
		cgrp_cnt = BPERF_CGROUP__MAX_LEVELS;

	process_event(state, cgrp_cnt, (__u32)base, (__u32)idx);
	return 0;
}

static __always_inline void
bperf_cgroup_loop_legacy(struct bperf_cpu_state *state, __u32 cgrp_cnt,
			 __u32 base, __u32 skip_idx)
{
	__u32 idx;

	state->anc.cnt = cgrp_cnt;

	for (idx = 0; idx < BPERF_CGROUP__MAX_EVENTS_LEGACY; idx++) {
		barrier_var(idx);
		if (idx == num_events)
			break;
		if (idx == skip_idx)
			continue;

		bperf_process_event_legacy(state, base, idx);
	}
}

#ifdef bpf_for
static __always_inline void
bperf_cgroup_loop_iter(struct bperf_cpu_state *state, __u32 cgrp_cnt,
		       __u32 base, __u32 skip_idx)
{
	struct bpf_iter_num it;
	int *p;

	bpf_iter_num_new(&it, 0, num_events);
	while ((p = bpf_iter_num_next(&it)) != NULL) {
		__u32 idx = *p;

		barrier_var(idx);
		if (idx >= BPERF_CGROUP__MAX_EVENTS)
			break;
		if (idx == skip_idx)
			continue;

		process_event(state, cgrp_cnt, base, idx);
	}
	bpf_iter_num_destroy(&it);
}
#endif

static __always_inline int bperf_cgroup_count(bool allow_insert, bool use_iter)
{
	__u32 zero = 0;
	__u32 cpu = bpf_get_smp_processor_id();
	__u32 base = cpu * num_events;
	struct bperf_cpu_state *state;
	struct bpf_perf_event_value ref_val;
	__u32 cgrp_cnt = 0;
	__u32 ref_idx = BPERF_CGROUP__MAX_EVENTS;
	int do_seq;
	bool have_ref = false;

	state = bpf_map_lookup_elem(&cpu_state, &zero);
	if (!state)
		return 0;

	if (enabled && state->seeded) {
		cgrp_cnt = get_cgroup_ancestors(&state->anc, allow_insert);
		if (cgrp_cnt > BPERF_CGROUP__MAX_LEVELS)
			cgrp_cnt = BPERF_CGROUP__MAX_LEVELS;
	}
	state->delta_ena = 0;
	state->ref_ok = 0;

	/*
	 * Read this CPU's non-pinned reference perf_event first to obtain the
	 * shared enabled-time delta in perf_clock() without an extra ktime
	 * call, automatically excluding CPU offline/hotplug gaps.
	 */
	if (state->seeded && state->ref_valid) {
		__u32 ridx = state->ref_idx;

		barrier_var(ridx);
		if (ridx < BPERF_CGROUP__MAX_EVENTS && ridx < num_events) {
			struct bpf_perf_event_value *prev_ref;

			prev_ref = bpf_map_lookup_elem(&prev_readings, &ridx);
			if (prev_ref &&
			    !bpf_perf_event_read_value(&events, base + ridx,
						       &ref_val,
						       sizeof(ref_val))) {
				__u64 prev_ena = prev_ref->enabled;

				state->delta_ena = ref_val.enabled > prev_ena ?
						   ref_val.enabled - prev_ena : 0;
				ref_idx = ridx;
				have_ref = true;
				state->ref_ok = 1;
			}
		}
	}

	/* Snapshot once so begin/end seqlock increments always stay paired. */
	do_seq = (cgrp_cnt && reading) ? 1 : 0;
	barrier_var(do_seq);

	if (do_seq)
		begin_cgrp_runtime(state, cgrp_cnt);

	if (have_ref)
		process_event_val(state, cgrp_cnt, ref_idx, &ref_val);

#ifdef bpf_for
	if (use_iter)
		bperf_cgroup_loop_iter(state, cgrp_cnt, base, ref_idx);
	else
		bperf_cgroup_loop_legacy(state, cgrp_cnt, base, ref_idx);
#else
	bperf_cgroup_loop_legacy(state, cgrp_cnt, base, ref_idx);
#endif

	if (cgrp_cnt && (state->delta_ena || do_seq))
		end_cgrp_runtime(state, cgrp_cnt, state->delta_ena, do_seq);
	return 0;
}

// This will be attached to cgroup-switches event for each cpu
SEC("perf_event")
int BPF_PROG(on_cgrp_switch)
{
#ifdef bpf_for
	return bperf_cgroup_count(true, true);
#else
	return 0;
#endif
}

SEC("raw_tp/sched_switch")
int BPF_PROG(trigger_read)
{
#ifdef bpf_for
	return bperf_cgroup_count(false, true);
#else
	return 0;
#endif
}

/*
 * Legacy kfunc-free entry points used on pre-6.4 kernels or when BPF JIT /
 * kfunc calls are unavailable (e.g. bpf_jit_enable=0, 32-bit ARM/MIPS).
 */
SEC("perf_event")
int BPF_PROG(on_cgrp_switch_legacy)
{
	return bperf_cgroup_count(true, false);
}

SEC("raw_tp/sched_switch")
int BPF_PROG(trigger_read_legacy)
{
	return bperf_cgroup_count(false, false);
}

char LICENSE[] SEC("license") = "Dual BSD/GPL";
