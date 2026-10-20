// SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause)
// Copyright (c) 2023 Google
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>

#include "lock_data.h"
#include "sample-filter.h"

/*
 * Key for the `held_locks` BPF hash map tracking currently held kernel locks.
 *
 * - `addr_or_id`:
 *     - PBF_LOCK_ADDR:  kernel virtual address of the lock instance
 *     - PBF_LOCK_CLASS: `enum lock_class_sym` (LOCK_CLASS_RQLOCK / LOCK_CLASS_ZONE_LOCK)
 *     - PBF_LOCK_SLAB:  kernel `struct kmem_cache *` address
 *     - PBF_LOCK_TYPE:  `LCB_F_*` lock type flags
 * - `owner_id`:
 *     - For sleeping locks: kernel task TID (`(__u32)bpf_get_current_pid_tgid()`),
 *       since the holder may sleep and migrate across CPUs while holding the lock.
 *     - For spinning locks (`LCB_F_SPIN` without `LCB_F_MUTEX`) or idle tasks
 *       (`pid == 0`): `0x80000000U | bpf_get_smp_processor_id()`, since preemption
 *       is disabled on the holding CPU and spinlocks such as `rq_lock` may be
 *       acquired by one task and released by the next task across `context_switch()`.
 * - `kind`: `enum perf_bpf_lock_target_kind`.
 */
struct held_lock_key {
	__u64 addr_or_id;
	__u32 owner_id;
	__u32 kind;
};

/*
 * Value for `held_locks` entries.
 * `read_count` and `write_count` separately track shared/read (`LCB_F_READ`)
 * and exclusive/write acquisitions (including nested class/slab/type
 * acquisitions by the same owner). `flags` stores the `LCB_F_*` type flags of
 * the lock so release tracepoints that do not carry flags (such as
 * `lock:contended_release`) can decrement matching class/slab/type entries.
 */
struct held_lock_val {
	__u32 read_count;
	__u32 write_count;
	__u32 flags;
	__u32 pad;
};

/* BPF map that will be filled by user space */
struct filters {
	__uint(type, BPF_MAP_TYPE_HASH);
	__type(key, int);
	__type(value, struct perf_bpf_filter_entry[MAX_FILTERS]);
	__uint(max_entries, 1);
} filters SEC(".maps");

/*
 * An evsel has multiple instances for each CPU or task but we need a single
 * id to be used as a key for the idx_hash.  This hashmap would translate the
 * instance's ID to a representative ID.
 */
struct event_hash {
	__uint(type, BPF_MAP_TYPE_HASH);
	__type(key, __u64);
	__type(value, __u64);
	__uint(max_entries, 1);
} event_hash SEC(".maps");

/* tgid/evtid to filter index */
struct idx_hash {
	__uint(type, BPF_MAP_TYPE_HASH);
	__type(key, struct idx_hash_key);
	__type(value, int);
	__uint(max_entries, 1);
} idx_hash SEC(".maps");

/* tgid to filter index */
struct lost_count {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, int);
	__type(value, int);
	__uint(max_entries, 1);
} dropped SEC(".maps");

/*
 * Currently held kernel locks tracked by fentry/fexit hooks.
 * Uses BPF_MAP_TYPE_LRU_HASH so that if a counting semaphore (down/up) or
 * non-owner rwsem is acquired in one task and released in another task or
 * interrupt handler (cross-context signaling), any orphaned entry is
 * automatically evicted rather than exhausting the map.
 */
struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__type(key, struct held_lock_key);
	__type(value, struct held_lock_val);
	__uint(max_entries, 1);
} held_locks SEC(".maps");

/* Target lock addresses for PBF_LOCK_ADDR filters. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__type(key, __u64);
	__type(value, __u8);
	__uint(max_entries, 1);
} lock_addr_filter SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(key_size, sizeof(__u64));
	__uint(value_size, sizeof(__u32));
	__uint(max_entries, 1);
} lock_syms SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(key_size, sizeof(__u64));
	__uint(value_size, sizeof(__u8));
	__uint(max_entries, 1);
} slab_filter SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(key_size, sizeof(__u64));
	__uint(value_size, sizeof(struct slab_cache_data));
	__uint(max_entries, 1);
} slab_caches SEC(".maps");

volatile const int use_idx_hash;

const volatile __u64 contig_page_data_addr;
const volatile __u64 node_data_addr;
const volatile __u64 rcu_state_addr;
const volatile int nr_nodes;
const volatile int sizeof_zone;

__u32 slab_cache_id;

/* Control flags set by userspace when lock_held(...) filters are active. */
int lock_enabled;
int has_lock_addr;
int has_lock_slab;
int has_lock_class;
int has_lock_type;
int has_mmap_lock;
int has_siglock;
int has_rcu_lock;
int track_rwsem_read;
__u8 lock_type_filter[LCB_F_TYPE_MAX];

void *bpf_cast_to_kern_ctx(void *) __ksym;

/*
 * Direct lock owner inspection helper using `get_lock_owner()` from `lock_data.h`.
 *
 * For locks that maintain a task_struct pointer in their `owner` field
 * (`struct mutex`, write-locked `struct rw_semaphore`, and `struct rt_mutex`),
 * `perf_sample_filter` can inspect the lock structure directly in kernel memory
 * and compare the owner against `current` (`bpf_get_current_task()`).
 *
 * Note that for reader-locked `rw_semaphore`s, `__up_read()` does not clear
 * `sem->owner` when `CONFIG_DEBUG_RWSEMS` is disabled, so reader locks and
 * spinlocks are checked via the `held_locks` BPF map instead.
 */
static __always_inline bool is_rwsem_writer_owner(__u64 lock_addr, __u64 curr)
{
	struct rw_semaphore___new *rwsem = (void *)lock_addr;

	if (bpf_core_field_exists(rwsem->count.counter) &&
	    !(BPF_CORE_READ(rwsem, count.counter) & 1UL))
		return false;
	if (bpf_core_field_exists(rwsem->owner.counter) &&
	    (BPF_CORE_READ(rwsem, owner.counter) & 1UL))
		return false;

	return (__u64)get_lock_owner(lock_addr, LCB_F_WRITE) == curr;
}

static __always_inline bool is_direct_lock_owner(__u64 lock_addr, __u64 curr, __u32 part)
{
	if (!curr)
		return false;

	if ((part & PBF_LOCK_DIRECT_MUTEX) &&
	    (__u64)get_lock_owner(lock_addr, LCB_F_MUTEX) == curr)
		return true;
	if ((part & PBF_LOCK_DIRECT_RWSEM) &&
	    is_rwsem_writer_owner(lock_addr, curr))
		return true;
	if ((part & PBF_LOCK_DIRECT_RTMUTEX) &&
	    (__u64)get_lock_owner(lock_addr, LCB_F_RT) == curr)
		return true;
	return false;
}

static __always_inline bool match_held_val(struct held_lock_val *val, __u32 mode)
{
	if (!val)
		return false;
	if ((mode & PBF_LOCK_MODE_READ) && val->read_count > 0)
		return true;
	if ((mode & PBF_LOCK_MODE_WRITE) && val->write_count > 0)
		return true;
	return false;
}

static __always_inline __u64 is_lock_in_map(__u64 addr_or_id, __u32 kind,
					    __u32 mode, __u32 pid, __u32 cpu_id)
{
	struct held_lock_key key = {
		.addr_or_id = addr_or_id,
		.owner_id = pid,
		.kind = kind,
	};
	struct held_lock_val *val;

	if (pid) {
		val = bpf_map_lookup_elem(&held_locks, &key);
		if (match_held_val(val, mode))
			return 1;
	}

	key.owner_id = cpu_id;
	val = bpf_map_lookup_elem(&held_locks, &key);
	if (match_held_val(val, mode))
		return 1;

	return 0;
}

static __always_inline __u64 is_lock_type_in_map(__u64 target, __u32 mode,
						 __u32 pid, __u32 cpu_id)
{
	__u32 flag1 = target & 0xff;
	__u32 flag2 = (target >> 8) & 0xff;

	if (is_lock_in_map(flag1, PBF_LOCK_TYPE, mode, pid, cpu_id))
		return 1;
	if (flag2 != 0xff && is_lock_in_map(flag2, PBF_LOCK_TYPE, mode, pid, cpu_id))
		return 1;
	return 0;
}

static __always_inline bool is_lock_held(struct perf_bpf_filter_entry *entry)
{
	__u64 curr = bpf_get_current_task();
	__u32 pid = (__u32)bpf_get_current_pid_tgid();
	__u32 cpu_id = 0x80000000U | bpf_get_smp_processor_id();
	__u32 kind = entry->part & PBF_LOCK_KIND_MASK;
	__u32 mode = entry->part & PBF_LOCK_MODE_MASK;
	__u64 lock_addr;

	if (!mode)
		mode = PBF_LOCK_MODE_ANY;

	switch (kind) {
	case PBF_LOCK_ADDR:
		lock_addr = entry->value;
		if ((mode & PBF_LOCK_MODE_WRITE) &&
		    is_direct_lock_owner(lock_addr, curr, entry->part))
			return true;
		return is_lock_in_map(lock_addr, PBF_LOCK_ADDR, mode, pid, cpu_id) != 0;

	case PBF_LOCK_MMAP:
		lock_addr = get_current_mmap_lock(curr);
		if (!lock_addr)
			return false;
		if ((mode & PBF_LOCK_MODE_WRITE) &&
		    is_rwsem_writer_owner(lock_addr, curr))
			return true;
		return is_lock_in_map(lock_addr, PBF_LOCK_ADDR, mode, pid, cpu_id) != 0;

	case PBF_LOCK_SIGHAND:
		lock_addr = get_current_siglock(curr);
		if (!lock_addr)
			return false;
		return is_lock_in_map(lock_addr, PBF_LOCK_ADDR, mode, pid, cpu_id) != 0;

	case PBF_LOCK_CLASS:
		return is_lock_in_map(entry->value, PBF_LOCK_CLASS, mode, pid, cpu_id) != 0;

	case PBF_LOCK_SLAB:
		return is_lock_in_map(entry->value, PBF_LOCK_SLAB, mode, pid, cpu_id) != 0;

	case PBF_LOCK_TYPE:
		return is_lock_type_in_map(entry->value, mode, pid, cpu_id) != 0;

	case PBF_LOCK_RCU:
		if ((mode & PBF_LOCK_MODE_READ) &&
		    is_rcu_lock_held(curr, (int)entry->value))
			return true;
		if ((mode & PBF_LOCK_MODE_WRITE) && rcu_state_addr &&
		    is_lock_in_map(rcu_state_addr, PBF_LOCK_ADDR, PBF_LOCK_MODE_WRITE, pid, cpu_id))
			return true;
		return false;

	case PBF_LOCK_RCU_TRACE:
		if ((mode & PBF_LOCK_MODE_READ) &&
		    is_rcu_trace_lock_held(curr, (int)entry->value))
			return true;
		return false;

	default:
		return false;
	}
}

static __always_inline __u64 check_lock_held(struct perf_bpf_filter_entry *entry)
{
	/*
	 * Pinned filters (use_idx_hash != 0) share a world-writable filters
	 * map and do not support lock_held(). Reject evaluation when pinned
	 * or when lock_enabled is not set so unprivileged users cannot probe
	 * arbitrary kernel addresses via entry->value.
	 */
	if (use_idx_hash || !lock_enabled)
		return entry->op == PBF_OP_EQ ? ~entry->value : entry->value;

	return is_lock_held(entry) ? entry->value : ~entry->value;
}

/* new kernel perf_sample_data definition */
struct perf_sample_data___new {
	__u64 sample_flags;
} __attribute__((preserve_access_index));

/* new kernel perf_mem_data_src definition */
union perf_mem_data_src___new {
	__u64 val;
	struct {
		__u64   mem_op:5,	/* type of opcode */
			mem_lvl:14,	/* memory hierarchy level */
			mem_snoop:5,	/* snoop mode */
			mem_lock:2,	/* lock instr */
			mem_dtlb:7,	/* tlb access */
			mem_lvl_num:4,	/* memory hierarchy level number */
			mem_remote:1,   /* remote */
			mem_snoopx:2,	/* snoop mode, ext */
			mem_blk:3,	/* access blocked */
			mem_hops:3,	/* hop level */
			mem_rsvd:18;
	};
};

/* helper function to return the given perf sample data */
static inline __u64 perf_get_sample(struct bpf_perf_event_data_kern *kctx,
				    struct perf_bpf_filter_entry *entry)
{
	struct perf_sample_data___new *data = (void *)kctx->data;

	if (!bpf_core_field_exists(data->sample_flags))
		return 0;

#define BUILD_CHECK_SAMPLE(x)					\
	_Static_assert((1 << (PBF_TERM_##x - PBF_TERM_SAMPLE_START)) == PERF_SAMPLE_##x, \
		"Mismatched PBF term to sample bit " #x)
	BUILD_CHECK_SAMPLE(IP);
	BUILD_CHECK_SAMPLE(TID);
	BUILD_CHECK_SAMPLE(TIME);
	BUILD_CHECK_SAMPLE(ADDR);
	BUILD_CHECK_SAMPLE(ID);
	BUILD_CHECK_SAMPLE(CPU);
	BUILD_CHECK_SAMPLE(PERIOD);
	BUILD_CHECK_SAMPLE(WEIGHT);
	BUILD_CHECK_SAMPLE(DATA_SRC);
	BUILD_CHECK_SAMPLE(TRANSACTION);
	BUILD_CHECK_SAMPLE(PHYS_ADDR);
	BUILD_CHECK_SAMPLE(CGROUP);
	BUILD_CHECK_SAMPLE(DATA_PAGE_SIZE);
	BUILD_CHECK_SAMPLE(CODE_PAGE_SIZE);
	BUILD_CHECK_SAMPLE(WEIGHT_STRUCT);
#undef BUILD_CHECK_SAMPLE

	/* For sample terms check the sample bit is set. */
	if (entry->term >= PBF_TERM_SAMPLE_START && entry->term <= PBF_TERM_SAMPLE_END &&
	    (data->sample_flags & (1 << (entry->term - PBF_TERM_SAMPLE_START))) == 0)
		return 0;

	switch (entry->term) {
	case PBF_TERM_IP:
		return kctx->data->ip;
	case PBF_TERM_ID:
		return kctx->data->id;
	case PBF_TERM_TID:
		if (entry->part)
			return kctx->data->tid_entry.pid;
		else
			return kctx->data->tid_entry.tid;
	case PBF_TERM_CPU:
		return kctx->data->cpu_entry.cpu;
	case PBF_TERM_TIME:
		return kctx->data->time;
	case PBF_TERM_ADDR:
		return kctx->data->addr;
	case PBF_TERM_PERIOD:
		return kctx->data->period;
	case PBF_TERM_TRANSACTION:
		return kctx->data->txn;
	case PBF_TERM_WEIGHT_STRUCT:
		if (entry->part == 1)
			return kctx->data->weight.var1_dw;
		if (entry->part == 2)
			return kctx->data->weight.var2_w;
		if (entry->part == 3)
			return kctx->data->weight.var3_w;
		/* fall through */
	case PBF_TERM_WEIGHT:
		return kctx->data->weight.full;
	case PBF_TERM_PHYS_ADDR:
		return kctx->data->phys_addr;
	case PBF_TERM_CGROUP:
		return kctx->data->cgroup;
	case PBF_TERM_CODE_PAGE_SIZE:
		return kctx->data->code_page_size;
	case PBF_TERM_DATA_PAGE_SIZE:
		return kctx->data->data_page_size;
	case PBF_TERM_DATA_SRC:
		if (entry->part == 1)
			return kctx->data->data_src.mem_op;
		if (entry->part == 2)
			return kctx->data->data_src.mem_lvl_num;
		if (entry->part == 3) {
			__u32 snoop = kctx->data->data_src.mem_snoop;
			__u32 snoopx = kctx->data->data_src.mem_snoopx;

			return (snoopx << 5) | snoop;
		}
		if (entry->part == 4)
			return kctx->data->data_src.mem_remote;
		if (entry->part == 5)
			return kctx->data->data_src.mem_lock;
		if (entry->part == 6)
			return kctx->data->data_src.mem_dtlb;
		if (entry->part == 7)
			return kctx->data->data_src.mem_blk;
		if (entry->part == 8) {
			union perf_mem_data_src___new *data = (void *)&kctx->data->data_src;

			if (__builtin_preserve_field_info(data->mem_hops, BPF_FIELD_EXISTS))
				return data->mem_hops;

			return 0;
		}
		/* return the whole word */
		return kctx->data->data_src.val;
	case PBF_TERM_UID:
		return bpf_get_current_uid_gid() & 0xFFFFFFFF;
	case PBF_TERM_GID:
		return bpf_get_current_uid_gid() >> 32;
	case PBF_TERM_LOCK_HELD:
		return check_lock_held(entry);
	case PBF_TERM_NONE:
	case __PBF_UNUSED_TERM4:
	case __PBF_UNUSED_TERM5:
	case __PBF_UNUSED_TERM9:
	case __PBF_UNUSED_TERM10:
	case __PBF_UNUSED_TERM11:
	case __PBF_UNUSED_TERM12:
	case __PBF_UNUSED_TERM13:
	case __PBF_UNUSED_TERM16:
	case __PBF_UNUSED_TERM18:
	case __PBF_UNUSED_TERM20:
	default:
		break;
	}
	return 0;
}

static __always_inline __u64 perf_get_common_sample(struct perf_bpf_filter_entry *entry)
{
	switch (entry->term) {
	case PBF_TERM_TID:
		if (entry->part)
			return bpf_get_current_pid_tgid() >> 32;
		return (__u32)bpf_get_current_pid_tgid();
	case PBF_TERM_CPU:
		return bpf_get_smp_processor_id();
	case PBF_TERM_TIME:
		return bpf_ktime_get_ns();
	case PBF_TERM_CGROUP:
		return bpf_get_current_cgroup_id();
	case PBF_TERM_UID:
		return bpf_get_current_uid_gid() & 0xFFFFFFFF;
	case PBF_TERM_GID:
		return bpf_get_current_uid_gid() >> 32;
	case PBF_TERM_LOCK_HELD:
		return check_lock_held(entry);
	default:
		return 0;
	}
}

#define CHECK_RESULT(data, op, val)			\
	if (!(data op val)) {				\
		if (!in_group)				\
			goto drop;			\
	} else if (in_group) {				\
		group_result = 1;			\
	}

/* BPF program to be called from perf event overflow handler */
SEC("perf_event")
int perf_sample_filter(void *ctx)
{
	struct bpf_perf_event_data_kern *kctx;
	struct perf_bpf_filter_entry *entry;
	__u64 sample_data;
	int in_group = 0;
	int group_result = 0;
	int i, k;
	int *losts;

	kctx = bpf_cast_to_kern_ctx(ctx);

	k = 0;

	if (use_idx_hash) {
		struct idx_hash_key key = {
			.tgid = bpf_get_current_pid_tgid() >> 32,
		};
		__u64 eid = kctx->event->id;
		__u64 *key_id;
		int *idx;

		/* get primary_event_id */
		if (kctx->event->parent)
			eid = kctx->event->parent->id;

		key_id = bpf_map_lookup_elem(&event_hash, &eid);
		if (key_id == NULL)
			goto drop;

		key.evt_id = *key_id;

		idx = bpf_map_lookup_elem(&idx_hash, &key);
		if (idx)
			k = *idx;
		else
			goto drop;
	}

	entry = bpf_map_lookup_elem(&filters, &k);
	if (entry == NULL)
		goto drop;

	for (i = 0; i < MAX_FILTERS; i++) {
		sample_data = perf_get_sample(kctx, &entry[i]);

		switch (entry[i].op) {
		case PBF_OP_EQ:
			CHECK_RESULT(sample_data, ==, entry[i].value)
			break;
		case PBF_OP_NEQ:
			CHECK_RESULT(sample_data, !=, entry[i].value)
			break;
		case PBF_OP_GT:
			CHECK_RESULT(sample_data, >, entry[i].value)
			break;
		case PBF_OP_GE:
			CHECK_RESULT(sample_data, >=, entry[i].value)
			break;
		case PBF_OP_LT:
			CHECK_RESULT(sample_data, <, entry[i].value)
			break;
		case PBF_OP_LE:
			CHECK_RESULT(sample_data, <=, entry[i].value)
			break;
		case PBF_OP_AND:
			CHECK_RESULT(sample_data, &, entry[i].value)
			break;
		case PBF_OP_GROUP_BEGIN:
			in_group = 1;
			group_result = 0;
			break;
		case PBF_OP_GROUP_END:
			if (group_result == 0)
				goto drop;
			in_group = 0;
			break;
		case PBF_OP_DONE:
			/* no failures so far, accept it */
			return 1;
		}
	}
	/* generate sample data */
	return 1;

drop:
	losts = bpf_map_lookup_elem(&dropped, &k);
	if (losts != NULL)
		__sync_fetch_and_add(losts, 1);

	return 0;
}

/*
 * BPF program to be called for tracepoint perf events.
 *
 * For PERF_TYPE_TRACEPOINT events, the kernel's __perf_event_set_bpf_prog()
 * rejects BPF_PROG_TYPE_PERF_EVENT and only accepts BPF_PROG_TYPE_TRACEPOINT,
 * attaching the program to the shared trace_event_call->prog_array executed
 * by perf_trace_run_bpf_submit() prior to perf_tp_event(). Because returning 0
 * filters the event at trace_event_call->prog_array (affecting the
 * trace_event_call globally while attached), tracepoint BPF filters are never
 * pinned for unprivileged use and require CAP_BPF / root privileges.
 */
SEC("tracepoint")
int perf_tp_sample_filter(void *ctx)
{
	struct perf_bpf_filter_entry *entry;
	__u64 sample_data;
	int in_group = 0;
	int group_result = 0;
	int i, k = 0;
	int *losts;

	entry = bpf_map_lookup_elem(&filters, &k);
	if (entry == NULL)
		goto drop;

	for (i = 0; i < MAX_FILTERS; i++) {
		sample_data = perf_get_common_sample(&entry[i]);

		switch (entry[i].op) {
		case PBF_OP_EQ:
			CHECK_RESULT(sample_data, ==, entry[i].value)
			break;
		case PBF_OP_NEQ:
			CHECK_RESULT(sample_data, !=, entry[i].value)
			break;
		case PBF_OP_GT:
			CHECK_RESULT(sample_data, >, entry[i].value)
			break;
		case PBF_OP_GE:
			CHECK_RESULT(sample_data, >=, entry[i].value)
			break;
		case PBF_OP_LT:
			CHECK_RESULT(sample_data, <, entry[i].value)
			break;
		case PBF_OP_LE:
			CHECK_RESULT(sample_data, <=, entry[i].value)
			break;
		case PBF_OP_AND:
			CHECK_RESULT(sample_data, &, entry[i].value)
			break;
		case PBF_OP_GROUP_BEGIN:
			in_group = 1;
			group_result = 0;
			break;
		case PBF_OP_GROUP_END:
			if (group_result == 0)
				goto drop;
			in_group = 0;
			break;
		case PBF_OP_DONE:
			return 1;
		}
	}
	return 1;

drop:
	losts = bpf_map_lookup_elem(&dropped, &k);
	if (losts != NULL)
		__sync_fetch_and_add(losts, 1);

	return 0;
}

static __always_inline __u32 get_lock_owner_id(__u32 flags)
{
	__u32 owner_id;

	if ((flags & (LCB_F_SPIN | LCB_F_MUTEX)) == LCB_F_SPIN)
		return 0x80000000U | bpf_get_smp_processor_id();

	owner_id = (__u32)bpf_get_current_pid_tgid();
	if (!owner_id)
		owner_id = 0x80000000U | bpf_get_smp_processor_id();
	return owner_id;
}

static __always_inline void update_held_lock_count(__u64 addr_or_id, __u32 owner_id,
						   __u32 kind, __u32 flags, bool acquired)
{
	struct held_lock_key key = {
		.addr_or_id = addr_or_id,
		.owner_id = owner_id,
		.kind = kind,
	};
	struct held_lock_val *val;
	bool is_read = (flags & LCB_F_READ) != 0;

	val = bpf_map_lookup_elem(&held_locks, &key);
	if (acquired) {
		if (val) {
			if (is_read)
				__sync_fetch_and_add(&val->read_count, 1);
			else
				__sync_fetch_and_add(&val->write_count, 1);
		} else {
			struct held_lock_val first = {
				.read_count = is_read ? 1 : 0,
				.write_count = is_read ? 0 : 1,
				.flags = flags,
			};

			bpf_map_update_elem(&held_locks, &key, &first, BPF_ANY);
		}
	} else if (val) {
		if (is_read) {
			if (val->read_count <= 1 && val->write_count == 0)
				bpf_map_delete_elem(&held_locks, &key);
			else if (val->read_count > 0)
				__sync_fetch_and_add(&val->read_count, -1);
		} else {
			if (val->write_count <= 1 && val->read_count == 0)
				bpf_map_delete_elem(&held_locks, &key);
			else if (val->write_count > 0)
				__sync_fetch_and_add(&val->write_count, -1);
		}
	}
}

#define LCB_F_READ_IRQSAVE	(1U << 30)
#define LCB_F_READ_IRQ_BH	(1U << 31)

static __always_inline int record_lock_acquired_owner(__u64 lock_addr, __u32 flags, __u32 owner_id)
{
	struct held_lock_key addr_key = {
		.addr_or_id = lock_addr,
		.owner_id = owner_id,
		.kind = PBF_LOCK_ADDR,
	};
	struct held_lock_val *existing;
	bool matched = false;
	bool is_read = (flags & LCB_F_READ) != 0;
	__u32 class_id = 0;
	__u64 kmem_cache_addr = 0;
	__u32 type_flag = flags & LCB_F_TYPE_MASK;
	bool match_type = false;

	if (!lock_enabled || !lock_addr)
		return 0;

	if (has_lock_addr && bpf_map_lookup_elem(&lock_addr_filter, &lock_addr))
		matched = true;

	if (has_mmap_lock || has_siglock || has_rcu_lock) {
		__u32 ltype = check_lock_type(lock_addr, type_flag);

		if ((has_mmap_lock && ltype == LCD_F_MMAP_LOCK) ||
		    (has_siglock && ltype == LCD_F_SIGHAND_LOCK) ||
		    (has_rcu_lock && ltype == LCD_F_RCU_LOCK))
			matched = true;
	}

	if (has_lock_class && type_flag == LCB_F_SPIN) {
		__u32 *cid = bpf_map_lookup_elem(&lock_syms, &lock_addr);

		if (cid) {
			class_id = *cid;
			matched = true;
		}
	}

	if (has_lock_slab && bpf_get_kmem_cache) {
		kmem_cache_addr = (__u64)bpf_get_kmem_cache(lock_addr);
		if (kmem_cache_addr && bpf_map_lookup_elem(&slab_filter, &kmem_cache_addr))
			matched = true;
		else
			kmem_cache_addr = 0;
	}

	if (has_lock_type && type_flag < LCB_F_TYPE_MAX && lock_type_filter[type_flag]) {
		match_type = true;
		matched = true;
	}

	if (!matched)
		return 0;

	existing = bpf_map_lookup_elem(&held_locks, &addr_key);
	if (existing) {
		/*
		 * On CONFIG_GENERIC_LOCKBREAK=y && !CONFIG_DEBUG_LOCK_ALLOC
		 * kernels, _raw_read_lock_irq() and _raw_read_lock_bh() call
		 * the out-of-line _raw_read_lock_irqsave(). Clear the marker
		 * and skip the duplicate outer fexit increment.
		 */
		if ((flags & LCB_F_READ_IRQ_BH) &&
		    (existing->flags & LCB_F_READ_IRQSAVE)) {
			existing->flags &= ~LCB_F_READ_IRQSAVE;
			return 0;
		}
		/* Non-reader locks are not recursive; avoid double-counting */
		if (!is_read && existing->write_count > 0)
			return 0;
		if (is_read) {
			__sync_fetch_and_add(&existing->read_count, 1);
			if (flags & LCB_F_READ_IRQSAVE)
				existing->flags |= LCB_F_READ_IRQSAVE;
			else
				existing->flags &= ~LCB_F_READ_IRQSAVE;
		} else {
			__sync_fetch_and_add(&existing->write_count, 1);
		}
	} else {
		struct held_lock_val first = {
			.read_count = is_read ? 1 : 0,
			.write_count = is_read ? 0 : 1,
			.flags = flags & (LCB_F_TYPE_MASK | LCB_F_READ_IRQSAVE),
		};

		if (bpf_map_update_elem(&held_locks, &addr_key, &first, BPF_ANY) < 0)
			return 0;
	}

	if (class_id)
		update_held_lock_count(class_id, owner_id, PBF_LOCK_CLASS, type_flag, true);
	if (kmem_cache_addr) {
		update_held_lock_count((__u64)kmem_cache_addr, owner_id,
				       PBF_LOCK_SLAB, type_flag, true);
	}
	if (match_type)
		update_held_lock_count(type_flag, owner_id, PBF_LOCK_TYPE, type_flag, true);

	return 0;
}

static __always_inline int record_lock_acquired(void *ctx, __u32 flags)
{
	return record_lock_acquired_owner(get_lock_addr(ctx), flags, get_lock_owner_id(flags));
}

static __always_inline int record_lock_released_addr(__u64 lock_addr, __u32 flags)
{
	__u32 owner_id = get_lock_owner_id(flags);
	struct held_lock_key addr_key = {
		.addr_or_id = lock_addr,
		.owner_id = owner_id,
		.kind = PBF_LOCK_ADDR,
	};
	struct held_lock_val *existing;
	__u32 type_flag = flags & LCB_F_TYPE_MASK;
	bool is_read = (flags & LCB_F_READ) != 0;

	if (!lock_enabled || !lock_addr)
		return 0;

	existing = bpf_map_lookup_elem(&held_locks, &addr_key);
	if (!existing)
		return 0;

	if (is_read) {
		if (existing->read_count == 0)
			return 0;
		if (existing->read_count == 1 && existing->write_count == 0) {
			bpf_map_delete_elem(&held_locks, &addr_key);
		} else {
			existing->flags &= ~LCB_F_READ_IRQSAVE;
			__sync_fetch_and_add(&existing->read_count, -1);
		}
	} else {
		if (existing->write_count == 0)
			return 0;
		if (existing->read_count == 0)
			bpf_map_delete_elem(&held_locks, &addr_key);
		else
			existing->write_count = 0;
	}

	if (has_lock_class && flags == LCB_F_SPIN) {
		__u32 *cid = bpf_map_lookup_elem(&lock_syms, &lock_addr);

		if (cid)
			update_held_lock_count(*cid, owner_id, PBF_LOCK_CLASS, flags, false);
	}

	if (has_lock_slab && bpf_get_kmem_cache) {
		__u64 kmem_cache_addr = (__u64)bpf_get_kmem_cache(lock_addr);

		if (kmem_cache_addr && bpf_map_lookup_elem(&slab_filter, &kmem_cache_addr)) {
			update_held_lock_count(kmem_cache_addr, owner_id,
					       PBF_LOCK_SLAB, flags, false);
		}
	}

	if (has_lock_type && type_flag < LCB_F_TYPE_MAX && lock_type_filter[type_flag])
		update_held_lock_count(type_flag, owner_id, PBF_LOCK_TYPE, flags, false);

	return 0;
}

static __always_inline int record_lock_released(void *ctx, __u32 flags)
{
	return record_lock_released_addr(get_lock_addr(ctx), flags);
}

/* Mutex acquire/release hooks */
SEC("fexit/mutex_lock")
int BPF_PROG(fexit_mutex_lock, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_MUTEX);
}

SEC("fexit/mutex_lock_nested")
int BPF_PROG(fexit_mutex_lock_nested, void *lock, unsigned int subclass)
{
	return record_lock_acquired(ctx, LCB_F_MUTEX);
}

SEC("fexit/_mutex_lock_nest_lock")
int BPF_PROG(fexit__mutex_lock_nest_lock, void *lock, void *nest_lock)
{
	return record_lock_acquired(ctx, LCB_F_MUTEX);
}

SEC("fexit/mutex_lock_io")
int BPF_PROG(fexit_mutex_lock_io, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_MUTEX);
}

SEC("fexit/mutex_lock_io_nested")
int BPF_PROG(fexit_mutex_lock_io_nested, void *lock, unsigned int subclass)
{
	return record_lock_acquired(ctx, LCB_F_MUTEX);
}

SEC("fexit/mutex_lock_interruptible")
int BPF_PROG(fexit_mutex_lock_interruptible, void *lock, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_MUTEX);
	return 0;
}

SEC("fexit/mutex_lock_interruptible_nested")
int BPF_PROG(fexit_mutex_lock_interruptible_nested, void *lock, unsigned int subclass, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_MUTEX);
	return 0;
}

SEC("fexit/mutex_lock_killable")
int BPF_PROG(fexit_mutex_lock_killable, void *lock, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_MUTEX);
	return 0;
}

SEC("fexit/_mutex_lock_killable")
int BPF_PROG(fexit__mutex_lock_killable, void *lock, unsigned int subclass,
	     void *nest_lock, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_MUTEX);
	return 0;
}

SEC("fexit/mutex_trylock")
int BPF_PROG(fexit_mutex_trylock, void *lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_MUTEX);
	return 0;
}

SEC("fexit/_mutex_trylock_nest_lock")
int BPF_PROG(fexit__mutex_trylock_nest_lock, void *lock, void *nest_lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_MUTEX);
	return 0;
}

SEC("fentry/mutex_unlock")
int BPF_PROG(fentry_mutex_unlock, void *lock)
{
	return record_lock_released(ctx, LCB_F_MUTEX);
}

/* RW semaphore acquire/release hooks */
SEC("fexit/down_read")
int BPF_PROG(fexit_down_read, void *sem)
{
	return record_lock_acquired(ctx, LCB_F_READ);
}

SEC("fexit/down_read_nested")
int BPF_PROG(fexit_down_read_nested, void *sem, int subclass)
{
	return record_lock_acquired(ctx, LCB_F_READ);
}

SEC("fexit/down_read_interruptible")
int BPF_PROG(fexit_down_read_interruptible, void *sem, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_READ);
	return 0;
}

SEC("fexit/down_read_killable")
int BPF_PROG(fexit_down_read_killable, void *sem, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_READ);
	return 0;
}

SEC("fexit/down_read_killable_nested")
int BPF_PROG(fexit_down_read_killable_nested, void *sem, int subclass, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_READ);
	return 0;
}

SEC("fexit/down_read_trylock")
int BPF_PROG(fexit_down_read_trylock, void *sem, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_READ);
	return 0;
}

SEC("fexit/down_write")
int BPF_PROG(fexit_down_write, void *sem)
{
	return record_lock_acquired(ctx, LCB_F_WRITE);
}

SEC("fexit/down_write_nested")
int BPF_PROG(fexit_down_write_nested, void *sem, int subclass)
{
	return record_lock_acquired(ctx, LCB_F_WRITE);
}

SEC("fexit/_down_write_nest_lock")
int BPF_PROG(fexit__down_write_nest_lock, void *sem, void *nest_lock)
{
	return record_lock_acquired(ctx, LCB_F_WRITE);
}

SEC("fexit/down_write_killable")
int BPF_PROG(fexit_down_write_killable, void *sem, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_WRITE);
	return 0;
}

SEC("fexit/down_write_killable_nested")
int BPF_PROG(fexit_down_write_killable_nested, void *sem, int subclass, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_WRITE);
	return 0;
}

SEC("fexit/down_write_trylock")
int BPF_PROG(fexit_down_write_trylock, void *sem, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_WRITE);
	return 0;
}

SEC("fexit/downgrade_write")
int BPF_PROG(fexit_downgrade_write, void *sem)
{
	if (track_rwsem_read)
		record_lock_acquired(ctx, LCB_F_READ);
	return record_lock_released(ctx, LCB_F_WRITE);
}

SEC("fentry/up_read")
int BPF_PROG(fentry_up_read, void *sem)
{
	return record_lock_released(ctx, LCB_F_READ);
}

SEC("fentry/up_write")
int BPF_PROG(fentry_up_write, void *sem)
{
	return record_lock_released(ctx, LCB_F_WRITE);
}

/* Spinlock acquire/release hooks */
SEC("fexit/_raw_spin_lock")
int BPF_PROG(fexit_raw_spin_lock, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_nested")
int BPF_PROG(fexit_raw_spin_lock_nested, void *lock, int subclass)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_nest_lock")
int BPF_PROG(fexit_raw_spin_lock_nest_lock, void *lock, void *nest_lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_irq")
int BPF_PROG(fexit_raw_spin_lock_irq, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_irq_disable")
int BPF_PROG(fexit_raw_spin_lock_irq_disable, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_irqsave")
int BPF_PROG(fexit_raw_spin_lock_irqsave, void *lock, unsigned long flags)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_irqsave_nested")
int BPF_PROG(fexit_raw_spin_lock_irqsave_nested, void *lock, int subclass, unsigned long flags)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_lock_bh")
int BPF_PROG(fexit_raw_spin_lock_bh, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN);
}

SEC("fexit/_raw_spin_trylock")
int BPF_PROG(fexit_raw_spin_trylock, void *lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_SPIN);
	return 0;
}

SEC("fexit/_raw_spin_trylock_bh")
int BPF_PROG(fexit_raw_spin_trylock_bh, void *lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_SPIN);
	return 0;
}

SEC("fentry/_raw_spin_unlock")
int BPF_PROG(fentry_raw_spin_unlock, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN);
}

SEC("fentry/_raw_spin_unlock_irq")
int BPF_PROG(fentry_raw_spin_unlock_irq, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN);
}

SEC("fentry/_raw_spin_unlock_irq_enable")
int BPF_PROG(fentry_raw_spin_unlock_irq_enable, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN);
}

SEC("fentry/_raw_spin_unlock_irqrestore")
int BPF_PROG(fentry_raw_spin_unlock_irqrestore, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN);
}

SEC("fentry/_raw_spin_unlock_bh")
int BPF_PROG(fentry_raw_spin_unlock_bh, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN);
}

/* RWlock acquire/release hooks */
SEC("fexit/_raw_read_lock")
int BPF_PROG(fexit_raw_read_lock, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_READ);
}

SEC("fexit/_raw_read_lock_irq")
int BPF_PROG(fexit_raw_read_lock_irq, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_READ | LCB_F_READ_IRQ_BH);
}

SEC("fexit/_raw_read_lock_irqsave")
int BPF_PROG(fexit_raw_read_lock_irqsave, void *lock, unsigned long flags)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_READ | LCB_F_READ_IRQSAVE);
}

SEC("fexit/_raw_read_lock_bh")
int BPF_PROG(fexit_raw_read_lock_bh, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_READ | LCB_F_READ_IRQ_BH);
}

SEC("fexit/_raw_read_trylock")
int BPF_PROG(fexit_raw_read_trylock, void *lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_READ);
	return 0;
}

SEC("fentry/_raw_read_unlock")
int BPF_PROG(fentry_raw_read_unlock, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_READ);
}

SEC("fentry/_raw_read_unlock_irq")
int BPF_PROG(fentry_raw_read_unlock_irq, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_READ);
}

SEC("fentry/_raw_read_unlock_irqrestore")
int BPF_PROG(fentry_raw_read_unlock_irqrestore, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_READ);
}

SEC("fentry/_raw_read_unlock_bh")
int BPF_PROG(fentry_raw_read_unlock_bh, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_READ);
}

SEC("fexit/_raw_write_lock")
int BPF_PROG(fexit_raw_write_lock, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fexit/_raw_write_lock_nested")
int BPF_PROG(fexit_raw_write_lock_nested, void *lock, int subclass)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fexit/_raw_write_lock_irq")
int BPF_PROG(fexit_raw_write_lock_irq, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fexit/_raw_write_lock_irqsave")
int BPF_PROG(fexit_raw_write_lock_irqsave, void *lock, unsigned long flags)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fexit/_raw_write_lock_bh")
int BPF_PROG(fexit_raw_write_lock_bh, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fexit/_raw_write_trylock")
int BPF_PROG(fexit_raw_write_trylock, void *lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_SPIN | LCB_F_WRITE);
	return 0;
}

SEC("fentry/_raw_write_unlock")
int BPF_PROG(fentry_raw_write_unlock, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fentry/_raw_write_unlock_irq")
int BPF_PROG(fentry_raw_write_unlock_irq, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fentry/_raw_write_unlock_irqrestore")
int BPF_PROG(fentry_raw_write_unlock_irqrestore, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

SEC("fentry/_raw_write_unlock_bh")
int BPF_PROG(fentry_raw_write_unlock_bh, void *lock)
{
	return record_lock_released(ctx, LCB_F_SPIN | LCB_F_WRITE);
}

/* RT-Mutex acquire/release hooks */
SEC("fexit/rt_mutex_lock")
int BPF_PROG(fexit_rt_mutex_lock, void *lock)
{
	return record_lock_acquired(ctx, LCB_F_RT);
}

SEC("fexit/rt_mutex_lock_nested")
int BPF_PROG(fexit_rt_mutex_lock_nested, void *lock, unsigned int subclass)
{
	return record_lock_acquired(ctx, LCB_F_RT);
}

SEC("fexit/_rt_mutex_lock_nest_lock")
int BPF_PROG(fexit__rt_mutex_lock_nest_lock, void *lock, void *nest_lock)
{
	return record_lock_acquired(ctx, LCB_F_RT);
}

SEC("fexit/rt_mutex_lock_interruptible")
int BPF_PROG(fexit_rt_mutex_lock_interruptible, void *lock, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_RT);
	return 0;
}

SEC("fexit/rt_mutex_lock_killable")
int BPF_PROG(fexit_rt_mutex_lock_killable, void *lock, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, LCB_F_RT);
	return 0;
}

SEC("fexit/rt_mutex_trylock")
int BPF_PROG(fexit_rt_mutex_trylock, void *lock, int ret)
{
	if (ret)
		record_lock_acquired(ctx, LCB_F_RT);
	return 0;
}

SEC("fentry/rt_mutex_unlock")
int BPF_PROG(fentry_rt_mutex_unlock, void *lock)
{
	return record_lock_released(ctx, LCB_F_RT);
}

/* Semaphore acquire/release hooks */
SEC("fexit/down")
int BPF_PROG(fexit_down, void *sem)
{
	return record_lock_acquired(ctx, 0);
}

SEC("fexit/down_interruptible")
int BPF_PROG(fexit_down_interruptible, void *sem, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, 0);
	return 0;
}

SEC("fexit/down_killable")
int BPF_PROG(fexit_down_killable, void *sem, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, 0);
	return 0;
}

SEC("fexit/down_timeout")
int BPF_PROG(fexit_down_timeout, void *sem, long timeout, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, 0);
	return 0;
}

SEC("fexit/down_trylock")
int BPF_PROG(fexit_down_trylock, void *sem, int ret)
{
	if (ret == 0)
		record_lock_acquired(ctx, 0);
	return 0;
}

SEC("fentry/up")
int BPF_PROG(fentry_up, void *sem)
{
	return record_lock_released(ctx, 0);
}

/* Percpu-rwsem write acquire/release hooks */
SEC("fexit/percpu_down_write")
int BPF_PROG(fexit_percpu_down_write, void *sem)
{
	return record_lock_acquired(ctx, LCB_F_PERCPU | LCB_F_WRITE);
}

SEC("fentry/percpu_up_write")
int BPF_PROG(fentry_percpu_up_write, void *sem)
{
	return record_lock_released(ctx, LCB_F_PERCPU | LCB_F_WRITE);
}

/* SRCU acquire/release and synchronize hooks */
SEC("fexit/__srcu_read_lock")
int BPF_PROG(fexit_srcu_read_lock, void *ssp, int ret)
{
	return record_lock_acquired(ctx, LCB_F_SRCU | LCB_F_READ);
}

SEC("fentry/__srcu_read_unlock")
int BPF_PROG(fentry_srcu_read_unlock, void *ssp)
{
	return record_lock_released(ctx, LCB_F_SRCU | LCB_F_READ);
}

SEC("fexit/__srcu_read_lock_nmisafe")
int BPF_PROG(fexit_srcu_read_lock_nmisafe, void *ssp, int ret)
{
	return record_lock_acquired(ctx, LCB_F_SRCU | LCB_F_READ);
}

SEC("fentry/__srcu_read_unlock_nmisafe")
int BPF_PROG(fentry_srcu_read_unlock_nmisafe, void *ssp)
{
	return record_lock_released(ctx, LCB_F_SRCU | LCB_F_READ);
}

SEC("fentry/synchronize_srcu")
int BPF_PROG(fentry_synchronize_srcu, void *ssp)
{
	return record_lock_acquired(ctx, LCB_F_SRCU | LCB_F_WRITE);
}

SEC("fexit/synchronize_srcu")
int BPF_PROG(fexit_synchronize_srcu, void *ssp)
{
	return record_lock_released(ctx, LCB_F_SRCU | LCB_F_WRITE);
}

SEC("fentry/synchronize_srcu_expedited")
int BPF_PROG(fentry_synchronize_srcu_expedited, void *ssp)
{
	return record_lock_acquired(ctx, LCB_F_SRCU | LCB_F_WRITE);
}

SEC("fexit/synchronize_srcu_expedited")
int BPF_PROG(fexit_synchronize_srcu_expedited, void *ssp)
{
	return record_lock_released(ctx, LCB_F_SRCU | LCB_F_WRITE);
}

SEC("fentry/srcu_barrier")
int BPF_PROG(fentry_srcu_barrier, void *ssp)
{
	return record_lock_acquired(ctx, LCB_F_SRCU | LCB_F_WRITE);
}

SEC("fexit/srcu_barrier")
int BPF_PROG(fexit_srcu_barrier, void *ssp)
{
	return record_lock_released(ctx, LCB_F_SRCU | LCB_F_WRITE);
}

/* RCU grace-period synchronize / barrier hooks */
SEC("fentry/synchronize_rcu")
int BPF_PROG(fentry_synchronize_rcu)
{
	return record_lock_acquired_owner(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE,
					  get_lock_owner_id(LCB_F_RCU | LCB_F_WRITE));
}

SEC("fexit/synchronize_rcu")
int BPF_PROG(fexit_synchronize_rcu)
{
	return record_lock_released_addr(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE);
}

SEC("fentry/synchronize_rcu_expedited")
int BPF_PROG(fentry_synchronize_rcu_expedited)
{
	return record_lock_acquired_owner(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE,
					  get_lock_owner_id(LCB_F_RCU | LCB_F_WRITE));
}

SEC("fexit/synchronize_rcu_expedited")
int BPF_PROG(fexit_synchronize_rcu_expedited)
{
	return record_lock_released_addr(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE);
}

SEC("fentry/synchronize_rcu_tasks")
int BPF_PROG(fentry_synchronize_rcu_tasks)
{
	return record_lock_acquired_owner(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE,
					  get_lock_owner_id(LCB_F_RCU | LCB_F_WRITE));
}

SEC("fexit/synchronize_rcu_tasks")
int BPF_PROG(fexit_synchronize_rcu_tasks)
{
	return record_lock_released_addr(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE);
}

SEC("fentry/rcu_barrier")
int BPF_PROG(fentry_rcu_barrier)
{
	return record_lock_acquired_owner(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE,
					  get_lock_owner_id(LCB_F_RCU | LCB_F_WRITE));
}

SEC("fexit/rcu_barrier")
int BPF_PROG(fexit_rcu_barrier)
{
	return record_lock_released_addr(rcu_state_addr, LCB_F_RCU | LCB_F_WRITE);
}

SEC("raw_tp/bpf_test_finish")
int BPF_PROG(collect_lock_syms)
{
	return do_collect_lock_syms(&lock_syms, contig_page_data_addr,
				    node_data_addr, nr_nodes, sizeof_zone);
}

SEC("iter/kmem_cache")
int slab_cache_iter(void *ctx)
{
	return do_slab_cache_iter(ctx, &slab_caches, &slab_cache_id);
}

char LICENSE[] SEC("license") = "Dual BSD/GPL";
