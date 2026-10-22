#ifndef PERF_UTIL_BPF_SKEL_SAMPLE_FILTER_H
#define PERF_UTIL_BPF_SKEL_SAMPLE_FILTER_H

#define MAX_FILTERS   64
#define MAX_IDX_HASH  (16 * 1024)
#define MAX_EVT_HASH  (1024 * 1024)

/* supported filter operations */
enum perf_bpf_filter_op {
	PBF_OP_EQ,
	PBF_OP_NEQ,
	PBF_OP_GT,
	PBF_OP_GE,
	PBF_OP_LT,
	PBF_OP_LE,
	PBF_OP_AND,
	PBF_OP_GROUP_BEGIN,
	PBF_OP_GROUP_END,
	PBF_OP_DONE,
};

enum perf_bpf_filter_term {
	/* No term is in use. */
	PBF_TERM_NONE = 0,
	/* Terms that correspond to PERF_SAMPLE_xx values. */
	PBF_TERM_SAMPLE_START	= PBF_TERM_NONE + 1,
	PBF_TERM_IP		= PBF_TERM_SAMPLE_START + 0, /* SAMPLE_IP = 1U << 0 */
	PBF_TERM_TID		= PBF_TERM_SAMPLE_START + 1, /* SAMPLE_TID = 1U << 1 */
	PBF_TERM_TIME		= PBF_TERM_SAMPLE_START + 2, /* SAMPLE_TIME = 1U << 2 */
	PBF_TERM_ADDR		= PBF_TERM_SAMPLE_START + 3, /* SAMPLE_ADDR = 1U << 3 */
	__PBF_UNUSED_TERM4	= PBF_TERM_SAMPLE_START + 4, /* SAMPLE_READ = 1U << 4 */
	__PBF_UNUSED_TERM5	= PBF_TERM_SAMPLE_START + 5, /* SAMPLE_CALLCHAIN = 1U << 5 */
	PBF_TERM_ID		= PBF_TERM_SAMPLE_START + 6, /* SAMPLE_ID = 1U << 6 */
	PBF_TERM_CPU		= PBF_TERM_SAMPLE_START + 7, /* SAMPLE_CPU = 1U << 7 */
	PBF_TERM_PERIOD		= PBF_TERM_SAMPLE_START + 8, /* SAMPLE_PERIOD = 1U << 8 */
	__PBF_UNUSED_TERM9	= PBF_TERM_SAMPLE_START + 9, /* SAMPLE_STREAM_ID = 1U << 9 */
	__PBF_UNUSED_TERM10	= PBF_TERM_SAMPLE_START + 10, /* SAMPLE_RAW = 1U << 10 */
	__PBF_UNUSED_TERM11	= PBF_TERM_SAMPLE_START + 11, /* SAMPLE_BRANCH_STACK = 1U << 11 */
	__PBF_UNUSED_TERM12	= PBF_TERM_SAMPLE_START + 12, /* SAMPLE_REGS_USER = 1U << 12 */
	__PBF_UNUSED_TERM13	= PBF_TERM_SAMPLE_START + 13, /* SAMPLE_STACK_USER = 1U << 13 */
	PBF_TERM_WEIGHT		= PBF_TERM_SAMPLE_START + 14, /* SAMPLE_WEIGHT = 1U << 14 */
	PBF_TERM_DATA_SRC	= PBF_TERM_SAMPLE_START + 15, /* SAMPLE_DATA_SRC = 1U << 15 */
	__PBF_UNUSED_TERM16	= PBF_TERM_SAMPLE_START + 16, /* SAMPLE_IDENTIFIER = 1U << 16 */
	PBF_TERM_TRANSACTION	= PBF_TERM_SAMPLE_START + 17, /* SAMPLE_TRANSACTION = 1U << 17 */
	__PBF_UNUSED_TERM18	= PBF_TERM_SAMPLE_START + 18, /* SAMPLE_REGS_INTR = 1U << 18 */
	PBF_TERM_PHYS_ADDR	= PBF_TERM_SAMPLE_START + 19, /* SAMPLE_PHYS_ADDR = 1U << 19 */
	__PBF_UNUSED_TERM20	= PBF_TERM_SAMPLE_START + 20, /* SAMPLE_AUX = 1U << 20 */
	PBF_TERM_CGROUP		= PBF_TERM_SAMPLE_START + 21, /* SAMPLE_CGROUP = 1U << 21 */
	PBF_TERM_DATA_PAGE_SIZE	= PBF_TERM_SAMPLE_START + 22, /* SAMPLE_DATA_PAGE_SIZE = 1U << 22 */
	PBF_TERM_CODE_PAGE_SIZE	= PBF_TERM_SAMPLE_START + 23, /* SAMPLE_CODE_PAGE_SIZE = 1U << 23 */
	PBF_TERM_WEIGHT_STRUCT	= PBF_TERM_SAMPLE_START + 24, /* SAMPLE_WEIGHT_STRUCT = 1U << 24 */
	PBF_TERM_SAMPLE_END	= PBF_TERM_WEIGHT_STRUCT,
	/* Terms computed from BPF helpers. */
	PBF_TERM_UID,
	PBF_TERM_GID,
	/*
	 * Kernel lock held predicate (`lock_held(...)`). Evaluates whether the
	 * specified kernel lock is currently held by the running task/CPU.
	 * The lock specification kind is stored in `entry.part`
	 * (`enum perf_bpf_lock_target_kind`), `entry.op` is normalized to
	 * `PBF_OP_EQ` (match when held) or `PBF_OP_NEQ` (match when not held),
	 * and the resolved target address, class ID, or type flag encoding is
	 * stored in `entry.value`.
	 */
	PBF_TERM_LOCK_HELD,
};

/*
 * Lock target categories for PBF_TERM_LOCK_HELD filters.
 * Stored in `perf_bpf_filter_entry.part`.
 */
enum perf_bpf_lock_target_kind {
	PBF_LOCK_NONE = 0,
	/*
	 * Specific global or static lock address (resolved from kallsyms or
	 * given as a hex address). `entry.value` holds the kernel address.
	 */
	PBF_LOCK_ADDR,
	/*
	 * Dynamic lock allocated inside a slab cache (`&slab_name`).
	 * `entry.value` holds the kernel `struct kmem_cache *` address.
	 */
	PBF_LOCK_SLAB,
	/*
	 * Per-process `current->mm->mmap_lock` (or `mmap_sem`).
	 */
	PBF_LOCK_MMAP,
	/*
	 * Per-process `current->sighand->siglock`.
	 */
	PBF_LOCK_SIGHAND,
	/*
	 * Semi-global lock class (`rq_lock` or `zone_lock`).
	 * `entry.value` holds `enum lock_class_sym` (LOCK_CLASS_RQLOCK or
	 * LOCK_CLASS_ZONE_LOCK).
	 */
	PBF_LOCK_CLASS,
	/*
	 * Lock type filter (`mutex`, `spinlock`, `rwsem`, `rwsem:R`, etc.).
	 * `entry.value` packs up to two `LCB_F_*` flag combinations in the
	 * low two bytes: `flag1 | (flag2 << 8)` (with 0xff indicating unused).
	 */
	PBF_LOCK_TYPE,
	/*
	 * Preemptible RCU read-side lock (`rcu` / `rcu_read_lock`).
	 * Inspected directly via `current->rcu_read_lock_nesting > entry.value`,
	 * where `entry.value` is the baseline RCU nesting depth added by the
	 * kernel perf overflow path.
	 */
	PBF_LOCK_RCU,
	/*
	 * Tasks Trace RCU read-side lock (`rcu-trace` / `rcu_read_lock_trace`).
	 * Inspected directly via `current->trc_reader_nesting > entry.value`,
	 * where `entry.value` is the baseline nesting depth added by the
	 * kernel event tracing path.
	 */
	PBF_LOCK_RCU_TRACE,
};

/*
 * `perf_bpf_filter_entry.part` layout for PBF_TERM_LOCK_HELD:
 *   Bits 0..3: `enum perf_bpf_lock_target_kind`
 *   Bit  4:    PBF_LOCK_MODE_READ      (match read/shared lock holding)
 *   Bit  5:    PBF_LOCK_MODE_WRITE     (match write/exclusive lock holding)
 *   Bit  6:    PBF_LOCK_DIRECT_MUTEX   (inspect struct mutex owner)
 *   Bit  7:    PBF_LOCK_DIRECT_RWSEM   (inspect struct rw_semaphore writer owner)
 *   Bit  8:    PBF_LOCK_DIRECT_RTMUTEX (inspect struct rt_mutex_base / rt_mutex owner)
 */
#define PBF_LOCK_KIND_MASK	0x0fU
#define PBF_LOCK_MODE_READ	(1U << 4)
#define PBF_LOCK_MODE_WRITE	(1U << 5)
#define PBF_LOCK_MODE_ANY	(PBF_LOCK_MODE_READ | PBF_LOCK_MODE_WRITE)
#define PBF_LOCK_MODE_MASK	PBF_LOCK_MODE_ANY
#define PBF_LOCK_DIRECT_MUTEX	(1U << 6)
#define PBF_LOCK_DIRECT_RWSEM	(1U << 7)
#define PBF_LOCK_DIRECT_RTMUTEX	(1U << 8)

/* BPF map entry for filtering */
struct perf_bpf_filter_entry {
	enum perf_bpf_filter_op op;
	__u32 part; /* sub-sample type info when it has multiple values */
	enum perf_bpf_filter_term term;
	__u64 value;
};

struct idx_hash_key {
	__u64 evt_id;
	__u32 tgid;
	__u32 reserved;
};

#endif /* PERF_UTIL_BPF_SKEL_SAMPLE_FILTER_H */
