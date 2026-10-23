/* SPDX-License-Identifier: GPL-2.0 */
/**
 * Generic event filter for sampling events in BPF.
 *
 * The BPF program is fixed and just to read filter expressions in the 'filters'
 * map and compare the sample data in order to reject samples that don't match.
 * Each filter expression contains a sample flag (term) to compare, an operation
 * (==, >=, and so on) and a value.
 *
 * Note that each entry has an array of filter expressions and it only succeeds
 * when all of the expressions are satisfied.  But it supports the logical OR
 * using a GROUP operation which is satisfied when any of its member expression
 * is evaluated to true.  But it doesn't allow nested GROUP operations for now.
 *
 * To support non-root users, the filters map can be loaded and pinned in the BPF
 * filesystem by root (perf record --setup-filter pin).  Then each user will get
 * a new entry in the shared filters map to fill the filter expressions.  And the
 * BPF program will find the filter using (task-id, event-id) as a key.
 *
 * The pinned BPF object (shared for regular users) has:
 *
 *                  event_hash                   |
 *                  |        |                   |
 *   event->id ---> |   id   | ---+   idx_hash   |     filters
 *                  |        |    |   |      |   |    |       |
 *                  |  ....  |    +-> |  idx | --+--> | exprs | --->  perf_bpf_filter_entry[]
 *                                |   |      |   |    |       |               .op
 *   task id (tgid) --------------+   | .... |   |    |  ...  |               .term (+ part)
 *                                               |                            .value
 *                                               |
 *   ======= (root would skip this part) ========                     (compares it in a loop)
 *
 * This is used for per-task use cases while system-wide profiling (normally from
 * root user) uses a separate copy of the program and the maps for its own so that
 * it can proceed even if a lot of non-root users are using the filters at the
 * same time.  In this case the filters map has a single entry and no need to use
 * the hash maps to get the index (key) of the filters map (IOW it's always 0).
 *
 * The BPF program returns 1 to accept the sample or 0 to drop it.
 * The 'dropped' map is to keep how many samples it dropped by the filter and
 * it will be reported as lost samples.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <bpf/bpf.h>
#include <bpf/btf.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <api/fs/fs.h>
#include <internal/xyarray.h>
#include <perf/threadmap.h>
#include <symbol/kallsyms.h>

#include "util/cap.h"
#include "util/debug.h"
#include "util/evsel.h"
#include "util/lock-contention.h"
#include "util/symbol_conf.h"
#include "util/target.h"
#include "util/thread_map.h"
#include "util/bpf-utils.h"

#include "util/bpf-filter.h"
#include <util/bpf-filter-flex.h>
#include <util/bpf-filter-bison.h>

#include "bpf_skel/lock_data.h"
#include "bpf_skel/sample-filter.h"
#include "bpf_skel/sample_filter.skel.h"

#define FD(e, x, y) (*(int *)xyarray__entry(e->core.fd, x, y))

#define __PERF_SAMPLE_TYPE(tt, st, opt)	{ tt, #st, opt }
#define PERF_SAMPLE_TYPE(_st, opt)	__PERF_SAMPLE_TYPE(PBF_TERM_##_st, PERF_SAMPLE_##_st, opt)

/* Index in the pinned 'filters' map.  Should be released after use. */
struct pinned_filter_idx {
	struct list_head list;
	struct evsel *evsel;
	u64 event_id;
	int hash_idx;
};

static LIST_HEAD(pinned_filters);

static const struct perf_sample_info {
	enum perf_bpf_filter_term type;
	const char *name;
	const char *option;
} sample_table[] = {
	/* default sample flags */
	PERF_SAMPLE_TYPE(IP, NULL),
	PERF_SAMPLE_TYPE(TID, NULL),
	PERF_SAMPLE_TYPE(PERIOD, NULL),
	/* flags mostly set by default, but still have options */
	PERF_SAMPLE_TYPE(ID, "--sample-identifier"),
	PERF_SAMPLE_TYPE(CPU, "--sample-cpu"),
	PERF_SAMPLE_TYPE(TIME, "-T"),
	/* optional sample flags */
	PERF_SAMPLE_TYPE(ADDR, "-d"),
	PERF_SAMPLE_TYPE(DATA_SRC, "-d"),
	PERF_SAMPLE_TYPE(PHYS_ADDR, "--phys-data"),
	PERF_SAMPLE_TYPE(WEIGHT, "-W"),
	PERF_SAMPLE_TYPE(WEIGHT_STRUCT, "-W"),
	PERF_SAMPLE_TYPE(TRANSACTION, "--transaction"),
	PERF_SAMPLE_TYPE(CODE_PAGE_SIZE, "--code-page-size"),
	PERF_SAMPLE_TYPE(DATA_PAGE_SIZE, "--data-page-size"),
	PERF_SAMPLE_TYPE(CGROUP, "--all-cgroups"),
};

static int get_pinned_fd(const char *name);

static const struct perf_sample_info *get_sample_info(enum perf_bpf_filter_term type)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(sample_table); i++) {
		if (sample_table[i].type == type)
			return &sample_table[i];
	}
	return NULL;
}

static int check_sample_flags(struct evsel *evsel, struct perf_bpf_filter_expr *expr)
{
	const struct perf_sample_info *info;

	if (expr->term == PBF_TERM_UID || expr->term == PBF_TERM_GID ||
	    expr->term == PBF_TERM_LOCK_HELD) {
		/* Not dependent on the sample_type as computed from a BPF helper. */
		return 0;
	}

	if (evsel->core.attr.type == PERF_TYPE_TRACEPOINT) {
		if (expr->term == PBF_TERM_TID || expr->term == PBF_TERM_CPU ||
		    expr->term == PBF_TERM_TIME || expr->term == PBF_TERM_CGROUP)
			return 0;
		if (expr->op != PBF_OP_GROUP_BEGIN) {
			pr_err("Error: %s tracepoint event does not support BPF sample term %d\n",
			       evsel__name(evsel), expr->term);
			return -1;
		}
	}

	if (expr->term >= PBF_TERM_SAMPLE_START && expr->term <= PBF_TERM_SAMPLE_END &&
	    (evsel->core.attr.sample_type & (1 << (expr->term - PBF_TERM_SAMPLE_START))))
		return 0;

	if (expr->op == PBF_OP_GROUP_BEGIN) {
		struct perf_bpf_filter_expr *group;

		list_for_each_entry(group, &expr->groups, list) {
			if (check_sample_flags(evsel, group) < 0)
				return -1;
		}
		return 0;
	}

	info = get_sample_info(expr->term);
	if (info == NULL) {
		pr_err("Error: %s event does not have sample flags %d\n",
		       evsel__name(evsel), expr->term);
		return -1;
	}

	pr_err("Error: %s event does not have %s\n", evsel__name(evsel), info->name);
	if (info->option)
		pr_err(" Hint: please add %s option to perf record\n", info->option);
	return -1;
}

/*
 * Program groups for `lock_held(...)` BPF tracing hooks.
 *
 * When a `lock_held(...)` filter is specified, only the BPF tracing program
 * groups required for the requested lock(s) are autoloaded and attached.
 * If no `lock_held(...)` filter is present, none of these programs are loaded.
 */
enum lock_prog_group {
	LOCK_PROG_MUTEX         = 1U << 0,
	LOCK_PROG_RWSEM_READ    = 1U << 1,
	LOCK_PROG_RWSEM_WRITE   = 1U << 2,
	LOCK_PROG_RWSEM         = LOCK_PROG_RWSEM_READ | LOCK_PROG_RWSEM_WRITE,
	LOCK_PROG_SPIN          = 1U << 3,
	LOCK_PROG_RWLOCK_READ   = 1U << 4,
	LOCK_PROG_RWLOCK_WRITE  = 1U << 5,
	LOCK_PROG_RWLOCK        = LOCK_PROG_RWLOCK_READ | LOCK_PROG_RWLOCK_WRITE,
	LOCK_PROG_RTMUTEX       = 1U << 6,
	LOCK_PROG_SEM           = 1U << 7,
	LOCK_PROG_PERCPU_RWSEM  = 1U << 8,
	LOCK_PROG_SRCU_READ     = 1U << 9,
	LOCK_PROG_SRCU_WRITE    = 1U << 10,
	LOCK_PROG_SRCU          = LOCK_PROG_SRCU_READ | LOCK_PROG_SRCU_WRITE,
	LOCK_PROG_RCU_WRITE     = 1U << 11,
	LOCK_PROG_ALL           = 0xfffU & ~LOCK_PROG_SEM,
};

static unsigned int lock_flags_to_prog_group(unsigned int flags)
{
	if (flags & LCB_F_RCU)
		return (flags & LCB_F_WRITE) ? LOCK_PROG_RCU_WRITE : 0;
	if (flags & LCB_F_SRCU)
		return (flags & LCB_F_READ) ? LOCK_PROG_SRCU_READ : LOCK_PROG_SRCU_WRITE;
	if (flags & LCB_F_MUTEX)
		return LOCK_PROG_MUTEX;
	if (flags & LCB_F_RT)
		return LOCK_PROG_RTMUTEX;
	if (flags & LCB_F_PERCPU)
		return LOCK_PROG_PERCPU_RWSEM;
	if (flags == LCB_F_SPIN)
		return LOCK_PROG_SPIN;
	if (flags & LCB_F_SPIN)
		return (flags & LCB_F_READ) ? LOCK_PROG_RWLOCK_READ : LOCK_PROG_RWLOCK_WRITE;
	if (flags & LCB_F_READ)
		return LOCK_PROG_RWSEM_READ;
	if (flags & LCB_F_WRITE)
		return LOCK_PROG_RWSEM_WRITE;
	return LOCK_PROG_SEM;
}

struct lock_prog_desc {
	size_t prog_offset;
	const char *btf_func;
	unsigned int group;
};

#define LOCK_FPROG(field, func, grp) \
	{ offsetof(struct sample_filter_bpf, progs.field), func, grp }

/*
 * fentry/fexit programs tracking lock acquire and release in held_locks. Each
 * is only autoloaded by configure_lock_progs() when its group is needed.
 *
 * Note, a specific global mutex or rt_mutex symbol (e.g. cgroup_mutex) is
 * checked directly via its owner field and needs no hooks. The mutex hooks
 * are still needed when the mutex address isn't known ahead of time or many
 * mutexes match: lock type filters (lock_held(mutex)), hex addresses and
 * symbols of unknown lock type.
 */
static const struct lock_prog_desc lock_progs[] = {
	/* Mutex */
	LOCK_FPROG(fexit_mutex_lock, "mutex_lock", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_lock_nested, "mutex_lock_nested", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit__mutex_lock_nest_lock, "_mutex_lock_nest_lock", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_lock_io, "mutex_lock_io", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_lock_io_nested, "mutex_lock_io_nested", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_lock_interruptible, "mutex_lock_interruptible", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_lock_interruptible_nested, "mutex_lock_interruptible_nested",
		   LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_lock_killable, "mutex_lock_killable", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit__mutex_lock_killable, "_mutex_lock_killable", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit_mutex_trylock, "mutex_trylock", LOCK_PROG_MUTEX),
	LOCK_FPROG(fexit__mutex_trylock_nest_lock, "_mutex_trylock_nest_lock", LOCK_PROG_MUTEX),
	LOCK_FPROG(fentry_mutex_unlock, "mutex_unlock", LOCK_PROG_MUTEX),
	/* RW semaphore */
	LOCK_FPROG(fexit_down_read, "down_read", LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fexit_down_read_nested, "down_read_nested", LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fexit_down_read_interruptible, "down_read_interruptible", LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fexit_down_read_killable, "down_read_killable", LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fexit_down_read_killable_nested, "down_read_killable_nested",
		   LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fexit_down_read_trylock, "down_read_trylock", LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fexit_down_write, "down_write", LOCK_PROG_RWSEM_WRITE),
	LOCK_FPROG(fexit_down_write_nested, "down_write_nested", LOCK_PROG_RWSEM_WRITE),
	LOCK_FPROG(fexit__down_write_nest_lock, "_down_write_nest_lock", LOCK_PROG_RWSEM_WRITE),
	LOCK_FPROG(fexit_down_write_killable, "down_write_killable", LOCK_PROG_RWSEM_WRITE),
	LOCK_FPROG(fexit_down_write_killable_nested, "down_write_killable_nested",
		   LOCK_PROG_RWSEM_WRITE),
	LOCK_FPROG(fexit_down_write_trylock, "down_write_trylock", LOCK_PROG_RWSEM_WRITE),
	LOCK_FPROG(fexit_downgrade_write, "downgrade_write", LOCK_PROG_RWSEM),
	LOCK_FPROG(fentry_up_read, "up_read", LOCK_PROG_RWSEM_READ),
	LOCK_FPROG(fentry_up_write, "up_write", LOCK_PROG_RWSEM_WRITE),
	/* Spinlock */
	LOCK_FPROG(fexit_raw_spin_lock, "_raw_spin_lock", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_nested, "_raw_spin_lock_nested", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_nest_lock, "_raw_spin_lock_nest_lock", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_irq, "_raw_spin_lock_irq", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_irq_disable, "_raw_spin_lock_irq_disable", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_irqsave, "_raw_spin_lock_irqsave", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_irqsave_nested, "_raw_spin_lock_irqsave_nested",
		   LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_lock_bh, "_raw_spin_lock_bh", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_trylock, "_raw_spin_trylock", LOCK_PROG_SPIN),
	LOCK_FPROG(fexit_raw_spin_trylock_bh, "_raw_spin_trylock_bh", LOCK_PROG_SPIN),
	LOCK_FPROG(fentry_raw_spin_unlock, "_raw_spin_unlock", LOCK_PROG_SPIN),
	LOCK_FPROG(fentry_raw_spin_unlock_irq, "_raw_spin_unlock_irq", LOCK_PROG_SPIN),
	LOCK_FPROG(fentry_raw_spin_unlock_irq_enable, "_raw_spin_unlock_irq_enable",
		   LOCK_PROG_SPIN),
	LOCK_FPROG(fentry_raw_spin_unlock_irqrestore, "_raw_spin_unlock_irqrestore",
		   LOCK_PROG_SPIN),
	LOCK_FPROG(fentry_raw_spin_unlock_bh, "_raw_spin_unlock_bh", LOCK_PROG_SPIN),
	/* RWlock */
	LOCK_FPROG(fexit_raw_read_lock, "_raw_read_lock", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fexit_raw_read_lock_irq, "_raw_read_lock_irq", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fexit_raw_read_lock_irqsave, "_raw_read_lock_irqsave", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fexit_raw_read_lock_bh, "_raw_read_lock_bh", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fexit_raw_read_trylock, "_raw_read_trylock", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fentry_raw_read_unlock, "_raw_read_unlock", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fentry_raw_read_unlock_irq, "_raw_read_unlock_irq", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fentry_raw_read_unlock_irqrestore, "_raw_read_unlock_irqrestore",
		   LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fentry_raw_read_unlock_bh, "_raw_read_unlock_bh", LOCK_PROG_RWLOCK_READ),
	LOCK_FPROG(fexit_raw_write_lock, "_raw_write_lock", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fexit_raw_write_lock_nested, "_raw_write_lock_nested", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fexit_raw_write_lock_irq, "_raw_write_lock_irq", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fexit_raw_write_lock_irqsave, "_raw_write_lock_irqsave", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fexit_raw_write_lock_bh, "_raw_write_lock_bh", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fexit_raw_write_trylock, "_raw_write_trylock", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fentry_raw_write_unlock, "_raw_write_unlock", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fentry_raw_write_unlock_irq, "_raw_write_unlock_irq", LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fentry_raw_write_unlock_irqrestore, "_raw_write_unlock_irqrestore",
		   LOCK_PROG_RWLOCK_WRITE),
	LOCK_FPROG(fentry_raw_write_unlock_bh, "_raw_write_unlock_bh", LOCK_PROG_RWLOCK_WRITE),
	/* RT-Mutex */
	LOCK_FPROG(fexit_rt_mutex_lock, "rt_mutex_lock", LOCK_PROG_RTMUTEX),
	LOCK_FPROG(fexit_rt_mutex_lock_nested, "rt_mutex_lock_nested", LOCK_PROG_RTMUTEX),
	LOCK_FPROG(fexit__rt_mutex_lock_nest_lock, "_rt_mutex_lock_nest_lock", LOCK_PROG_RTMUTEX),
	LOCK_FPROG(fexit_rt_mutex_lock_interruptible, "rt_mutex_lock_interruptible",
		   LOCK_PROG_RTMUTEX),
	LOCK_FPROG(fexit_rt_mutex_lock_killable, "rt_mutex_lock_killable", LOCK_PROG_RTMUTEX),
	LOCK_FPROG(fexit_rt_mutex_trylock, "rt_mutex_trylock", LOCK_PROG_RTMUTEX),
	LOCK_FPROG(fentry_rt_mutex_unlock, "rt_mutex_unlock", LOCK_PROG_RTMUTEX),
	/* Semaphore */
	LOCK_FPROG(fexit_down, "down", LOCK_PROG_SEM),
	LOCK_FPROG(fexit_down_interruptible, "down_interruptible", LOCK_PROG_SEM),
	LOCK_FPROG(fexit_down_killable, "down_killable", LOCK_PROG_SEM),
	LOCK_FPROG(fexit_down_timeout, "down_timeout", LOCK_PROG_SEM),
	LOCK_FPROG(fexit_down_trylock, "down_trylock", LOCK_PROG_SEM),
	LOCK_FPROG(fentry_up, "up", LOCK_PROG_SEM),
	/* Percpu-RWsem */
	LOCK_FPROG(fexit_percpu_down_write, "percpu_down_write", LOCK_PROG_PERCPU_RWSEM),
	LOCK_FPROG(fentry_percpu_up_write, "percpu_up_write", LOCK_PROG_PERCPU_RWSEM),
	/* SRCU */
	LOCK_FPROG(fexit_srcu_read_lock, "__srcu_read_lock", LOCK_PROG_SRCU_READ),
	LOCK_FPROG(fentry_srcu_read_unlock, "__srcu_read_unlock", LOCK_PROG_SRCU_READ),
	LOCK_FPROG(fexit_srcu_read_lock_nmisafe, "__srcu_read_lock_nmisafe",
		   LOCK_PROG_SRCU_READ),
	LOCK_FPROG(fentry_srcu_read_unlock_nmisafe, "__srcu_read_unlock_nmisafe",
		   LOCK_PROG_SRCU_READ),
	LOCK_FPROG(fentry_synchronize_srcu, "synchronize_srcu", LOCK_PROG_SRCU_WRITE),
	LOCK_FPROG(fexit_synchronize_srcu, "synchronize_srcu", LOCK_PROG_SRCU_WRITE),
	LOCK_FPROG(fentry_synchronize_srcu_expedited, "synchronize_srcu_expedited",
		   LOCK_PROG_SRCU_WRITE),
	LOCK_FPROG(fexit_synchronize_srcu_expedited, "synchronize_srcu_expedited",
		   LOCK_PROG_SRCU_WRITE),
	LOCK_FPROG(fentry_srcu_barrier, "srcu_barrier", LOCK_PROG_SRCU_WRITE),
	LOCK_FPROG(fexit_srcu_barrier, "srcu_barrier", LOCK_PROG_SRCU_WRITE),
	/* RCU grace-period synchronize / barrier */
	LOCK_FPROG(fentry_synchronize_rcu, "synchronize_rcu", LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fexit_synchronize_rcu, "synchronize_rcu", LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fentry_synchronize_rcu_expedited, "synchronize_rcu_expedited",
		   LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fexit_synchronize_rcu_expedited, "synchronize_rcu_expedited",
		   LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fentry_synchronize_rcu_tasks, "synchronize_rcu_tasks", LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fexit_synchronize_rcu_tasks, "synchronize_rcu_tasks", LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fentry_rcu_barrier, "rcu_barrier", LOCK_PROG_RCU_WRITE),
	LOCK_FPROG(fexit_rcu_barrier, "rcu_barrier", LOCK_PROG_RCU_WRITE),
};

#undef LOCK_FPROG

static int split_lock_name_mode(const char *name, int expr_part,
				char *base_buf, size_t buf_sz,
				bool *has_amp, unsigned int *mode_out)
{
	const char *bare;
	size_t len;
	unsigned int expr_mode = expr_part & PBF_LOCK_MODE_MASK;
	unsigned int suffix_mode = 0;

	if (!name || !*name)
		return -EINVAL;

	*has_amp = (name[0] == '&');
	bare = *has_amp ? name + 1 : name;
	len = strlen(bare);
	if (len == 0)
		return -EINVAL;

	if (len > 2 && !strcmp(bare + len - 2, ":R")) {
		suffix_mode = PBF_LOCK_MODE_READ;
		len -= 2;
	} else if (len > 2 && !strcmp(bare + len - 2, ":W")) {
		suffix_mode = PBF_LOCK_MODE_WRITE;
		len -= 2;
	}

	if (len == 0 || len >= buf_sz)
		return -EINVAL;

	if (expr_mode && expr_mode != PBF_LOCK_MODE_ANY &&
	    suffix_mode && expr_mode != suffix_mode)
		return -EINVAL;

	memcpy(base_buf, bare, len);
	base_buf[len] = '\0';

	if (suffix_mode)
		*mode_out = suffix_mode;
	else if (expr_mode)
		*mode_out = expr_mode;
	else
		*mode_out = PBF_LOCK_MODE_ANY;

	return 0;
}

/*
 * Parse a lock type name or flags name (e.g. "mutex", "rwsem", "rwsem:R",
 * "spinlock", "percpu-rwsem").
 *
 * A lock type name may correspond to up to two flag combinations (e.g.
 * "rwsem" matches both `LCB_F_READ` and `LCB_F_WRITE`). These are packed
 * into `*encoded_pair` as `flag1 | (flag2 << 8)` (with 0xff if `flag2` is
 * unused) for O(1) lookup in BPF, and accumulated as a bitmask in `*type_mask`.
 */
static bool parse_lock_type_name(const char *name, unsigned int mode,
				 struct sample_filter_bpf *skel,
				 u64 *encoded_pair, unsigned int *prog_groups)
{
	bool found = false;
	u32 flag1 = 0xff, flag2 = 0xff;
	unsigned int groups = 0;
	const char *lookup = !strcmp(name, "pcpu-sem") ? "percpu-rwsem" : name;

	for (size_t i = 0; i < ARRAY_SIZE(lock_type_table); i++) {
		u32 f = lock_type_table[i].flags;
		bool is_read = (f & LCB_F_READ) != 0;

		if (strcmp(lock_type_table[i].lock_name, lookup) &&
		    strcmp(lock_type_table[i].flags_name, name))
			continue;

		/*
		 * percpu_down_read() / percpu_up_read() fast paths are inlined
		 * per-CPU counter increments without function entry points, so
		 * only writer holding (percpu_down_write / percpu_up_write) can
		 * be tracked for percpu-rwsem. rwlock-rt is also not hooked.
		 */
		if ((f & LCB_F_PERCPU) && is_read)
			continue;
		if ((f & LCB_F_RT) && (f & (LCB_F_READ | LCB_F_WRITE)))
			continue;
		if ((f & LCB_F_MUTEX) && (f & LCB_F_SPIN))
			continue;

		if (is_read && !(mode & PBF_LOCK_MODE_READ))
			continue;
		if (!is_read && !(mode & PBF_LOCK_MODE_WRITE))
			continue;

		if (!found)
			flag1 = f;
		else if (f != flag1)
			flag2 = f;
		if (skel && f < LCB_F_TYPE_MAX) {
			skel->bss->has_lock_type = 1;
			skel->bss->lock_type_filter[f] = 1;
		}
		groups |= lock_flags_to_prog_group(f);
		found = true;
	}

	if (!found)
		return false;

	if (encoded_pair)
		*encoded_pair = flag1 | ((u64)flag2 << 8);
	if (prog_groups)
		*prog_groups |= groups;
	return true;
}

struct lock_sym_cb_args {
	const char *name;
	u64 addr;
	bool in_text;
	bool in_data;
	bool found;
};

/*
 * Module symbols in /proc/kallsyms have a "\t[<module>]" suffix that
 * kallsyms__parse() includes in the name, so also match the name followed by
 * a tab.
 */
static bool kallsyms_name_match(const char *kname, const char *name)
{
	size_t n = strlen(name);

	return !strncmp(kname, name, n) && (kname[n] == '\0' || kname[n] == '\t');
}

static int find_lock_sym_cb(void *arg, const char *name, char type, u64 start)
{
	struct lock_sym_cb_args *args = arg;

	if (!strcmp(name, "_text") || !strcmp(name, "_stext") ||
	    !strcmp(name, "_sinittext")) {
		args->in_text = true;
		return 0;
	}
	if (!strcmp(name, "_etext") || !strcmp(name, "_einittext")) {
		args->in_text = false;
		return 0;
	}
	if (!strcmp(name, "_sdata") || !strcmp(name, "__bss_start")) {
		args->in_text = false;
		args->in_data = true;
		return 0;
	}
	if (!strcmp(name, "_edata") || !strcmp(name, "__bss_stop")) {
		args->in_data = false;
		return 0;
	}

	/*
	 * Ignore kernel text functions, module text functions, and
	 * absolute/undefined symbols. On CONFIG_LTO_CLANG kernels, vmlinux
	 * .data symbols between _sdata and _edata may have kallsyms type
	 * 'T'/'t', so allow 'T'/'t' within vmlinux data/bss (args->in_data),
	 * that is between _sdata.._edata and __bss_start..__bss_stop.
	 */
	if (args->in_text || type == 'A' || type == 'a' ||
	    type == 'U' || type == 'u' ||
	    (!args->in_data && kallsyms__is_function(type)))
		return 0;

	if (kallsyms_name_match(name, args->name)) {
		args->found = true;
		args->addr = start;
		if (start != 0)
			return 1;
	}
	return 0;
}

static int find_kernel_lock_sym(const char *name, u64 *addr)
{
	struct lock_sym_cb_args args = {
		.name = name,
	};
	const char *kallsyms_filename = "/proc/kallsyms";

	if (symbol_conf.kallsyms_name != NULL)
		kallsyms_filename = symbol_conf.kallsyms_name;

	if (kallsyms__parse(kallsyms_filename, &args, find_lock_sym_cb) < 0)
		return -ENOENT;

	if (!args.found)
		return -ENOENT;

	if (args.addr == 0) {
		pr_err("Error: Kernel symbol '%s' address is 0 (check permissions / kptr_restrict)\n",
		       name);
		return -EACCES;
	}

	*addr = args.addr;
	return 0;
}

static bool parse_lock_hex_addr(const char *str, u64 *addr)
{
	char *end;
	unsigned long long val;

	if (!str || !*str)
		return false;

	errno = 0;
	val = strtoull(str, &end, 16);
	if (*end != '\0' || errno != 0 || val == 0)
		return false;

	*addr = val;
	return true;
}

/*
 * Set up the NUMA zone parameters used by collect_lock_syms() to find each
 * zone's lock for lock_held(zone_lock). Returns a negative error if they
 * can't be determined, as the filter could then never match.
 */
static int init_numa_data(struct sample_filter_bpf *skel, struct btf *btf)
{
	u64 addr = 0;
	char *buf = NULL, *p;
	size_t len;
	long last = -1;
	int ret;

	ret = btf ? btf__find_by_name_kind(btf, "zone", BTF_KIND_STRUCT) : -ENOENT;
	if (ret >= 0)
		ret = btf__resolve_size(btf, ret);
	if (ret <= 0) {
		pr_err("Error: lock_held(zone_lock) requires struct zone in kernel BTF\n");
		return -EOPNOTSUPP;
	}
	skel->rodata->sizeof_zone = ret;

	/* !CONFIG_NUMA kernels have a single contig_page_data. */
	ret = find_kernel_lock_sym("contig_page_data", &addr);
	if (ret == 0) {
		skel->rodata->contig_page_data_addr = addr;
		return 0;
	}
	if (ret != -ENOENT)
		return ret;

	ret = find_kernel_lock_sym("node_data", &addr);
	if (ret < 0) {
		if (ret == -ENOENT)
			pr_err("Error: Cannot resolve contig_page_data or node_data for lock_held(zone_lock)\n");
		return ret;
	}
	skel->rodata->node_data_addr = addr;

	if (sysfs__read_str("devices/system/node/online", &buf, &len) < 0) {
		pr_err("Error: Cannot read online NUMA nodes for lock_held(zone_lock)\n");
		return -ENOENT;
	}
	p = buf;
	while (p && *p) {
		char *end;

		last = strtol(p, &end, 0);
		if (end == p)
			break;
		p = end;
		if (*p == ',' || *p == '-' || *p == '\n')
			p++;
	}
	free(buf);
	if (last < 0) {
		pr_err("Error: Cannot parse online NUMA nodes for lock_held(zone_lock)\n");
		return -EINVAL;
	}
	skel->rodata->nr_nodes = last + 1;
	return 0;
}

static bool btf_has_func(struct btf *btf, const char *name)
{
	return btf && name && btf__find_by_name_kind(btf, name, BTF_KIND_FUNC) > 0;
}

static unsigned int supported_lock_prog_groups(struct btf *btf)
{
	unsigned int supported = 0;

	if (!btf)
		return 0;

	if ((btf_has_func(btf, "mutex_lock") || btf_has_func(btf, "mutex_lock_nested")) &&
	    btf_has_func(btf, "mutex_unlock"))
		supported |= LOCK_PROG_MUTEX;

	if ((btf_has_func(btf, "down_read") || btf_has_func(btf, "down_read_nested")) &&
	    btf_has_func(btf, "up_read"))
		supported |= LOCK_PROG_RWSEM_READ;

	if ((btf_has_func(btf, "down_write") || btf_has_func(btf, "down_write_nested")) &&
	    btf_has_func(btf, "up_write"))
		supported |= LOCK_PROG_RWSEM_WRITE;

	/*
	 * Require both acquire and all unlock entry points in BTF so we never
	 * attach spinlock/rwlock acquire hooks when unlock functions are
	 * inlined (e.g. !CONFIG_UNINLINE_SPIN_UNLOCK or CONFIG_INLINE_*_UNLOCK).
	 */
	if ((btf_has_func(btf, "_raw_spin_lock") || btf_has_func(btf, "_raw_spin_lock_nested")) &&
	    btf_has_func(btf, "_raw_spin_unlock") &&
	    btf_has_func(btf, "_raw_spin_unlock_irq") &&
	    btf_has_func(btf, "_raw_spin_unlock_irqrestore") &&
	    btf_has_func(btf, "_raw_spin_unlock_bh"))
		supported |= LOCK_PROG_SPIN;

	if (btf_has_func(btf, "_raw_read_lock") &&
	    btf_has_func(btf, "_raw_read_unlock") &&
	    btf_has_func(btf, "_raw_read_unlock_irq") &&
	    btf_has_func(btf, "_raw_read_unlock_irqrestore") &&
	    btf_has_func(btf, "_raw_read_unlock_bh"))
		supported |= LOCK_PROG_RWLOCK_READ;

	if ((btf_has_func(btf, "_raw_write_lock") || btf_has_func(btf, "_raw_write_lock_nested")) &&
	    btf_has_func(btf, "_raw_write_unlock") &&
	    btf_has_func(btf, "_raw_write_unlock_irq") &&
	    btf_has_func(btf, "_raw_write_unlock_irqrestore") &&
	    btf_has_func(btf, "_raw_write_unlock_bh"))
		supported |= LOCK_PROG_RWLOCK_WRITE;

	if ((btf_has_func(btf, "rt_mutex_lock") || btf_has_func(btf, "rt_mutex_lock_nested")) &&
	    btf_has_func(btf, "rt_mutex_unlock"))
		supported |= LOCK_PROG_RTMUTEX;

	if (btf_has_func(btf, "down") && btf_has_func(btf, "up"))
		supported |= LOCK_PROG_SEM;

	if (btf_has_func(btf, "percpu_down_write") && btf_has_func(btf, "percpu_up_write"))
		supported |= LOCK_PROG_PERCPU_RWSEM;

	if ((btf_has_func(btf, "__srcu_read_lock") ||
	     btf_has_func(btf, "__srcu_read_lock_nmisafe")) &&
	    (btf_has_func(btf, "__srcu_read_unlock") ||
	     btf_has_func(btf, "__srcu_read_unlock_nmisafe")))
		supported |= LOCK_PROG_SRCU_READ;

	if (btf_has_func(btf, "synchronize_srcu"))
		supported |= LOCK_PROG_SRCU_WRITE;

	if (btf_has_func(btf, "synchronize_rcu"))
		supported |= LOCK_PROG_RCU_WRITE;

	return supported;
}

/*
 * Enable or disable autoload for each lock-tracking BPF program in the
 * skeleton before `sample_filter_bpf__load()` is called.
 *
 * Each program is enabled only if its group is in `needed_groups` and its
 * target kernel function or tracepoint exists in the running kernel's BTF.
 */
static int configure_lock_progs(struct sample_filter_bpf *skel, struct btf *btf,
				unsigned int needed_groups,
				unsigned int required_groups,
				bool needs_lock_syms, bool needs_slab_iter,
				bool is_tracepoint)
{
	unsigned int supported_groups = supported_lock_prog_groups(btf);
	unsigned int enabled_progs = 0;
	bool has_slab_iter = needs_slab_iter && btf &&
			     btf__find_by_name_kind(btf, "bpf_iter__kmem_cache",
						    BTF_KIND_STRUCT) > 0;

	bpf_program__set_autoload(skel->progs.perf_sample_filter, !is_tracepoint);
	bpf_program__set_autoload(skel->progs.perf_tp_sample_filter, is_tracepoint);

	if ((required_groups & supported_groups) != required_groups ||
	    (needed_groups && !(needed_groups & supported_groups))) {
		pr_err("Error: Kernel BTF lacks required lock/unlock tracing entry points\n");
		return -ENOTSUP;
	}

	needed_groups &= supported_groups;
	if (skel)
		skel->bss->track_rwsem_read = !!(needed_groups & LOCK_PROG_RWSEM_READ);

	for (size_t i = 0; i < ARRAY_SIZE(lock_progs); i++) {
		struct bpf_program **progp = (void *)skel + lock_progs[i].prog_offset;
		struct bpf_program *prog = *progp;
		bool enable = false;

		if ((needed_groups & lock_progs[i].group) && btf &&
		    lock_progs[i].btf_func) {
			if (btf__find_by_name_kind(btf, lock_progs[i].btf_func,
						   BTF_KIND_FUNC) > 0)
				enable = true;
		}

		if (enable)
			enabled_progs++;
		bpf_program__set_autoload(prog, enable);
	}

	bpf_program__set_autoload(skel->progs.collect_lock_syms, needs_lock_syms);
	bpf_program__set_autoload(skel->progs.slab_cache_iter, has_slab_iter);

	if (needed_groups && !enabled_progs) {
		pr_err("Error: Kernel BTF lacks required lock tracing entry points\n");
		return -ENOTSUP;
	}
	return 0;
}

/* Kind of lock a global/static kernel lock symbol refers to. */
enum lock_sym_class {
	LOCK_SYM_UNKNOWN,
	LOCK_SYM_MUTEX,
	LOCK_SYM_RTMUTEX,
	LOCK_SYM_RWSEM,
	LOCK_SYM_PERCPU_RWSEM,
	LOCK_SYM_SEM,
	/* A "*sem" symbol that may be a struct semaphore or struct rw_semaphore. */
	LOCK_SYM_SEM_OR_RWSEM,
	LOCK_SYM_SPIN,
	LOCK_SYM_RWLOCK,
	LOCK_SYM_SRCU,
};

/*
 * DEFINE_PERCPU_RWSEM() and DEFINE_STATIC_PERCPU_RWSEM() define a per-CPU
 * __percpu_rwsem_rc_<name> variable, which (as a per-CPU variable) is always
 * present in vmlinux BTF.
 */
static bool is_percpu_rwsem_sym(struct btf *btf, const char *name)
{
	char rc_name[160];

	if (str_ends_with(name, "percpu_rwsem") ||
	    str_ends_with(name, "pcpu_rwsem"))
		return true;

	if (!btf)
		return false;

	snprintf(rc_name, sizeof(rc_name), "__percpu_rwsem_rc_%s", name);
	return btf__find_by_name_kind(btf, rc_name, BTF_KIND_VAR) > 0;
}

/*
 * Classify a lock symbol by the type of its BTF variable. Global variables
 * are only present in vmlinux BTF when pahole encodes them
 * (--btf_features=global_var), otherwise LOCK_SYM_UNKNOWN is returned.
 */
static enum lock_sym_class btf_lock_sym_class(struct btf *btf, const char *name)
{
	const struct btf_type *t;
	s32 id;

	if (!btf)
		return LOCK_SYM_UNKNOWN;

	id = btf__find_by_name_kind(btf, name, BTF_KIND_VAR);
	if (id <= 0)
		return LOCK_SYM_UNKNOWN;

	t = btf__type_by_id(btf, id);
	while (t) {
		const char *tname;

		t = btf__type_by_id(btf, t->type);
		if (!t)
			break;
		tname = btf__name_by_offset(btf, t->name_off) ?: "";
		if (btf_is_typedef(t)) {
			if (!strcmp(tname, "spinlock_t") || !strcmp(tname, "raw_spinlock_t"))
				return LOCK_SYM_SPIN;
			if (!strcmp(tname, "rwlock_t"))
				return LOCK_SYM_RWLOCK;
			continue;
		}
		if (btf_is_mod(t))
			continue;
		if (!btf_is_struct(t))
			break;
		if (!strcmp(tname, "mutex"))
			return LOCK_SYM_MUTEX;
		if (!strcmp(tname, "rt_mutex"))
			return LOCK_SYM_RTMUTEX;
		if (!strcmp(tname, "rw_semaphore"))
			return LOCK_SYM_RWSEM;
		if (!strcmp(tname, "percpu_rw_semaphore"))
			return LOCK_SYM_PERCPU_RWSEM;
		if (!strcmp(tname, "semaphore"))
			return LOCK_SYM_SEM;
		if (!strcmp(tname, "spinlock") || !strcmp(tname, "raw_spinlock"))
			return LOCK_SYM_SPIN;
		if (!strcmp(tname, "srcu_struct"))
			return LOCK_SYM_SRCU;
		break;
	}
	return LOCK_SYM_UNKNOWN;
}

/*
 * Classify a global/static kernel lock symbol, preferring BTF type
 * information and falling back to the symbol's name suffix. Used both when
 * pre-scanning filters (to select which lock tracing programs to load) and
 * when resolving them, so the two always agree.
 */
static enum lock_sym_class classify_lock_sym(struct btf *btf, const char *name)
{
	enum lock_sym_class cls;

	if (is_percpu_rwsem_sym(btf, name))
		return LOCK_SYM_PERCPU_RWSEM;

	cls = btf_lock_sym_class(btf, name);
	if (cls != LOCK_SYM_UNKNOWN)
		return cls;

	if (str_ends_with(name, "rt_mutex") || str_ends_with(name, "rtmutex"))
		return LOCK_SYM_RTMUTEX;
	if (str_ends_with(name, "mutex"))
		return LOCK_SYM_MUTEX;
	if (str_ends_with(name, "rwsem"))
		return LOCK_SYM_RWSEM;
	if (str_ends_with(name, "spinlock"))
		return LOCK_SYM_SPIN;
	if (str_ends_with(name, "rwlock"))
		return LOCK_SYM_RWLOCK;
	if (str_ends_with(name, "srcu"))
		return LOCK_SYM_SRCU;
	/*
	 * Both counting semaphores (e.g. console_sem) and rw_semaphores (e.g.
	 * namespace_sem, uts_sem) commonly use a "_sem" suffix.
	 */
	if (str_ends_with(name, "sem"))
		return LOCK_SYM_SEM_OR_RWSEM;
	return LOCK_SYM_UNKNOWN;
}

/*
 * Pre-scan a single filter expression prior to loading the BPF skeleton in
 * order to determine which BPF maps need to be sized and which lock tracing
 * program groups need to be autoloaded.
 */
static void prescan_one_lock_expr(struct perf_bpf_filter_expr *expr,
				  struct btf **btf,
				  bool *has_lock_filter,
				  unsigned int *prog_groups,
				  unsigned int *required_groups,
				  bool *needs_lock_syms,
				  bool *needs_zone_data,
				  bool *needs_slab_iter)
{
	char base[128];
	bool has_amp;
	unsigned int mode, groups = 0;
	u64 dummy;

	if (expr->term != PBF_TERM_LOCK_HELD || !expr->lock_name)
		return;

	if (!*has_lock_filter) {
		*has_lock_filter = true;
		/* Load vmlinux BTF on the first lock filter to classify locks. */
		*btf = btf__load_vmlinux_btf();
		if (libbpf_get_error(*btf))
			*btf = NULL;
	}
	if (split_lock_name_mode(expr->lock_name, expr->part, base,
				 sizeof(base), &has_amp, &mode) < 0)
		return;

	/* Leading '&' is reserved for slab cache locks (e.g. '&dentry'). */
	if (has_amp) {
		*needs_slab_iter = true;
		*prog_groups |= LOCK_PROG_ALL;
		return;
	}

	if (!strcmp(base, "mmap_lock") || !strcmp(base, "mmap_sem")) {
		/*
		 * Write ownership of mm->mmap_lock is inspected directly via
		 * is_rwsem_writer_owner() without tracing hooks; only reader
		 * tracking requires LOCK_PROG_RWSEM_READ.
		 */
		if (mode & PBF_LOCK_MODE_READ) {
			*prog_groups |= LOCK_PROG_RWSEM_READ;
			*required_groups |= LOCK_PROG_RWSEM_READ;
		}
		return;
	}
	if (!strcmp(base, "siglock")) {
		*prog_groups |= LOCK_PROG_SPIN;
		*required_groups |= LOCK_PROG_SPIN;
		return;
	}
	if (!strcmp(base, "rq_lock") || !strcmp(base, "zone_lock")) {
		*prog_groups |= LOCK_PROG_SPIN;
		*required_groups |= LOCK_PROG_SPIN;
		*needs_lock_syms = true;
		/* Only zone_lock needs NUMA zone data from kallsyms/sysfs. */
		if (!strcmp(base, "zone_lock"))
			*needs_zone_data = true;
		return;
	}
	if (!strcmp(base, "rcu")) {
		if (mode & PBF_LOCK_MODE_WRITE) {
			*prog_groups |= LOCK_PROG_RCU_WRITE;
			*required_groups |= LOCK_PROG_RCU_WRITE;
		}
		return;
	}
	if (!strcmp(base, "rcu_read_lock") ||
	    !strcmp(base, "rcu-trace") || !strcmp(base, "rcu_trace") ||
	    !strcmp(base, "rcu_read_lock_trace")) {
		/* Inspected directly on task_struct; no tracing hooks needed. */
		return;
	}
	if (parse_lock_type_name(base, mode, NULL, NULL, &groups)) {
		*prog_groups |= groups;
		*required_groups |= groups;
		return;
	}

	if (parse_lock_hex_addr(base, &dummy)) {
		*prog_groups |= LOCK_PROG_ALL;
		return;
	}

	switch (classify_lock_sym(*btf, base)) {
	case LOCK_SYM_MUTEX:
	case LOCK_SYM_RTMUTEX:
		/* Inspected directly via lock->owner; no tracing hooks needed. */
		return;
	case LOCK_SYM_PERCPU_RWSEM:
		*prog_groups |= LOCK_PROG_PERCPU_RWSEM;
		*required_groups |= LOCK_PROG_PERCPU_RWSEM;
		return;
	case LOCK_SYM_RWSEM:
		if (mode & PBF_LOCK_MODE_READ)
			groups |= LOCK_PROG_RWSEM_READ;
		if (mode & PBF_LOCK_MODE_WRITE)
			groups |= LOCK_PROG_RWSEM_WRITE;
		*prog_groups |= groups;
		*required_groups |= groups;
		return;
	case LOCK_SYM_SEM:
		*prog_groups |= LOCK_PROG_SEM;
		*required_groups |= LOCK_PROG_SEM;
		return;
	case LOCK_SYM_SEM_OR_RWSEM:
		/* Hook both semaphore and rw_semaphore entry points. */
		groups = LOCK_PROG_SEM;
		if (mode & PBF_LOCK_MODE_READ)
			groups |= LOCK_PROG_RWSEM_READ;
		if (mode & PBF_LOCK_MODE_WRITE)
			groups |= LOCK_PROG_RWSEM_WRITE;
		*prog_groups |= groups;
		return;
	case LOCK_SYM_SPIN:
		*prog_groups |= LOCK_PROG_SPIN;
		*required_groups |= LOCK_PROG_SPIN;
		return;
	case LOCK_SYM_RWLOCK:
		if (mode & PBF_LOCK_MODE_READ)
			groups |= LOCK_PROG_RWLOCK_READ;
		if (mode & PBF_LOCK_MODE_WRITE)
			groups |= LOCK_PROG_RWLOCK_WRITE;
		*prog_groups |= groups;
		*required_groups |= groups;
		return;
	case LOCK_SYM_SRCU:
		if (mode & PBF_LOCK_MODE_READ)
			groups |= LOCK_PROG_SRCU_READ;
		if (mode & PBF_LOCK_MODE_WRITE)
			groups |= LOCK_PROG_SRCU_WRITE;
		*prog_groups |= groups;
		*required_groups |= groups;
		return;
	case LOCK_SYM_UNKNOWN:
	default:
		*prog_groups |= LOCK_PROG_ALL;
		return;
	}
}

/*
 * Pre-scan the filters of evsel for lock_held() expressions. On finding the
 * first one, *btf is set to the loaded vmlinux BTF (or NULL on failure) for
 * the caller to free.
 */
static void prescan_lock_filters(struct evsel *evsel, struct btf **btf,
				 bool *has_lock_filter,
				 unsigned int *prog_groups,
				 unsigned int *required_groups,
				 bool *needs_lock_syms,
				 bool *needs_zone_data,
				 bool *needs_slab_iter)
{
	struct perf_bpf_filter_expr *expr, *group;

	*btf = NULL;
	*has_lock_filter = false;
	*prog_groups = 0;
	*required_groups = 0;
	*needs_lock_syms = false;
	*needs_zone_data = false;
	*needs_slab_iter = false;

	list_for_each_entry(expr, &evsel->bpf_filters, list) {
		prescan_one_lock_expr(expr, btf, has_lock_filter, prog_groups,
				      required_groups, needs_lock_syms,
				      needs_zone_data, needs_slab_iter);
		if (expr->op == PBF_OP_GROUP_BEGIN) {
			list_for_each_entry(group, &expr->groups, list) {
				prescan_one_lock_expr(group, btf, has_lock_filter,
						      prog_groups, required_groups,
						      needs_lock_syms, needs_zone_data,
						      needs_slab_iter);
			}
		}
	}
}

static void run_slab_cache_iter(struct sample_filter_bpf *skel)
{
	struct bpf_link *link;
	int fd;
	char buf[256];

	if (!bpf_program__autoload(skel->progs.slab_cache_iter))
		return;

	link = bpf_program__attach_iter(skel->progs.slab_cache_iter, NULL);
	if (!link || IS_ERR(link)) {
		pr_debug("cannot attach slab cache iter\n");
		return;
	}

	fd = bpf_iter_create(bpf_link__fd(link));
	if (fd >= 0) {
		while (read(fd, buf, sizeof(buf)) > 0)
			continue;
		close(fd);
	}

	bpf_link__destroy(link);
}

static bool find_slab_cache(struct sample_filter_bpf *skel, const char *name,
			    u64 *kmem_cache_addr)
{
	int cache_fd;
	u64 key, *prev_key = NULL;

	if (!skel || !bpf_program__autoload(skel->progs.slab_cache_iter))
		return false;

	cache_fd = bpf_map__fd(skel->maps.slab_caches);
	while (!bpf_map_get_next_key(cache_fd, prev_key, &key)) {
		struct slab_cache_data data;

		if (bpf_map_lookup_elem(cache_fd, &key, &data) < 0)
			break;

		if (!strcmp(data.name, name)) {
			*kmem_cache_addr = key;
			return true;
		}
		prev_key = &key;
	}
	return false;
}

static int normalize_lock_expr_op(const struct perf_bpf_filter_expr *expr,
				  enum perf_bpf_filter_op *op_out)
{
	switch (expr->op) {
	case PBF_OP_EQ:
		if (expr->val == 1) {
			*op_out = PBF_OP_EQ;
			return 0;
		}
		if (expr->val == 0) {
			*op_out = PBF_OP_NEQ;
			return 0;
		}
		break;
	case PBF_OP_NEQ:
		if (expr->val == 0) {
			*op_out = PBF_OP_EQ;
			return 0;
		}
		if (expr->val == 1) {
			*op_out = PBF_OP_NEQ;
			return 0;
		}
		break;
	case PBF_OP_GT:
		if (expr->val == 0) {
			*op_out = PBF_OP_EQ;
			return 0;
		}
		break;
	case PBF_OP_GE:
		if (expr->val == 1) {
			*op_out = PBF_OP_EQ;
			return 0;
		}
		break;
	case PBF_OP_LT:
		if (expr->val == 1) {
			*op_out = PBF_OP_NEQ;
			return 0;
		}
		break;
	case PBF_OP_LE:
		if (expr->val == 0) {
			*op_out = PBF_OP_NEQ;
			return 0;
		}
		break;
	case PBF_OP_AND:
		if (expr->val & 1) {
			*op_out = PBF_OP_EQ;
			return 0;
		}
		break;
	case PBF_OP_GROUP_BEGIN:
	case PBF_OP_GROUP_END:
	case PBF_OP_DONE:
	default:
		break;
	}
	pr_err("Error: Invalid comparison for boolean lock_held(%s) predicate\n",
	       expr->lock_name ?: "");
	return -EINVAL;
}

static u64 rcu_min_depth(struct evsel *evsel)
{
	/*
	 * Non-sleepable BPF sample filter programs always run under at least
	 * one kernel rcu_read_lock():
	 * - PERF_TYPE_PERF_EVENT: bpf_overflow_handler() takes rcu_read_lock()
	 *   (and perf_swevent_event() takes an outer rcu_read_lock() for
	 *   non-timer PERF_TYPE_SOFTWARE events, giving depth 2).
	 * - Standard tracepoints: trace_call_bpf() takes rcu_read_lock().
	 * - Faultable syscall tracepoints: trace_call_bpf_faultable() invokes
	 *   bpf_prog_run_array_sleepable(), which takes guard(rcu)() for
	 *   non-sleepable programs (!prog->sleepable) such as
	 *   perf_sample_filter_tp.
	 */
	if (evsel && evsel->core.attr.type == PERF_TYPE_SOFTWARE &&
	    evsel->core.attr.config != PERF_COUNT_SW_CPU_CLOCK &&
	    evsel->core.attr.config != PERF_COUNT_SW_TASK_CLOCK)
		return 2;
	return 1;
}

static u64 rcu_trace_min_depth(struct evsel *evsel, struct btf *btf)
{
	const char *ev_name;

	/*
	 * Only PERF_TYPE_PERF_EVENT and PERF_TYPE_TRACEPOINT events can attach
	 * sample_filter.bpf.c (kprobes and uprobes require BPF_PROG_TYPE_KPROBE
	 * in __perf_event_set_bpf_prog()).
	 *
	 * For syscall tracepoints:
	 * - raw_syscalls:sys_enter and raw_syscalls:sys_exit are defined with
	 *   TRACE_EVENT_SYSCALL(), whose __do_trace_sys_enter/exit wrapper
	 *   takes guard(rcu_tasks_trace)() (depth 1) before perf_trace_buf
	 *   submission calls trace_call_bpf().
	 * - syscalls:sys_enter_* and syscalls:sys_exit_* register
	 *   perf_syscall_enter/exit on the raw sys_enter/sys_exit tracepoints
	 *   (1st guard(rcu_tasks_trace)()) and, on kernels with
	 *   trace_call_bpf_faultable(), acquire a 2nd guard(rcu_tasks_trace)()
	 *   in trace_call_bpf_faultable() (depth 2).
	 */
	if (evsel && evsel->core.attr.type == PERF_TYPE_TRACEPOINT) {
		ev_name = evsel__name(evsel);
		if (!ev_name)
			return 0;
		if (strstarts(ev_name, "raw_syscalls:"))
			return 1;
		if (strstarts(ev_name, "syscalls:")) {
			if (!btf ||
			    btf__find_by_name_kind(btf, "trace_call_bpf_faultable",
						   BTF_KIND_FUNC) > 0)
				return 2;
			return 1;
		}
	}
	return 0;
}

static bool btf_struct_has_field(const struct btf *btf, s32 type_id,
				 const char *field_name)
{
	const struct btf_type *t;
	const struct btf_member *m;
	u16 i, vlen;

	type_id = btf__resolve_type(btf, type_id);
	if (type_id < 0)
		return false;

	t = btf__type_by_id(btf, type_id);
	if (!t || (!btf_is_struct(t) && !btf_is_union(t)))
		return false;

	m = btf_members(t);
	vlen = btf_vlen(t);
	for (i = 0; i < vlen; i++, m++) {
		const char *name = btf__name_by_offset(btf, m->name_off);

		if (name && *name) {
			if (!strcmp(name, field_name))
				return true;
		} else if (btf_struct_has_field(btf, m->type, field_name)) {
			return true;
		}
	}
	return false;
}

static bool btf_has_task_field(struct btf *btf, const char *field_name)
{
	s32 id;

	if (!btf)
		return false;

	id = btf__find_by_name_kind(btf, "task_struct", BTF_KIND_STRUCT);
	if (id < 0)
		return false;

	return btf_struct_has_field(btf, id, field_name);
}

/*
 * Resolve a `lock_held(<name>)` filter expression into `entry->op`,
 * `entry->part` (`enum perf_bpf_lock_target_kind`), and `entry->value`,
 * and populate the corresponding BPF filter maps and BSS control flags.
 *
 * Resolution order:
 * 1. Slab cache name (when prefixed with '&', e.g. `&dentry`).
 * 2. Well-known per-process / semi-global / RCU locks: `mmap_lock`, `siglock`,
 *    `rq_lock`, `zone_lock`, `rcu`, `rcu-trace`.
 * 3. Lock types / flags: `mutex`, `spinlock`, `rwsem`, `rwsem:R`, `rwsem:W`,
 *    `rwlock`, `percpu-rwsem`, `srcu`, `semaphore`, etc.
 * 4. Hexadecimal lock address.
 * 5. Global/static kernel lock symbol in kallsyms (e.g. `cgroup_mutex`).
 */
static int resolve_lock_expr(struct evsel *evsel, struct sample_filter_bpf *skel,
			     struct btf *btf, struct perf_bpf_filter_expr *expr,
			     struct perf_bpf_filter_entry *entry)
{
	const char *name = expr->lock_name;
	char base[128];
	bool has_amp;
	unsigned int mode;
	u64 addr = 0, encoded_pair = 0;
	u8 one = 1;
	int ret;

	ret = normalize_lock_expr_op(expr, &entry->op);
	if (ret < 0)
		return ret;

	if (split_lock_name_mode(name, expr->part, base, sizeof(base),
				 &has_amp, &mode) < 0) {
		pr_err("Error: Invalid kernel lock filter '%s'\n", name ?: "");
		return -EINVAL;
	}

	if (has_amp) {
		if (find_slab_cache(skel, base, &addr)) {
			int fd = bpf_map__fd(skel->maps.slab_filter);

			entry->part = PBF_LOCK_SLAB | mode;
			entry->value = addr;
			bpf_map_update_elem(fd, &addr, &one, BPF_ANY);
			skel->bss->has_lock_slab = 1;
			return 0;
		}
		pr_err("Error: Cannot resolve slab cache '%s'\n", name);
		return -EINVAL;
	}

	if (!strcmp(base, "mmap_lock") || !strcmp(base, "mmap_sem")) {
		entry->part = PBF_LOCK_MMAP | mode;
		entry->value = 0;
		if (skel && (mode & PBF_LOCK_MODE_READ))
			skel->bss->has_mmap_lock = 1;
		return 0;
	}

	if (!strcmp(base, "siglock")) {
		if (!(mode & PBF_LOCK_MODE_WRITE)) {
			pr_err("Error: Lock '%s' is exclusive and does not support read/shared mode\n",
			       name);
			return -EINVAL;
		}
		entry->part = PBF_LOCK_SIGHAND | mode;
		entry->value = 0;
		if (skel)
			skel->bss->has_siglock = 1;
		return 0;
	}

	if (!strcmp(base, "rq_lock")) {
		if (!(mode & PBF_LOCK_MODE_WRITE)) {
			pr_err("Error: Lock '%s' is exclusive and does not support read/shared mode\n",
			       name);
			return -EINVAL;
		}
		entry->part = PBF_LOCK_CLASS | mode;
		entry->value = LOCK_CLASS_RQLOCK;
		if (skel)
			skel->bss->has_lock_class = 1;
		return 0;
	}

	if (!strcmp(base, "zone_lock")) {
		if (!(mode & PBF_LOCK_MODE_WRITE)) {
			pr_err("Error: Lock '%s' is exclusive and does not support read/shared mode\n",
			       name);
			return -EINVAL;
		}
		entry->part = PBF_LOCK_CLASS | mode;
		entry->value = LOCK_CLASS_ZONE_LOCK;
		if (skel)
			skel->bss->has_lock_class = 1;
		return 0;
	}

	if (!strcmp(base, "rcu_read_lock")) {
		if (mode == PBF_LOCK_MODE_WRITE) {
			pr_err("Error: Lock '%s' only supports read/shared mode\n", name);
			return -EINVAL;
		}
		if (btf && !btf_has_task_field(btf, "rcu_read_lock_nesting")) {
			pr_err("Error: lock_held(rcu) requires CONFIG_PREEMPT_RCU\n");
			return -EOPNOTSUPP;
		}
		entry->part = PBF_LOCK_RCU | PBF_LOCK_MODE_READ;
		entry->value = rcu_min_depth(evsel);
		return 0;
	}

	if (!strcmp(base, "rcu")) {
		if ((mode & PBF_LOCK_MODE_READ) && btf &&
		    !btf_has_task_field(btf, "rcu_read_lock_nesting")) {
			pr_err("Error: lock_held(rcu) requires CONFIG_PREEMPT_RCU\n");
			return -EOPNOTSUPP;
		}
		entry->part = PBF_LOCK_RCU | mode;
		entry->value = rcu_min_depth(evsel);
		if ((mode & PBF_LOCK_MODE_WRITE) && skel)
			skel->bss->has_rcu_lock = 1;
		return 0;
	}

	if (!strcmp(base, "rcu-trace") || !strcmp(base, "rcu_trace") ||
	    !strcmp(base, "rcu_read_lock_trace")) {
		if (!(mode & PBF_LOCK_MODE_READ) || mode == PBF_LOCK_MODE_WRITE) {
			pr_err("Error: Lock '%s' only supports read/shared mode\n", name);
			return -EINVAL;
		}
		if (btf && !btf_has_task_field(btf, "trc_reader_nesting")) {
			pr_err("Error: lock_held(rcu-trace) requires CONFIG_TASKS_TRACE_RCU\n");
			return -EOPNOTSUPP;
		}
		entry->part = PBF_LOCK_RCU_TRACE | PBF_LOCK_MODE_READ;
		entry->value = rcu_trace_min_depth(evsel, btf);
		return 0;
	}

	if (parse_lock_type_name(base, mode, skel, &encoded_pair, NULL)) {
		entry->part = PBF_LOCK_TYPE | mode;
		entry->value = encoded_pair;
		return 0;
	}

	if (parse_lock_type_name(base, PBF_LOCK_MODE_ANY, NULL, NULL, NULL)) {
		pr_err("Error: Lock type '%s' does not support the requested read/write mode\n",
		       name);
		return -EINVAL;
	}

	if (parse_lock_hex_addr(base, &addr)) {
		entry->part = PBF_LOCK_ADDR | mode;
		entry->value = addr;
		if (skel) {
			int fd = bpf_map__fd(skel->maps.lock_addr_filter);

			bpf_map_update_elem(fd, &addr, &one, BPF_ANY);
			skel->bss->has_lock_addr = 1;
		}
		return 0;
	}

	if (btf_has_func(btf, base)) {
		pr_err("Error: '%s' is a kernel function, not a lock\n", name);
		return -EINVAL;
	}

	ret = find_kernel_lock_sym(base, &addr);
	if (ret == 0) {
		unsigned int direct_flag = 0;
		bool exclusive = false;

		switch (classify_lock_sym(btf, base)) {
		case LOCK_SYM_RTMUTEX:
			direct_flag = PBF_LOCK_DIRECT_RTMUTEX;
			exclusive = true;
			break;
		case LOCK_SYM_MUTEX:
			direct_flag = PBF_LOCK_DIRECT_MUTEX;
			exclusive = true;
			break;
		case LOCK_SYM_RWSEM:
			direct_flag = PBF_LOCK_DIRECT_RWSEM;
			break;
		case LOCK_SYM_PERCPU_RWSEM:
		case LOCK_SYM_SEM:
		case LOCK_SYM_SPIN:
			exclusive = true;
			break;
		case LOCK_SYM_SEM_OR_RWSEM:
		case LOCK_SYM_RWLOCK:
		case LOCK_SYM_SRCU:
		case LOCK_SYM_UNKNOWN:
		default:
			break;
		}

		if (exclusive && !(mode & PBF_LOCK_MODE_WRITE)) {
			pr_err("Error: Lock '%s' is exclusive and does not support read/shared mode\n",
			       name);
			return -EINVAL;
		}

		entry->part = PBF_LOCK_ADDR | mode | direct_flag;
		entry->value = addr;
		if (skel && direct_flag != PBF_LOCK_DIRECT_MUTEX &&
		    direct_flag != PBF_LOCK_DIRECT_RTMUTEX) {
			int fd = bpf_map__fd(skel->maps.lock_addr_filter);

			bpf_map_update_elem(fd, &addr, &one, BPF_ANY);
			skel->bss->has_lock_addr = 1;
		}
		return 0;
	}
	if (ret == -EACCES)
		return ret;

	pr_err("Error: Cannot resolve kernel lock '%s'\n", name);
	return -EINVAL;
}

static int get_filter_entries(struct evsel *evsel, struct sample_filter_bpf *skel,
			      struct btf *btf, struct perf_bpf_filter_entry *entry)
{
	int i = 0, ret;
	struct perf_bpf_filter_expr *expr;

	list_for_each_entry(expr, &evsel->bpf_filters, list) {
		if (check_sample_flags(evsel, expr) < 0)
			return -EINVAL;

		if (i == MAX_FILTERS)
			return -E2BIG;

		entry[i].op = expr->op;
		entry[i].part = expr->part;
		entry[i].term = expr->term;
		entry[i].value = expr->val;
		if (expr->term == PBF_TERM_LOCK_HELD) {
			ret = resolve_lock_expr(evsel, skel, btf, expr, &entry[i]);
			if (ret < 0)
				return ret;
		}
		i++;

		if (expr->op == PBF_OP_GROUP_BEGIN) {
			struct perf_bpf_filter_expr *group;

			list_for_each_entry(group, &expr->groups, list) {
				if (i == MAX_FILTERS)
					return -E2BIG;

				entry[i].op = group->op;
				entry[i].part = group->part;
				entry[i].term = group->term;
				entry[i].value = group->val;
				if (group->term == PBF_TERM_LOCK_HELD) {
					ret = resolve_lock_expr(evsel, skel, btf, group, &entry[i]);
					if (ret < 0)
						return ret;
				}
				i++;
			}

			if (i == MAX_FILTERS)
				return -E2BIG;

			entry[i].op = PBF_OP_GROUP_END;
			i++;
		}
	}

	if (i < MAX_FILTERS) {
		/* to terminate the loop early */
		entry[i].op = PBF_OP_DONE;
		i++;
	}
	return 0;
}

/*
 * The event might be closed already so we cannot get the list of ids using FD
 * like in create_event_hash() below, let's iterate the event_hash map and
 * delete all entries that have the event id as a key.
 */
static void destroy_event_hash(u64 event_id)
{
	int fd;
	u64 key, *prev_key = NULL;
	int num = 0, alloced = 32;
	u64 *ids = calloc(alloced, sizeof(*ids));

	if (ids == NULL)
		return;

	fd = get_pinned_fd("event_hash");
	if (fd < 0) {
		pr_debug("cannot get fd for 'event_hash' map\n");
		free(ids);
		return;
	}

	/* Iterate the whole map to collect keys for the event id. */
	while (!bpf_map_get_next_key(fd, prev_key, &key)) {
		u64 id;

		if (bpf_map_lookup_elem(fd, &key, &id) == 0 && id == event_id) {
			if (num == alloced) {
				void *tmp;

				alloced *= 2;
				tmp = realloc(ids, alloced * sizeof(*ids));
				if (tmp == NULL)
					break;

				ids = tmp;
			}
			ids[num++] = key;
		}

		prev_key = &key;
	}

	for (int i = 0; i < num; i++)
		bpf_map_delete_elem(fd, &ids[i]);

	free(ids);
	close(fd);
}

/*
 * Return a representative id if ok, or 0 for failures.
 *
 * The perf_event->id is good for this, but an evsel would have multiple
 * instances for CPUs and tasks.  So pick up the first id and setup a hash
 * from id of each instance to the representative id (the first one).
 */
static u64 create_event_hash(struct evsel *evsel)
{
	int x, y, fd;
	u64 the_id = 0, id;

	fd = get_pinned_fd("event_hash");
	if (fd < 0) {
		pr_err("cannot get fd for 'event_hash' map\n");
		return 0;
	}

	for (x = 0; x < xyarray__max_x(evsel->core.fd); x++) {
		for (y = 0; y < xyarray__max_y(evsel->core.fd); y++) {
			int ret = ioctl(FD(evsel, x, y), PERF_EVENT_IOC_ID, &id);

			if (ret < 0) {
				pr_err("Failed to get the event id\n");
				if (the_id)
					destroy_event_hash(the_id);
				return 0;
			}

			if (the_id == 0)
				the_id = id;

			bpf_map_update_elem(fd, &id, &the_id, BPF_ANY);
		}
	}

	close(fd);
	return the_id;
}

static void destroy_idx_hash(struct pinned_filter_idx *pfi)
{
	int fd, nr;
	struct perf_thread_map *threads;

	fd = get_pinned_fd("filters");
	bpf_map_delete_elem(fd, &pfi->hash_idx);
	close(fd);

	if (pfi->event_id)
		destroy_event_hash(pfi->event_id);

	threads = perf_evsel__threads(&pfi->evsel->core);
	if (threads == NULL)
		return;

	fd = get_pinned_fd("idx_hash");
	nr = perf_thread_map__nr(threads);
	for (int i = 0; i < nr; i++) {
		/* The target task might be dead already, just try the pid */
		struct idx_hash_key key = {
			.evt_id = pfi->event_id,
			.tgid = perf_thread_map__pid(threads, i),
		};

		bpf_map_delete_elem(fd, &key);
	}
	close(fd);
}

/* Maintain a hashmap from (tgid, event-id) to filter index */
static int create_idx_hash(struct evsel *evsel, struct perf_bpf_filter_entry *entry)
{
	int filter_idx;
	int fd, nr, last;
	u64 event_id = 0;
	struct pinned_filter_idx *pfi = NULL;
	struct perf_thread_map *threads;

	fd = get_pinned_fd("filters");
	if (fd < 0) {
		pr_err("cannot get fd for 'filters' map\n");
		return fd;
	}

	/* Find the first available entry in the filters map */
	for (filter_idx = 0; filter_idx < MAX_FILTERS; filter_idx++) {
		if (bpf_map_update_elem(fd, &filter_idx, entry, BPF_NOEXIST) == 0)
			break;
	}
	close(fd);

	if (filter_idx == MAX_FILTERS) {
		pr_err("Too many users for the filter map\n");
		return -EBUSY;
	}

	pfi = zalloc(sizeof(*pfi));
	if (pfi == NULL) {
		pr_err("Cannot save pinned filter index\n");
		return -ENOMEM;
	}

	pfi->evsel = evsel;
	pfi->hash_idx = filter_idx;

	event_id = create_event_hash(evsel);
	if (event_id == 0) {
		pr_err("Cannot update the event hash\n");
		goto err;
	}

	pfi->event_id = event_id;

	threads = perf_evsel__threads(&evsel->core);
	if (threads == NULL) {
		pr_err("Cannot get the thread list of the event\n");
		goto err;
	}

	/* save the index to a hash map */
	fd = get_pinned_fd("idx_hash");
	if (fd < 0) {
		pr_err("cannot get fd for 'idx_hash' map\n");
		goto err;
	}

	last = -1;
	nr = perf_thread_map__nr(threads);
	for (int i = 0; i < nr; i++) {
		int tgid;
		struct idx_hash_key key = {
			.evt_id = event_id,
		};

		/* it actually needs tgid, let's get tgid from /proc. */
		tgid = thread_map__tgid(threads, i);
		if (tgid < 0) {
			/* the thread may be dead, ignore. */
			continue;
		}

		if (tgid == last)
			continue;
		last = tgid;
		key.tgid = tgid;

		if (bpf_map_update_elem(fd, &key, &filter_idx, BPF_ANY) < 0) {
			pr_err("Failed to update the idx_hash\n");
			close(fd);
			goto err;
		}
		pr_debug("bpf-filter: idx_hash (task=%d,%s) -> %d\n",
			 tgid, evsel__name(evsel), filter_idx);
	}

	list_add(&pfi->list, &pinned_filters);
	close(fd);
	return filter_idx;

err:
	destroy_idx_hash(pfi);
	free(pfi);
	return -1;
}

int perf_bpf_filter__prepare(struct evsel *evsel, struct target *target)
{
	int i, x, y, fd, ret;
	struct sample_filter_bpf *skel = NULL;
	struct btf *btf = NULL;
	struct perf_bpf_filter_entry *entry;
	bool needs_idx_hash = !target__has_cpu(target);
	bool is_tracepoint = (evsel->core.attr.type == PERF_TYPE_TRACEPOINT);
	bool has_lock_filter = false, needs_lock_syms = false, needs_zone_data = false;
	bool needs_slab_iter = false;
	unsigned int prog_groups = 0, required_groups = 0;

	entry = calloc(MAX_FILTERS, sizeof(*entry));
	if (entry == NULL)
		return -1;

	prescan_lock_filters(evsel, &btf, &has_lock_filter, &prog_groups,
			     &required_groups, &needs_lock_syms, &needs_zone_data,
			     &needs_slab_iter);

	if ((has_lock_filter || is_tracepoint) && geteuid() != 0 &&
	    !perf_cap__capable(CAP_BPF)) {
		pr_err("Error: BPF filter requires CAP_BPF capability\n");
		ret = -EPERM;
		goto err;
	}

	if (needs_idx_hash && geteuid() != 0 && !perf_cap__capable(CAP_BPF)) {
		int zero = 0;

		ret = get_filter_entries(evsel, NULL, NULL, entry);
		if (ret < 0) {
			pr_err("Failed to process filter entries\n");
			goto err;
		}
		/* The filters map is shared among other processes */
		ret = create_idx_hash(evsel, entry);
		if (ret < 0)
			goto err;

		fd = get_pinned_fd("dropped");
		if (fd < 0) {
			ret = fd;
			goto err;
		}

		/* Reset the lost count */
		bpf_map_update_elem(fd, &ret, &zero, BPF_ANY);
		close(fd);

		fd = get_pinned_fd("perf_sample_filter");
		if (fd < 0) {
			ret = fd;
			goto err;
		}

		for (x = 0; x < xyarray__max_x(evsel->core.fd); x++) {
			for (y = 0; y < xyarray__max_y(evsel->core.fd); y++) {
				ret = ioctl(FD(evsel, x, y), PERF_EVENT_IOC_SET_BPF, fd);
				if (ret < 0) {
					pr_err("Failed to attach perf sample-filter\n");
					close(fd);
					goto err;
				}
			}
		}

		close(fd);
		free(entry);
		return 0;
	}

	skel = sample_filter_bpf__open();
	if (!skel) {
		ret = -errno;
		pr_err("Failed to open perf sample-filter BPF skeleton\n");
		goto err;
	}

	if (has_lock_filter) {
		bpf_map__set_max_entries(skel->maps.held_locks, MAX_ENTRIES);
		bpf_map__set_max_entries(skel->maps.lock_addr_filter, MAX_FILTERS);
		if (needs_slab_iter) {
			bpf_map__set_max_entries(skel->maps.slab_filter, MAX_FILTERS);
			bpf_map__set_max_entries(skel->maps.slab_caches, MAX_ENTRIES);
		}
		if (needs_lock_syms)
			bpf_map__set_max_entries(skel->maps.lock_syms, MAX_ENTRIES);
		if (needs_zone_data) {
			ret = init_numa_data(skel, btf);
			if (ret < 0)
				goto err;
		}
		if (prog_groups & LOCK_PROG_RCU_WRITE) {
			u64 rcu_addr = 1ULL;

			/*
			 * Offset by 1 byte so rcu_state_addr is distinct from
			 * &rcu_state.node[0].lock at offset 0 of rcu_state.
			 */
			if (find_kernel_lock_sym("rcu_state", &rcu_addr) == 0)
				rcu_addr += 1;
			skel->rodata->rcu_state_addr = rcu_addr;
		}
		ret = configure_lock_progs(skel, btf, prog_groups, required_groups,
					   needs_lock_syms, needs_slab_iter,
					   is_tracepoint);
		if (ret < 0)
			goto err;
	} else {
		configure_lock_progs(skel, NULL, 0, 0, false, false, is_tracepoint);
	}

	if (sample_filter_bpf__load(skel) < 0) {
		ret = -errno;
		pr_err("Failed to load perf sample-filter BPF skeleton\n");
		goto err;
	}

	if (has_lock_filter && needs_slab_iter)
		run_slab_cache_iter(skel);

	ret = get_filter_entries(evsel, skel, btf, entry);
	if (ret < 0) {
		pr_err("Failed to process filter entries\n");
		goto err;
	}

	if (has_lock_filter) {
		if (needs_lock_syms && skel->bss->has_lock_class) {
			DECLARE_LIBBPF_OPTS(bpf_test_run_opts, opts);
			int prog_fd = bpf_program__fd(skel->progs.collect_lock_syms);

			ret = bpf_prog_test_run_opts(prog_fd, &opts);
			if (ret < 0) {
				pr_err("Failed to collect kernel lock symbols\n");
				goto err;
			}
		}
		bpf_program__set_autoattach(skel->progs.perf_sample_filter, false);
		bpf_program__set_autoattach(skel->progs.perf_tp_sample_filter, false);
		bpf_program__set_autoattach(skel->progs.collect_lock_syms, false);
		bpf_program__set_autoattach(skel->progs.slab_cache_iter, false);

		ret = sample_filter_bpf__attach(skel);
		if (ret < 0) {
			pr_err("Failed to attach lock sample-filter BPF programs\n");
			goto err;
		}
		skel->bss->lock_enabled = 1;
	}

	i = 0;
	fd = bpf_map__fd(skel->maps.filters);

	/* The filters map has only one entry in this case */
	if (bpf_map_update_elem(fd, &i, entry, BPF_ANY) < 0) {
		ret = -errno;
		pr_err("Failed to update the filter map\n");
		goto err;
	}

	if (is_tracepoint) {
		/*
		 * For PERF_TYPE_TRACEPOINT, PERF_EVENT_IOC_SET_BPF attaches the
		 * BPF program to event->tp_event->prog_array on the shared
		 * trace_event_call, which perf_trace_run_bpf_submit() executes
		 * for all CPUs and tasks before iterating the per-CPU perf
		 * events. Attach once on the first FD so tp_event->prog_array
		 * does not get duplicate copies for each per-CPU FD.
		 */
		fd = bpf_program__fd(skel->progs.perf_tp_sample_filter);
		ret = ioctl(FD(evsel, 0, 0), PERF_EVENT_IOC_SET_BPF, fd);
		if (ret < 0) {
			ret = -errno;
			pr_err("Failed to attach perf tracepoint sample-filter program\n");
			goto err;
		}
	} else {
		fd = bpf_program__fd(skel->progs.perf_sample_filter);
		for (x = 0; x < xyarray__max_x(evsel->core.fd); x++) {
			for (y = 0; y < xyarray__max_y(evsel->core.fd); y++) {
				ret = ioctl(FD(evsel, x, y), PERF_EVENT_IOC_SET_BPF, fd);
				if (ret < 0) {
					ret = -errno;
					pr_err("Failed to attach perf sample-filter program\n");
					goto err;
				}
			}
		}
	}
	btf__free(btf);
	free(entry);
	evsel->bpf_skel = skel;
	return 0;

err:
	btf__free(btf);
	free(entry);
	if (!list_empty(&pinned_filters)) {
		struct pinned_filter_idx *pfi, *tmp;

		list_for_each_entry_safe(pfi, tmp, &pinned_filters, list) {
			destroy_idx_hash(pfi);
			list_del(&pfi->list);
			free(pfi);
		}
	}
	sample_filter_bpf__destroy(skel);
	return ret;
}

void perf_bpf_filter_expr__delete(struct perf_bpf_filter_expr *expr)
{
	struct perf_bpf_filter_expr *group, *tmp;

	if (!expr)
		return;

	list_for_each_entry_safe(group, tmp, &expr->groups, list) {
		list_del(&group->list);
		perf_bpf_filter_expr__delete(group);
	}
	zfree(&expr->lock_name);
	free(expr);
}

int perf_bpf_filter__destroy(struct evsel *evsel)
{
	struct perf_bpf_filter_expr *expr, *tmp;
	struct pinned_filter_idx *pfi, *pos;

	list_for_each_entry_safe(expr, tmp, &evsel->bpf_filters, list) {
		list_del(&expr->list);
		perf_bpf_filter_expr__delete(expr);
	}
	sample_filter_bpf__destroy(evsel->bpf_skel);

	list_for_each_entry_safe(pfi, pos, &pinned_filters, list) {
		destroy_idx_hash(pfi);
		list_del(&pfi->list);
		free(pfi);
	}
	return 0;
}

u64 perf_bpf_filter__lost_count(struct evsel *evsel)
{
	int count = 0;

	if (list_empty(&evsel->bpf_filters))
		return 0;

	if (!list_empty(&pinned_filters)) {
		int fd = get_pinned_fd("dropped");
		struct pinned_filter_idx *pfi;

		if (fd < 0)
			return 0;

		list_for_each_entry(pfi, &pinned_filters, list) {
			if (pfi->evsel != evsel)
				continue;

			bpf_map_lookup_elem(fd, &pfi->hash_idx, &count);
			break;
		}
		close(fd);
	} else if (evsel->bpf_skel) {
		struct sample_filter_bpf *skel = evsel->bpf_skel;
		int fd = bpf_map__fd(skel->maps.dropped);
		int idx = 0;

		bpf_map_lookup_elem(fd, &idx, &count);
	}

	return count;
}

struct perf_bpf_filter_expr *perf_bpf_filter_expr__new(enum perf_bpf_filter_term term,
						       int part,
						       enum perf_bpf_filter_op op,
						       unsigned long val)
{
	struct perf_bpf_filter_expr *expr;

	expr = zalloc(sizeof(*expr));
	if (expr != NULL) {
		expr->term = term;
		expr->part = part;
		expr->op = op;
		expr->val = val;
		INIT_LIST_HEAD(&expr->groups);
	}
	return expr;
}

struct perf_bpf_filter_expr *perf_bpf_filter_expr__new_lock(const char *lock_name,
							    int mode,
							    enum perf_bpf_filter_op op,
							    unsigned long val)
{
	struct perf_bpf_filter_expr *expr;

	if (!lock_name || !*lock_name)
		return NULL;

	expr = perf_bpf_filter_expr__new(PBF_TERM_LOCK_HELD, mode, op, val);
	if (!expr)
		return NULL;

	expr->lock_name = strdup(lock_name);
	if (!expr->lock_name) {
		free(expr);
		return NULL;
	}
	return expr;
}

static bool check_bpf_filter_capable(void)
{
	int fd;

	if (perf_cap__capable(CAP_BPF))
		return true;

	/* Check if root already pinned the filter programs and maps */
	fd = get_pinned_fd("filters");
	if (fd >= 0) {
		close(fd);
		return true;
	}

	pr_err("Error: BPF filter only works for users with the CAP_BPF capability!\n"
	       "\tPlease run 'perf record --setup-filter pin' as root first.\n");

	return false;
}

int __perf_bpf_filter__parse(struct list_head *expr_head, const char *str)
{
	YY_BUFFER_STATE buffer;
	int ret;

	buffer = perf_bpf_filter__scan_string(str);

	ret = perf_bpf_filter_parse(expr_head);

	perf_bpf_filter__flush_buffer(buffer);
	perf_bpf_filter__delete_buffer(buffer);
	perf_bpf_filter_lex_destroy();

	return ret;
}

int perf_bpf_filter__parse(struct list_head *expr_head, const char *str)
{
	if (!check_bpf_filter_capable())
		return -EPERM;

	return __perf_bpf_filter__parse(expr_head, str);
}

/*
 * perf_bpf_filter__pin() and perf_bpf_filter__unpin() only load
 * perf_sample_filter and disable autoload on other programs in the skeleton
 * (such as perf_tp_sample_filter). While libbpf's bpf_object__pin_maps() skips
 * maps that were not created, bpf_object__pin_programs() and
 * bpf_object__unpin_programs() iterate over every program in skel->obj without
 * checking whether autoload was enabled and fail with -EINVAL when a program
 * was not loaded. Pin and unpin the maps and the loaded perf_sample_filter
 * program explicitly instead of calling bpf_object__pin() / bpf_object__unpin().
 */
static int pin_filter_object(struct sample_filter_bpf *skel, const char *path)
{
	char *prog_path = NULL;
	int ret;

	ret = bpf_object__pin_maps(skel->obj, path);
	if (ret < 0)
		return ret;

	if (asprintf(&prog_path, "%s/perf_sample_filter", path) < 0) {
		bpf_object__unpin_maps(skel->obj, path);
		return -ENOMEM;
	}

	ret = bpf_program__pin(skel->progs.perf_sample_filter, prog_path);
	if (ret < 0)
		bpf_object__unpin_maps(skel->obj, path);

	free(prog_path);
	return ret;
}

static int unpin_filter_object(struct sample_filter_bpf *skel, const char *path)
{
	char *prog_path = NULL;
	int ret, map_ret;

	if (asprintf(&prog_path, "%s/perf_sample_filter", path) < 0) {
		bpf_object__unpin_maps(skel->obj, path);
		return -ENOMEM;
	}

	ret = bpf_program__unpin(skel->progs.perf_sample_filter, prog_path);
	free(prog_path);

	map_ret = bpf_object__unpin_maps(skel->obj, path);
	return ret < 0 ? ret : map_ret;
}

int perf_bpf_filter__pin(void)
{
	struct sample_filter_bpf *skel;
	char *path = NULL;
	int dir_fd, ret = -1;

	skel = sample_filter_bpf__open();
	if (!skel) {
		ret = -errno;
		pr_err("Failed to open perf sample-filter BPF skeleton\n");
		goto err;
	}

	configure_lock_progs(skel, NULL, 0, 0, false, false, false);

	/* pinned program will use pid-hash */
	bpf_map__set_max_entries(skel->maps.filters, MAX_FILTERS);
	bpf_map__set_max_entries(skel->maps.event_hash, MAX_EVT_HASH);
	bpf_map__set_max_entries(skel->maps.idx_hash, MAX_IDX_HASH);
	bpf_map__set_max_entries(skel->maps.dropped, MAX_FILTERS);
	skel->rodata->use_idx_hash = 1;

	if (sample_filter_bpf__load(skel) < 0) {
		ret = -errno;
		pr_err("Failed to load perf sample-filter BPF skeleton\n");
		goto err;
	}

	if (asprintf(&path, "%s/fs/bpf/%s", sysfs__mountpoint(),
		     PERF_BPF_FILTER_PIN_PATH) < 0) {
		ret = -errno;
		pr_err("Failed to allocate pathname in the BPF-fs\n");
		goto err;
	}

	ret = pin_filter_object(skel, path);
	if (ret < 0) {
		pr_err("Failed to pin BPF filter objects\n");
		goto err;
	}

	/* setup access permissions for the pinned objects */
	dir_fd = open(path, O_PATH);
	if (dir_fd < 0) {
		ret = -errno;
		unpin_filter_object(skel, path);
		goto err;
	}

	/* BPF-fs root has the sticky bit */
	if (fchmodat(dir_fd, "..", 01755, 0) < 0) {
		pr_debug("chmod for BPF-fs failed\n");
		ret = -errno;
		goto err_close;
	}

	/* perf_filter directory */
	if (fchmodat(dir_fd, ".", 0755, 0) < 0) {
		pr_debug("chmod for perf_filter directory failed?\n");
		ret = -errno;
		goto err_close;
	}

	/* programs need write permission for some reason */
	if (fchmodat(dir_fd, "perf_sample_filter", 0777, 0) < 0) {
		pr_debug("chmod for perf_sample_filter failed\n");
		ret = -errno;
	}
	/* maps */
	if (fchmodat(dir_fd, "filters", 0666, 0) < 0) {
		pr_debug("chmod for filters failed\n");
		ret = -errno;
	}
	if (fchmodat(dir_fd, "event_hash", 0666, 0) < 0) {
		pr_debug("chmod for event_hash failed\n");
		ret = -errno;
	}
	if (fchmodat(dir_fd, "idx_hash", 0666, 0) < 0) {
		pr_debug("chmod for idx_hash failed\n");
		ret = -errno;
	}
	if (fchmodat(dir_fd, "dropped", 0666, 0) < 0) {
		pr_debug("chmod for dropped failed\n");
		ret = -errno;
	}

err_close:
	close(dir_fd);
	if (ret < 0)
		unpin_filter_object(skel, path);

err:
	free(path);
	sample_filter_bpf__destroy(skel);
	return ret;
}

int perf_bpf_filter__unpin(void)
{
	struct sample_filter_bpf *skel;
	char *path = NULL;
	int ret = -1;

	skel = sample_filter_bpf__open();
	if (!skel) {
		ret = -errno;
		pr_err("Failed to open perf sample-filter BPF skeleton\n");
		goto err;
	}

	configure_lock_progs(skel, NULL, 0, 0, false, false, false);
	if (sample_filter_bpf__load(skel) < 0) {
		ret = -errno;
		pr_err("Failed to load perf sample-filter BPF skeleton\n");
		goto err;
	}

	if (asprintf(&path, "%s/fs/bpf/%s", sysfs__mountpoint(),
		     PERF_BPF_FILTER_PIN_PATH) < 0) {
		ret = -errno;
		pr_err("Failed to allocate pathname in the BPF-fs\n");
		goto err;
	}

	ret = unpin_filter_object(skel, path);

err:
	free(path);
	sample_filter_bpf__destroy(skel);
	return ret;
}

static int get_pinned_fd(const char *name)
{
	char *path = NULL;
	int fd;

	if (asprintf(&path, "%s/fs/bpf/%s/%s", sysfs__mountpoint(),
		     PERF_BPF_FILTER_PIN_PATH, name) < 0)
		return -1;

	fd = bpf_obj_get(path);

	free(path);
	return fd;
}
