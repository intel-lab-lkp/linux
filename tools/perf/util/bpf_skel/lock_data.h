// SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause)
/* Data structures shared between BPF and tools. */
#ifndef UTIL_BPF_SKEL_LOCK_DATA_H
#define UTIL_BPF_SKEL_LOCK_DATA_H

struct owner_tracing_data {
	u32 pid; // Who has the lock.
	u32 count; // How many waiters for this lock.
	u64 timestamp; // The time while the owner acquires lock and contention is going on.
	s32 stack_id; // Identifier for `owner_stat`, which stores as value in `owner_stacks`
};

struct tstamp_data {
	u64 timestamp;
	u64 lock;
	u64 cgroup_id;
	u32 flags;
	s32 stack_id;
};

struct contention_key {
	s32 stack_id;
	u32 pid;
	u64 lock_addr_or_cgroup;
};

#define TASK_COMM_LEN  16

struct contention_task_data {
	char comm[TASK_COMM_LEN];
};

/* default buffer size */
#define MAX_ENTRIES  16384

/*
 * Upper bits of the flags in the contention_data are used to identify
 * some well-known locks which do not have symbols (non-global locks).
 */
#define LCD_F_MMAP_LOCK		(1U << 31)
#define LCD_F_SIGHAND_LOCK	(1U << 30)
#define LCD_F_RCU_LOCK		(1U << 29)

#define LCB_F_SLAB_ID_SHIFT	16
#define LCB_F_SLAB_ID_START	(1U << 16)
#define LCB_F_SLAB_ID_END	(1U << 26)
#define LCB_F_SLAB_ID_MASK	0x03FF0000U

/* lock contention flags from include/trace/events/lock.h */
#define LCB_F_SPIN	(1U << 0)
#define LCB_F_READ	(1U << 1)
#define LCB_F_WRITE	(1U << 2)
#define LCB_F_RT	(1U << 3)
#define LCB_F_PERCPU	(1U << 4)
#define LCB_F_MUTEX	(1U << 5)
#define LCB_F_SRCU	(1U << 6)
#define LCB_F_RCU	(1U << 7)

#define LCB_F_TYPE_MAX		(1U << 8)
#define LCB_F_TYPE_MASK		0x000000FFU

#define SLAB_NAME_MAX  28

struct contention_data {
	u64 total_time;
	u64 min_time;
	u64 max_time;
	u32 count;
	u32 flags;
};

enum lock_aggr_mode {
	LOCK_AGGR_ADDR = 0,
	LOCK_AGGR_TASK,
	LOCK_AGGR_CALLER,
	LOCK_AGGR_CGROUP,
};

enum lock_class_sym {
	LOCK_CLASS_NONE,
	LOCK_CLASS_RQLOCK,
	LOCK_CLASS_ZONE_LOCK,
};

struct slab_cache_data {
	u32 id;
	char name[SLAB_NAME_MAX];
};

/*
 * Common BPF CO-RE structures and helper functions shared between
 * lock_contention.bpf.c and sample_filter.bpf.c. Guarded by __BPF__
 * because lock_data.h is also included by userspace code.
 */
#ifdef __BPF__

/* for collect_lock_syms(). 4096 was rejected by the verifier */
#define MAX_CPUS  1024

/* for collect_zone_lock(). It should be more than the actual zones. */
#define MAX_ZONES  10

extern struct kmem_cache *bpf_get_kmem_cache(u64 addr) __ksym __weak;
extern struct rq runqueues __ksym __weak;

#ifndef __has_builtin
# define __has_builtin(x) 0
#endif

struct mutex___non_rt {
	atomic_long_t owner;
} __attribute__((preserve_access_index));

struct rt_mutex_base___new {
	struct task_struct *owner;
} __attribute__((preserve_access_index));

struct rt_mutex___old {
	struct task_struct *owner;
} __attribute__((preserve_access_index));

struct rw_semaphore___old {
	struct task_struct *owner;
} __attribute__((preserve_access_index));

struct rw_semaphore___new {
	atomic_long_t count;
	atomic_long_t owner;
} __attribute__((preserve_access_index));

struct mm_struct___old {
	struct rw_semaphore mmap_sem;
} __attribute__((preserve_access_index));

struct mm_struct___new {
	struct rw_semaphore mmap_lock;
} __attribute__((preserve_access_index));

struct rq___old {
	raw_spinlock_t lock;
} __attribute__((preserve_access_index));

struct rq___new {
	raw_spinlock_t __lock;
} __attribute__((preserve_access_index));

/*
 * bpf_iter__kmem_cache added recently so old kernels don't have it in the
 * vmlinux.h.  But we cannot add it here since it will cause a compiler error
 * due to redefinition of the struct on later kernels.
 *
 * So it uses a CO-RE trick to access the member only if it has the type.
 * This will support both old and new kernels without compiler errors.
 */
struct bpf_iter__kmem_cache___new {
	struct kmem_cache *s;
} __attribute__((preserve_access_index));

static __always_inline struct task_struct *get_lock_owner(__u64 lock, __u32 flags)
{
	struct task_struct *task;
	__u64 owner = 0;

	if (flags & LCB_F_MUTEX) {
		struct mutex___non_rt *mutex = (void *)lock;

		if (bpf_core_field_exists(mutex->owner.counter)) {
			owner = BPF_CORE_READ(mutex, owner.counter);
			if (owner & 0x4UL)
				return NULL;
		} else if (bpf_core_type_exists(struct rt_mutex_base___new)) {
			struct rt_mutex_base___new *rtm = (void *)lock;

			owner = (__u64)BPF_CORE_READ(rtm, owner);
			return (void *)(owner & ~1UL);
		} else {
			struct rt_mutex___old *rtm = (void *)lock;

			if (bpf_core_field_exists(rtm->owner)) {
				owner = (__u64)BPF_CORE_READ(rtm, owner);
				return (void *)(owner & ~1UL);
			}
		}
	} else if (flags == LCB_F_READ || flags == LCB_F_WRITE) {
	/*
	 * Support for the BPF_TYPE_MATCHES argument to the
	 * __builtin_preserve_type_info builtin was added at some point during
	 * development of clang 15 and it's what is needed for
	 * bpf_core_type_matches.
	 */
#if __has_builtin(__builtin_preserve_type_info) && __clang_major__ >= 15
		if (bpf_core_type_matches(struct rw_semaphore___old)) {
			struct rw_semaphore___old *old = (void *)lock;

			owner = (unsigned long)BPF_CORE_READ(old, owner);
		} else if (bpf_core_type_matches(struct rw_semaphore___new)) {
			struct rw_semaphore___new *new = (void *)lock;

			owner = BPF_CORE_READ(new, owner.counter);
		}
#else
		/* assume new struct */
		struct rw_semaphore___new *new = (void *)lock;

		if (bpf_core_field_exists(new->owner.counter))
			owner = BPF_CORE_READ(new, owner.counter);
#endif
	} else if (flags == LCB_F_RT) {
		if (bpf_core_type_exists(struct rt_mutex_base___new)) {
			struct rt_mutex_base___new *rtm = (void *)lock;

			owner = (__u64)BPF_CORE_READ(rtm, owner);
			return (void *)(owner & ~1UL);
		} else {
			struct rt_mutex___old *rtm = (void *)lock;

			if (bpf_core_field_exists(rtm->owner)) {
				owner = (__u64)BPF_CORE_READ(rtm, owner);
				return (void *)(owner & ~1UL);
			}
		}
	}

	if (!owner)
		return NULL;

	task = (void *)(owner & ~7UL);
	return task;
}

static __always_inline __u64 get_current_mmap_lock(__u64 curr)
{
	struct task_struct *task = (void *)curr;
	struct mm_struct___new *mm_new = NULL;
	struct mm_struct___old *mm_old = NULL;
	__u64 mm;

	if (!curr)
		return 0;

	mm = (__u64)BPF_CORE_READ(task, mm);
	if (!mm)
		return 0;

	if (bpf_core_field_exists(mm_new->mmap_lock))
		return mm + bpf_core_field_offset(mm_new->mmap_lock);

	if (bpf_core_field_exists(mm_old->mmap_sem))
		return mm + bpf_core_field_offset(mm_old->mmap_sem);

	return 0;
}

static __always_inline __u64 get_current_siglock(__u64 curr)
{
	struct task_struct *task = (void *)curr;
	struct sighand_struct *sighand = NULL;
	__u64 sh;

	if (!curr)
		return 0;

	sh = (__u64)BPF_CORE_READ(task, sighand);
	if (!sh)
		return 0;

	return sh + bpf_core_field_offset(sighand->siglock);
}

/*
 * Check if `curr` is inside a preemptible RCU read-side critical section
 * (`rcu_read_lock()`).
 *
 * Because `bpf_overflow_handler()` in `kernel/events/core.c` acquires
 * `rcu_read_lock()` before invoking `perf_sample_filter` (and
 * `do_perf_sw_event()` acquires an additional `rcu_read_lock()` for
 * non-clock software events), `min_depth` is the baseline nesting count
 * contributed by the perf event overflow handler itself (1 or 2).
 */
static __always_inline bool is_rcu_lock_held(__u64 curr, int min_depth)
{
	struct task_struct *task = (void *)curr;

	if (!curr || !bpf_core_field_exists(task->rcu_read_lock_nesting))
		return false;

	return BPF_CORE_READ(task, rcu_read_lock_nesting) > min_depth;
}

/*
 * Check if `curr` is inside a Tasks Trace RCU read-side critical section
 * (`rcu_read_lock_trace()`). `min_depth` accounts for any baseline nesting
 * contributed by the kernel tracing wrapper itself (2 on faultable
 * `syscalls:*` tracepoints via `__DECLARE_TRACE_SYSCALL` and
 * `trace_call_bpf_faultable()`, 1 on `raw_syscalls:*`, 0 otherwise).
 */
static __always_inline bool is_rcu_trace_lock_held(__u64 curr, int min_depth)
{
	struct task_struct *task = (void *)curr;

	if (!curr || !bpf_core_field_exists(task->trc_reader_nesting))
		return false;

	return BPF_CORE_READ(task, trc_reader_nesting) > min_depth;
}

/*
 * Read the 1st function argument (`lock` / `sem` / `ssp`) as a 64-bit scalar.
 *
 * Using `bpf_get_func_arg()` rather than reading `ctx[0]` directly ensures the
 * BPF verifier tracks the address as a `SCALAR_VALUE` instead of a typed
 * `PTR_TO_BTF_ID`, which is required when passing the address to kfuncs such
 * as `bpf_get_kmem_cache(u64 addr)`.
 */
static __always_inline __u64 get_lock_addr(void *ctx)
{
	__u64 lock_addr = 0;

	bpf_get_func_arg(ctx, 0, &lock_addr);
	return lock_addr;
}

static __always_inline __u32 check_lock_type(__u64 lock, __u32 flags)
{
	__u64 curr;

	switch (flags) {
	case LCB_F_READ:  /* rwsem */
	case LCB_F_WRITE:
		curr = bpf_get_current_task();
		if (get_current_mmap_lock(curr) == lock)
			return LCD_F_MMAP_LOCK;
		break;
	case LCB_F_SPIN:  /* spinlock */
		curr = bpf_get_current_task();
		if (get_current_siglock(curr) == lock)
			return LCD_F_SIGHAND_LOCK;
		break;
	case LCB_F_RCU:
	case LCB_F_RCU | LCB_F_WRITE:
		return LCD_F_RCU_LOCK;
	default:
		break;
	}
	return 0;
}

static __always_inline void do_collect_zone_lock(void *lock_syms_map,
						 __u64 contig_page_data_addr,
						 __u64 node_data_addr,
						 int nr_nodes,
						 int sizeof_zone)
{
	__u64 nr_zones, zone_off;
	__u64 lock_addr, lock_off;
	__u32 lock_flag = LOCK_CLASS_ZONE_LOCK;

	zone_off = offsetof(struct pglist_data, node_zones);
	lock_off = offsetof(struct zone, lock);

	if (contig_page_data_addr) {
		struct pglist_data *contig_page_data;

		contig_page_data = (void *)(long)contig_page_data_addr;
		nr_zones = BPF_CORE_READ(contig_page_data, nr_zones);

		for (int i = 0; i < MAX_ZONES; i++) {
			__u64 zone_addr;

			if (i >= nr_zones)
				break;

			zone_addr = contig_page_data_addr + (sizeof_zone * i) + zone_off;
			lock_addr = zone_addr + lock_off;

			bpf_map_update_elem(lock_syms_map, &lock_addr, &lock_flag, BPF_ANY);
		}
	} else if (node_data_addr && nr_nodes > 0) {
		struct pglist_data **node_data = (void *)(long)node_data_addr;

		for (int i = 0; i < nr_nodes; i++) {
			struct pglist_data *pgdat = NULL;
			int err;

			err = bpf_core_read(&pgdat, sizeof(pgdat), &node_data[i]);
			if (err < 0)
				break;
			if (pgdat == NULL)
				continue;

			nr_zones = BPF_CORE_READ(pgdat, nr_zones);
			for (int k = 0; k < MAX_ZONES; k++) {
				__u64 zone_addr;

				if (k >= nr_zones)
					break;

				zone_addr = (__u64)(void *)pgdat + (sizeof_zone * k) + zone_off;
				lock_addr = zone_addr + lock_off;

				bpf_map_update_elem(lock_syms_map, &lock_addr, &lock_flag, BPF_ANY);
			}
		}
	}
}

static __always_inline int do_collect_lock_syms(void *lock_syms_map,
						__u64 contig_page_data_addr,
						__u64 node_data_addr,
						int nr_nodes,
						int sizeof_zone)
{
	__u64 lock_addr, lock_off;
	__u32 lock_flag;

	if (bpf_core_field_exists(struct rq___new, __lock))
		lock_off = offsetof(struct rq___new, __lock);
	else
		lock_off = offsetof(struct rq___old, lock);

	if (&runqueues) {
		for (int i = 0; i < MAX_CPUS; i++) {
			struct rq *rq = bpf_per_cpu_ptr(&runqueues, i);

			if (rq == NULL)
				break;

			lock_addr = (__u64)(void *)rq + lock_off;
			lock_flag = LOCK_CLASS_RQLOCK;
			bpf_map_update_elem(lock_syms_map, &lock_addr, &lock_flag, BPF_ANY);
		}
	}

	do_collect_zone_lock(lock_syms_map, contig_page_data_addr,
			     node_data_addr, nr_nodes, sizeof_zone);

	return 0;
}

static __always_inline int do_slab_cache_iter(void *ctx, void *slab_caches_map,
					      __u32 *slab_cache_id)
{
	struct kmem_cache *s = NULL;
	struct slab_cache_data d = {};
	const char *nameptr;

	if (bpf_core_type_exists(struct bpf_iter__kmem_cache)) {
		struct bpf_iter__kmem_cache___new *iter = ctx;

		s = iter->s;
	}

	if (s == NULL)
		return 0;

	nameptr = s->name;
	bpf_probe_read_kernel_str(d.name, sizeof(d.name), nameptr);

	d.id = ++(*slab_cache_id) << LCB_F_SLAB_ID_SHIFT;
	if (d.id >= LCB_F_SLAB_ID_END)
		return 0;

	bpf_map_update_elem(slab_caches_map, &s, &d, BPF_NOEXIST);
	return 0;
}

#endif /* __BPF__ */

#endif /* UTIL_BPF_SKEL_LOCK_DATA_H */
