/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Single-writer RCU pseudo-transactions
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 */
#ifndef _LINUX_RCU_TXN_H
#define _LINUX_RCU_TXN_H

/*
 * Single-writer RCU pseudo-transactions switch a set of RCU-protected pointers
 * from their old to their new targets.  These pointers are called slots.  For
 * concurrent RCU readers, the switch takes effect at a single store, the flip.
 * Before that store, every slot of the set resolves to its old target.  After
 * it, every slot resolves to its new one.  "Before" and "after" hold only for
 * loads that the reader orders: see "Ordering" below.
 * Documentation/RCU/rcu_txn.rst says when to use them, and describes the
 * data structures built on them.
 *
 * The slots are the edges of the data structure that an update re-points.
 * The writer records each slot with its old and new targets.
 *
 * rcu_txn_commit() then publishes the records in three steps:
 *
 *   1. Install.  Store a proxy into each slot: the address of the slot's
 *      record, with the tag in its low bits.  Readers recognise a proxy by
 *      the tag.  All proxies of a transaction share one selector.  A proxy
 *      resolves to the slot's old target while the selector is 0, and to
 *      its new target once the selector is 1.
 *   2. Commit.  Store 1 to the selector.  This single store is called the
 *      flip.  The selector is in a struct rcu_txn_group, called the flip
 *      group of the transaction.
 *   3. Settle.  Store its new target into each slot, over the proxy.
 *
 * See "Readers and reclaim" below for when the records are freed.
 *
 * The embedding data structure is responsible for:
 *   - excluding concurrent writers from the slots a transaction commits;
 *   - choosing the tag by which its readers recognise a proxy, such as a
 *     spare low bit or a reserved type code in an already-tagged pointer;
 *   - never storing a live value that carries all the bits of this tag;
 *   - routing its readers' slot loads through rcu_txn_resolve(), within an
 *     RCU read-side critical section.
 *
 * Ordering
 * --------
 * A reader that loads two slots of one transaction, with the second load
 * ordered after the first, never sees new-then-old.  If the first load
 * resolves to its new target, so does the second.  Over several slots, the
 * reader sees old...old,new...new.  With a fixed read order, embedders can
 * rely on this instead of a per-traversal snapshot.
 *
 * The guarantee holds only when one of these orders the second load after
 * the first:
 *   - an address dependency: the address of the second slot comes from the
 *     value loaded from the first, through rcu_dereference();
 *   - an smp_rmb() between the two rcu_txn_dereference() calls;
 *   - a load-acquire of the first slot, with rcu_txn_dereference_acquire().
 * An smp_load_acquire() of some other word between the two loads is not
 * enough.  It orders the loads after it, not the load before it.
 *
 * Example with an address dependency.  A transaction removes node N from
 * between nodes A and B of a doubly-linked list.  It re-points A->next from
 * N to B, and B->prev from N to A.  A reader loads A->next and finds B.  It
 * then loads B->prev.  The address of that slot comes from its first load.
 * It finds A, never N.
 *
 * Example with none of the three.  A reader holds a pointer to node N.  A
 * transaction re-points both N->prev and N->next.  The reader loads
 * N->prev, then N->next.  It had the address of both slots before its first
 * load.  On weakly-ordered hardware, its two loads may be reordered.  It
 * can find the new target in N->prev, and then the old target in N->next.
 *
 * The selector never goes back from 1 to 0 for the readers of a
 * transaction.  It is one word, written once (0 -> 1).  A descriptor of a
 * pool is reused, and its selector is then set to 0 again.  No reader of the
 * earlier transaction can still reach it by then: see "Readers and reclaim".
 * To readers, it is a new object.
 *
 * Store-release / load-acquire pairs
 * ----------------------------------
 * Each step of the commit is a store-release.  Each one pairs with a load
 * of the reader:
 *
 *   - Install.  A reader that finds the proxy sees the new data initialized,
 *     whatever the selector holds.  The store-release of the tagged proxy
 *     into the slot (rcu_assign_pointer()) pairs with the load-acquire of
 *     that slot in __rcu_txn_resolve_slow().  It orders the writer's earlier
 *     stores before the reader's loads through the proxy:
 *       - the record's {old, new, group};
 *       - the selector's initialization to 0;
 *       - the new data being published, which the embedder builds before
 *         the commit.
 *     The reader dereferences only the proxy that this load returns: see
 *     "Readers and reclaim" below.
 *
 *   - Commit.  The flip is ordered after every install of the transaction.
 *     The store-release of the selector (0 -> 1) pairs with the load-acquire
 *     of the selector in __rcu_txn_proxy_resolve().  "Ordering" above says
 *     what a reader gets from it.
 *
 *   - Settle.  A reader that finds the new target settled gets the usual RCU
 *     publication guarantee.  The store-release of the new target into the
 *     slot pairs with the reader's load that finds this target.  That is its
 *     first load of the slot, or, when that load found a proxy, the
 *     load-acquire of the slot in __rcu_txn_resolve_slow().
 *
 * A single-record commit installs no proxy: it is the settle store alone.
 *
 * Readers and reclaim
 * -------------------
 * A reader dereferences a proxy only within a resolve section.
 * rcu_txn_resolve() enters one when the value it is given is a proxy.  Three
 * rules say what protects the memory that the reader then reads.
 *
 * 1. The resolve section protects the descriptor.  The section is an atomic
 *    SRCU read-side critical section.  It disables interrupts when it begins
 *    and restores them when it ends, so it is also an RCU read-side critical
 *    section.  The reader reads the descriptor only within the section.  So
 *    the protection of the descriptor does not depend on the caller's own
 *    critical section.  RCU-txn+recycle+own-section.litmus, in
 *    Documentation/litmus-tests/rcu/, shows this protection.
 *    This needs RCU to watch the CPU: a reader must not resolve from the idle
 *    loop, or from a CPU that RCU sees as offline.  Any other context may
 *    resolve, NMI included.
 *
 * 2. The proxy is loaded and dereferenced within that section.  The section
 *    loads the slot again and resolves what the slot holds then.  A proxy
 *    loaded before the section is never dereferenced: it may be stale.  Its
 *    descriptor may already be reclaimed, and serve another transaction.
 *
 * 3. The caller's own RCU read-side critical section protects the target.
 *    The targets are the embedder's nodes.  The embedder reclaims them after
 *    a grace period.  So a reader must load a slot and use the target it
 *    resolves within one RCU read-side critical section.
 *
 * Once a commit has settled every slot it installed a proxy in, its descriptor
 * can be reclaimed in either of two ways:
 *
 *   - After a grace period.  rcu_txn_commit() frees an allocated descriptor
 *     with kfree_rcu().  A local handle's descriptor goes back to its pool.
 *     The pool reuses it once a callback queued with call_rcu_hurry() ran.  In
 *     both cases, the grace period waits for the resolve sections in flight,
 *     because each is an RCU read-side critical section.
 *
 *   - Without an RCU grace period, by a steal.  A pool with no free
 *     descriptor takes back the descriptors that wait for a grace period.
 *     It reuses them once a call to __rcu_txn_synchronize_resolve(), made
 *     after their settle, returns.  That call waits for a grace period of the
 *     SRCU domain of the resolve sections, with synchronize_srcu_atomic().
 *     The sections are short, so this grace period ends much sooner than an
 *     RCU one, and its caller spins without sleeping.  The function is
 *     internal to lib/: see lib/rcu_txn_internal.h.  See "Local
 *     transactions" in lib/rcu_txn.c for the steal and for what its wait
 *     costs.
 *
 * Allocation
 * ----------
 * A transaction allocates its descriptor before its commit, never in it.
 * rcu_txn_commit() and rcu_txn_cancel() allocate nothing, do not sleep, and
 * may be called under a raw or a bit spinlock.
 *
 * rcu_txn_reserve() allocates the descriptor.  So does an rcu_txn_record()
 * that finds the handle full.  Both use the gfp_t given to rcu_txn_init().
 *
 * A transaction is meant for an update of two slots or more.  An update of
 * a single slot needs none: rcu_assign_pointer() publishes it atomically,
 * and allocates nothing.  So the handle is not optimized for one record.
 * It holds no record inline, and its first record() allocates the
 * descriptor.
 *
 * A writer that records under a spinlock has two choices.  It initializes
 * the handle with a non-sleeping gfp_t, or it reserves its record bound
 * before it takes the lock.  Under a raw spinlock, only the reserve works:
 * the allocator cannot be called there.  On PREEMPT_RT, this also holds
 * under a bit spinlock.  So code that may run on PREEMPT_RT also reserves
 * before it takes a bit spinlock.
 *
 * A transaction of at most RCU_TXN_LOCAL_CAP records that must not fail is
 * initialized with rcu_txn_init_local() instead.  Its descriptor comes from
 * its CPU's pool.  See rcu_txn_init_local() in lib/rcu_txn.c for its limits.
 */

#include <linux/bug.h>
#include <linux/build_bug.h>
#include <linux/compiler.h>
#include <linux/errno.h>
#include <linux/gfp_types.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/types.h>

#ifdef CONFIG_DEBUG_RCU_TXN
#include <asm/current.h>
#endif

/*
 * RCU_TXN_WARN_ON() is a WARN_ON() that is built with CONFIG_DEBUG_RCU_TXN
 * only, like the other contract checks below.  It reports every occurrence.  A
 * once-only warning would hide the violations of every user but the first.
 */
#ifdef CONFIG_DEBUG_RCU_TXN
# define RCU_TXN_WARN_ON(cond)	WARN_ON(cond)
#else
# define RCU_TXN_WARN_ON(cond)	BUILD_BUG_ON_INVALID(cond)
#endif

/*
 * First capacity of an unreserved handle.  With its header, such a descriptor
 * fits a 256-byte allocation.  A transaction that records more should
 * rcu_txn_reserve() its bound rather than grow to it.
 */
#define RCU_TXN_CAP	4

/*
 * RCU pseudo-transaction (struct rcu_txn)
 * =======================================
 *
 * A growable transaction over a set of slots.  The handle is a small on-stack
 * object the embedder declares and initializes with rcu_txn_init().  Nothing
 * is allocated before the first record() or reserve(), so init cannot fail.
 *
 *   init() --> PREPARE --commit() or cancel()--> DONE
 *                 |                               ^
 *                 | reserve() or record()         |
 *                 | cannot allocate               |
 *                 v                               |
 *                OOM ---commit() or cancel()------+
 *
 * record() appends a record {slot, old, new} to the transaction's descriptor.
 * It installs nothing, so the descriptor may still move as it grows.  The
 * record set is frozen once commit() installs the proxies.  Records must
 * target pairwise-distinct slots: see rcu_txn_record().
 *
 * A handle ends in commit() or in cancel().  commit() publishes the record
 * set, and cancel() drops it.  Either one consumes the handle.  The handle
 * must be initialized again before it is reused.
 *
 * A handle belongs to the context that initialized it: one task, at one
 * level.  The levels are task, softirq and hardirq.  Every call on the
 * handle must come from there.  commit() and cancel() cannot run in NMI, so
 * a handle cannot be used there.
 *
 * OOM is sticky.  Once a reserve() or a record() has failed to allocate, later
 * ones do nothing.  commit() then publishes nothing and returns -ENOMEM.
 *
 * So an embedder may ignore the return values of reserve() and record().  It
 * tests only the return value of commit().
 *
 * This is not enough for an embedder that updates its own data while it
 * records.  An example is an element count.  A commit that fails does not
 * restore that data.  Such an embedder has two choices:
 *
 *   - test the return value of each record(), and stop at the first failure;
 *   - update its own data only after commit() has returned 0.
 *
 * A local handle allocates nothing.  It still enters the OOM state on a bug of
 * its caller, with a warning: see rcu_txn_init_local().  The bugs are:
 *
 *   - a record or a reserve beyond RCU_TXN_LOCAL_CAP;
 *   - an rcu_txn_init_local() from NMI;
 *   - an rcu_txn_init_local() on a CPU whose open local handles hold its
 *     whole pool.
 *
 * Each record carries its own tag: see rcu_txn_record().
 */

enum rcu_txn_state {
	RCU_TXN_PREPARE = 0,
	RCU_TXN_OOM,			/* sticky: commit() returns -ENOMEM */
	/*
	 * Terminal: commit() or cancel() consumed the handle.  Using it again
	 * without initializing it warns.
	 */
	RCU_TXN_DONE,
};

/*
 * The selector shared by the records of one transaction.  It indexes
 * rcu_txn_record::ptr[]: 0 selects the old target, 1 the new one.  See
 * "Store-release / load-acquire pairs" above.
 */
struct rcu_txn_group {
	unsigned long selector;
};

/*
 * Records are aligned on RCU_TXN_RECORD_ALIGN bytes.  The low bits of a
 * record's address (RCU_TXN_TAG_MASK) are thus free for the tag that marks
 * an installed proxy.
 */
#define RCU_TXN_RECORD_ALIGN	16
#define RCU_TXN_TAG_MASK	(RCU_TXN_RECORD_ALIGN - 1UL)

struct rcu_txn_record {
	void *ptr[2];			/* [0] old, [1] new; selector-indexed */
	struct rcu_txn_group *group;
	void __rcu **slot;		/* install / settle target */
	/*
	 * The slot's proxy tag: see rcu_txn_record().  It is per record, so
	 * that slots with different tags can share one transaction.  An example
	 * is a list that uses bit 0 and a table that uses bit 1.
	 */
	unsigned long tag;
} __aligned(RCU_TXN_RECORD_ALIGN);

/*
 * Transaction descriptor: the single allocation that carries a committed
 * transaction across its grace period.  It holds:
 *   - the flip group that every installed proxy reads;
 *   - the rcu_head that defers its reclaim;
 *   - the records, which installed proxies point to.
 * The first record() or reserve() allocates it.
 */
struct rcu_txn_desc {
	struct rcu_txn_group group;		/* read by installed proxies */
	struct rcu_head rcu_head;		/* deferred-free handle */
	unsigned int cap;			/* records it can hold */
	struct rcu_txn_record records[] __counted_by(cap);
};

/*
 * The records' offset and size are multiples of RCU_TXN_RECORD_ALIGN.
 * rcu_txn_desc_alloc() relies on this for their alignment.
 */
static_assert(!(offsetof(struct rcu_txn_desc, records) % RCU_TXN_RECORD_ALIGN));
static_assert(!(sizeof(struct rcu_txn_record) % RCU_TXN_RECORD_ALIGN));

/*
 * Transaction handle: a small on-stack object, private to one writer.
 */
struct rcu_txn {
	struct rcu_txn_record *records;	/* @desc's, NULL until allocated */
	struct rcu_txn_desc *desc;	/* NULL until first allocated */
	unsigned int nr;
	unsigned int cap;
	gfp_t gfp;			/* for the descriptor */
	enum rcu_txn_state state;
	bool disjoint;			/* declared slot-disjoint */
	bool local;			/* see rcu_txn_init_local() */
#ifdef CONFIG_DEBUG_RCU_TXN
	/* Task and context level that initialized and must drive the handle. */
	struct task_struct *owner;
	unsigned char owner_ctx;	/* an enum rcu_txn_ctx */
#endif
};

/*
 * Reader side
 * ===========
 *
 * A reader loads a transacted slot with rcu_dereference() and passes the slot
 * and the value to rcu_txn_resolve().  rcu_txn_dereference() does both.
 */

/**
 * rcu_txn_is_proxy() - is a slot's value an installed proxy?
 * @v: value loaded from a transacted slot
 * @tag: the slot's proxy tag
 *
 * A live value that an embedder stores in a transacted slot must not carry
 * all of @tag's bits.  See rcu_txn_record().
 *
 * Return: true if @v carries all of @tag's bits.
 */
static inline bool rcu_txn_is_proxy(const void *v, unsigned long tag)
{
	return ((unsigned long)v & tag) == tag;
}

/*
 * Return true if @v, loaded from a slot transacted under @tag, holds an
 * installed proxy.  Unlike rcu_txn_is_proxy(), return false under a zero
 * tag.  Every value carries all the bits of a zero tag, so no value can
 * be told apart as a proxy.  A zero tag is legal on a slot that no proxy
 * is installed to, such as the slot of a single-record commit.  The
 * checks must not warn there.
 */
static inline bool __rcu_txn_holds_proxy(const void *v, unsigned long tag)
{
	return tag && rcu_txn_is_proxy(v, tag);
}

/*
 * Recover the record's address from a slot value that holds an installed proxy.
 *
 * Subtract the tag rather than mask it off.  The compiler can fold a constant
 * @tag into the displacement of the loads that follow.  A mask would add one
 * operation to the reader's chain of dependent loads.  The two give the same
 * result: rcu_txn_is_proxy() has shown that every tag bit is set in @v.
 */
static inline struct rcu_txn_record *__rcu_txn_untag(void *v, unsigned long tag)
{
	return (struct rcu_txn_record *)((unsigned long)v - tag);
}

/*
 * Resolve the value @slot holds, within a resolve section.  See "Readers and
 * reclaim" above, and lib/rcu_txn.c.  This is out of line because a reader
 * only gets here while a commit is in flight on the slot.
 */
void *__rcu_txn_resolve_slow(void __rcu **slot, unsigned long tag);

/**
 * rcu_txn_resolve() - resolve a value loaded from a transacted slot
 * @slot: the slot
 * @v: value returned by rcu_dereference() on @slot
 * @tag: the slot's proxy tag
 *
 * Return the target that @v stands for: @v itself for a plain value.  An
 * installed proxy stands for the slot's old target before the flip, and for
 * its new target after it.
 *
 * For a proxy, load @slot again within a resolve section, and resolve what it
 * holds then.  A target settled in the meantime is returned as is.  See the
 * top of <linux/rcu_txn.h>.
 *
 * Context: Within the RCU read-side critical section that loaded @v, in any
 * context, NMI included.  RCU must watch the CPU.
 * Return: the slot's target.
 */
static inline void *rcu_txn_resolve(void __rcu **slot, void *v,
				    unsigned long tag)
{
	if (likely(!rcu_txn_is_proxy(v, tag)))
		return v;
	return __rcu_txn_resolve_slow(slot, tag);
}

/**
 * rcu_txn_dereference_check() - load and resolve a transacted pointer
 * @p: the RCU-protected pointer, a transacted slot
 * @tag: the slot's proxy tag
 * @c: condition under which the load is also legal, as for
 *     rcu_dereference_check()
 *
 * Return: the slot's target, with the type @p points to.
 */
#define rcu_txn_dereference_check(p, tag, c)				\
({									\
	void __rcu **__rcu_txn_s = rcu_txn_slot(&(p));			\
	void *__rcu_txn_v = rcu_dereference_check(*__rcu_txn_s, c);	\
									\
	__rcu_txn_v = rcu_txn_resolve(__rcu_txn_s, __rcu_txn_v, tag);	\
	(typeof(*(p)) __force __kernel *)__rcu_txn_v;			\
})

/**
 * rcu_txn_dereference() - load and resolve a transacted pointer
 * @p: the RCU-protected pointer, a transacted slot
 * @tag: the slot's proxy tag
 *
 * Load @p with rcu_dereference(), then resolve it with rcu_txn_resolve().
 *
 * A writer does not need it.  The writer excludes the slot's other writers.
 * So the slot holds no proxy outside the writer's own rcu_txn_commit().  The
 * writer loads the slot with rcu_dereference_protected() and does not resolve.
 *
 * Context: RCU read-side critical section.
 * Return: the slot's target, with the type @p points to.
 */
#define rcu_txn_dereference(p, tag)	rcu_txn_dereference_check(p, tag, 0)

/**
 * rcu_txn_dereference_acquire() - load a transacted pointer with a load-acquire
 * @p: the RCU-protected pointer, a transacted slot
 * @tag: the slot's proxy tag
 *
 * Like rcu_txn_dereference(), but load @p with smp_load_acquire().  The
 * reader's later loads are then ordered after this one.
 *
 * Use it when the reader loads several slots, and does not reach each one
 * through the value of the one before.  The two links of one node are an
 * example.  The reader then uses it for every such load but the last.  See
 * "Ordering" at the top of <linux/rcu_txn.h>.
 *
 * Context: RCU read-side critical section.
 * Return: the slot's target, with the type @p points to.
 */
#define rcu_txn_dereference_acquire(p, tag)				\
({									\
	void __rcu **__rcu_txn_s = rcu_txn_slot(&(p));			\
	void *__rcu_txn_v;						\
									\
	RCU_LOCKDEP_WARN(!rcu_read_lock_held(),				\
			 "suspicious rcu_txn_dereference_acquire() usage"); \
	/* Order the reader's later loads after this one. */		\
	__rcu_txn_v = unrcu_pointer(smp_load_acquire(__rcu_txn_s));	\
	__rcu_txn_v = rcu_txn_resolve(__rcu_txn_s, __rcu_txn_v, tag);	\
	(typeof(*(p)) __force __kernel *)__rcu_txn_v;			\
})

/*
 * Pick the optional lockdep condition of an iterator or of an accessor, as
 * list_for_each_entry_rcu() does.  Return the condition if one was given,
 * else 0.
 */
#define __rcu_txn_cond(cond...)			___rcu_txn_cond(0, ## cond, 0)
#define ___rcu_txn_cond(zero, cond, extra...)	((zero) || (cond))

/**
 * rcu_txn_slot() - convert the address of an RCU-protected pointer to a slot
 * @pp: address of an __rcu pointer, of any type
 *
 * This API takes every slot as a ``void __rcu **``.  Convert the address
 * of an embedder's typed pointer to that type.  Sparse first checks that the
 * pointer is __rcu.
 *
 * Return: @pp as a ``void __rcu **``.
 */
#define rcu_txn_slot(pp)						\
({									\
	typeof(pp) __rcu_txn_pp = (pp);					\
									\
	rcu_check_sparse(*__rcu_txn_pp, __rcu);				\
	(void __rcu **)__rcu_txn_pp;					\
})

/*
 * Record primitives
 * =================
 *
 * What the inline paths need: record(), and the commit of a single record.
 * The install and the flip are in lib/rcu_txn_internal.h.
 * __rcu_txn_commit_desc() in lib/rcu_txn.c calls them.
 */

/*
 * Set a record's {old, new, slot, tag}.  Install sets its group.
 */
static inline void __rcu_txn_record_set(struct rcu_txn_record *r,
					void __rcu **slot, void *old_ptr,
					void *new_ptr, unsigned long tag)
{
	r->ptr[0] = old_ptr;
	r->ptr[1] = new_ptr;
	r->slot = slot;
	r->tag = tag;
}

/*
 * Settle record @r's slot: store its new target there, over the proxy.
 */
static inline void __rcu_txn_record_settle(struct rcu_txn_record *r)
{
	/*
	 * Store-release of slot pairs with the reader's load that finds the
	 * target.  This is its first load of the slot, or the load-acquire of
	 * the slot in __rcu_txn_resolve_slow().
	 */
	rcu_assign_pointer(*r->slot, r->ptr[1]);
}

/*
 * CONFIG_DEBUG_RCU_TXN: checks of the single-writer contract.
 *
 * Writers must exclude each other.  The commit has no compare-and-swap at
 * install, no conflict detection and no abort.  So two writers on one slot
 * corrupt it, and a default build does not detect it.  There is also no
 * per-structure object in which to record an owner.  So the checks use the
 * two objects that exist:
 *
 *   - the handle.  Its owner is the task and the context level that
 *     initialized it.  The levels are task, softirq, hardirq and NMI.
 *     Every later call must run in that task, at that level: reserve,
 *     record, record_chain, load, commit and cancel.  So an interrupt
 *     handler must not drive the handle of the task that it interrupted.
 *
 *   - the slot.  Another writer shows in what the slot holds.  The comment
 *     of each __rcu_txn_excl_slot_*() helper says what the slot must hold
 *     at its step.  The helpers of install and settle are in
 *     lib/rcu_txn_internal.h.
 *
 *     The slot checks are best effort.  A check only sees what the slot
 *     holds when it loads the slot.  A store by another writer after that
 *     load, and before the commit's own store, is not reported.  The option
 *     does not turn the commit's stores into compare-and-swaps.  A debug
 *     build would then order them more strongly than a default build, and
 *     could hide an ordering bug.
 *
 * A violation warns.  The owner check and most slot checks name the handle
 * or the slot in their report.  The other checks are plain WARN_ON()s, which
 * give the file and line only.  Without the option there is no check, and
 * the handle has no owner fields.
 */

#ifdef CONFIG_DEBUG_RCU_TXN

/* The context levels of a CPU.  Each one can interrupt those before it. */
enum rcu_txn_ctx {
	RCU_TXN_CTX_TASK,
	RCU_TXN_CTX_SOFTIRQ,
	RCU_TXN_CTX_HARDIRQ,
	RCU_TXN_CTX_NMI,
	RCU_TXN_NR_CTX
};

/* Return the context level of the caller. */
static inline enum rcu_txn_ctx __rcu_txn_ctx(void)
{
	if (in_nmi())
		return RCU_TXN_CTX_NMI;
	if (in_hardirq())
		return RCU_TXN_CTX_HARDIRQ;
	if (in_serving_softirq())
		return RCU_TXN_CTX_SOFTIRQ;
	return RCU_TXN_CTX_TASK;
}

static inline void __rcu_txn_excl_claim(struct rcu_txn *t)
{
	t->owner = current;
	t->owner_ctx = __rcu_txn_ctx();
}

static inline void __rcu_txn_excl_owner(const struct rcu_txn *t,
					const char *what)
{
	WARN(t->owner != current || t->owner_ctx != __rcu_txn_ctx(),
	     "rcu_txn %p: %s in a task or at a context level other than the one that initialized the handle -- one transaction is driven end to end by one task, at one context level\n",
	     t, what);
}

/*
 * @slot must hold no proxy when it is recorded or installed to.  A proxy there
 * is another writer's, in the middle of its commit.  At install, it can also
 * be this transaction's own: it then recorded the slot twice.
 */
static inline void __rcu_txn_excl_slot_free(void __rcu **slot,
					    unsigned long tag, const char *what)
{
	void *v = rcu_access_pointer(*slot);

	WARN(__rcu_txn_holds_proxy(v, tag),
	     "rcu_txn: slot %p already holds an installed proxy (%p) at %s: another writer is mid-transaction on it, or this transaction recorded the slot twice\n",
	     slot, v, what);
}

/*
 * @r's slot must still hold the recorded old value.  A single-record commit
 * installs no proxy, so this is its only slot check at commit.
 */
static inline void __rcu_txn_excl_slot_unchanged(struct rcu_txn_record *r,
						 const char *what)
{
	void *v = rcu_access_pointer(*r->slot);

	WARN(v != r->ptr[0],
	     "rcu_txn: slot %p holds %p at %s, but %p was recorded as its old value: a concurrent writer changed it, or this transaction recorded the slot twice\n",
	     r->slot, v, what, r->ptr[0]);
}

#else	/* !CONFIG_DEBUG_RCU_TXN */

static inline void __rcu_txn_excl_claim(struct rcu_txn *t)
{
}

static inline void __rcu_txn_excl_owner(const struct rcu_txn *t,
					const char *what)
{
}

static inline void __rcu_txn_excl_slot_free(void __rcu **slot,
					    unsigned long tag, const char *what)
{
}

static inline void __rcu_txn_excl_slot_unchanged(struct rcu_txn_record *r,
						 const char *what)
{
}

#endif	/* CONFIG_DEBUG_RCU_TXN */

/*
 * Writer side
 * ===========
 *
 * The handle's contract is stated under "RCU pseudo-transaction" above.
 */

/**
 * rcu_txn_init() - initialize a transaction handle
 * @t: the handle
 * @gfp: allocation flags for the transaction's descriptor
 *
 * Allocates nothing, so it cannot fail.  @gfp is used by rcu_txn_reserve()
 * and by an rcu_txn_record() that finds the handle full.
 */
static inline void rcu_txn_init(struct rcu_txn *t, gfp_t gfp)
{
	memset(t, 0, sizeof(*t));
	t->state = RCU_TXN_PREPARE;
	t->gfp = gfp;
	__rcu_txn_excl_claim(t);
}

/*
 * The most records a local transaction can hold.  The largest operation of
 * <linux/rcu_txn_list.h>, a move, records six.  The two spare records let a
 * caller compose one more edit of two records with it, such as an add.
 */
#define RCU_TXN_LOCAL_CAP	8

/* See lib/rcu_txn.c. */
void rcu_txn_init_local(struct rcu_txn *t);

/*
 * Move the handle's records to a new descriptor holding at least @cap of them.
 * PREPARE only.  Return false if it cannot allocate.  The handle is then in
 * the RCU_TXN_OOM state.
 */
bool __rcu_txn_resize(struct rcu_txn *t, unsigned int cap);

/**
 * rcu_txn_reserve() - give the handle a descriptor for a number of records
 * @t: the handle
 * @cap: number of records the descriptor must hold
 *
 * Reserve room for @cap records, so that every record() within that bound
 * appends without allocating, and cannot fail.  An embedder whose record
 * count is bounded can reserve that bound before it takes its locks.  It may
 * sleep there, and a failure is easy to handle.  The reserve is optional:
 * record() grows the descriptor on demand.
 *
 * Reserving too few records is correct only where the caller may allocate
 * while it records: a record() beyond the reserve grows the descriptor there.
 * So a caller that records under a raw or a bit spinlock must reserve a true
 * upper bound of its records.  So must a caller that records under a
 * spinlock with a gfp_t that may sleep.
 *
 * Call after init and before commit.  A handle that already buffers records
 * grows to fit @cap.
 *
 * Context: May sleep if the handle's gfp_t allows it.
 * Return: true, or false if it cannot allocate, which is sticky.
 */
static inline bool rcu_txn_reserve(struct rcu_txn *t, unsigned int cap)
{
	if (unlikely(t->state != RCU_TXN_PREPARE)) {
		/* OOM is sticky.  DONE: commit() or cancel() consumed it. */
		WARN_ON_ONCE(t->state != RCU_TXN_OOM);
		return false;
	}
	__rcu_txn_excl_owner(t, "reserve()");
	if (t->records && cap <= t->cap)
		return true;		/* already large enough */
	return __rcu_txn_resize(t, cap);
}

/* Free a descriptor that installed no proxy: see lib/rcu_txn.c. */
void __rcu_txn_free_desc(struct rcu_txn_desc *desc);

/* Put a local descriptor that installed no proxy back in its pool. */
void __rcu_txn_local_put(struct rcu_txn_desc *desc);

/*
 * Release the handle's descriptor, if it has one.  None of its proxies was
 * installed, so no grace period is owed.  A local handle puts its
 * descriptor back in its pool at once.  Any other descriptor is still
 * freed late: see __rcu_txn_free_desc().
 */
static inline void __rcu_txn_release_desc(struct rcu_txn *t)
{
	if (!t->desc)
		return;
	if (t->local)
		__rcu_txn_local_put(t->desc);
	else
		__rcu_txn_free_desc(t->desc);
}

/*
 * Mark the handle consumed by commit() or by cancel().  It no longer owns a
 * descriptor.  A local handle enables preemption again.
 */
static inline void __rcu_txn_done(struct rcu_txn *t)
{
	t->desc = NULL;
	t->records = NULL;
	t->nr = 0;
	t->state = RCU_TXN_DONE;
	if (t->local)
		preempt_enable();
}

/*
 * Return this transaction's record for @slot, or NULL.  The scan is linear:
 * O(nr) per call and O(nr^2) to build a write set.  The next record() may
 * grow the descriptor and move the records.  Use the returned pointer before
 * recording again.
 */
static inline struct rcu_txn_record *__rcu_txn_scan(const struct rcu_txn *t,
						    void __rcu **slot)
{
	unsigned int i;

	for (i = 0; i < t->nr; i++)
		if (t->records[i].slot == slot)
			return &t->records[i];
	return NULL;
}

/*
 * Grow a full handle: double its capacity, or give an unreserved handle its
 * first RCU_TXN_CAP records.  Return false if it cannot allocate.
 *
 * This is out of line.  With this path in its body, the compiler would not
 * inline rcu_txn_record().  Every recorded edge would then pay a call for an
 * append of five stores.
 */
bool __rcu_txn_grow(struct rcu_txn *t);

/**
 * rcu_txn_record() - record one edge of a transaction
 * @t: the handle
 * @slot: the slot to switch
 * @old_ptr: the slot's current target
 * @new_ptr: the target the transaction gives it
 * @tag: the slot's proxy tag
 *
 * Record that the transaction switches @slot from @old_ptr to @new_ptr.
 *
 * @tag is OR'd into the proxy value installed in @slot.  The slot's readers
 * recognise the proxy by it.  It is for instance a reserved type code, or a
 * list's bit 0.  It must be within RCU_TXN_TAG_MASK.  The writers and the
 * readers of a slot use the same tag.  A slot that readers resolve needs a
 * nonzero tag: every value carries all the bits of a zero tag, so
 * rcu_txn_resolve() would take each value for a proxy.
 *
 * Neither @old_ptr nor @new_ptr may carry all of @tag's bits.  After settle,
 * the slot holds @new_ptr directly.  If @new_ptr carried them, every later
 * reader would resolve it as a proxy, and dereference a wrong address.
 *
 * Records must target pairwise-distinct slots: record() does not look for an
 * earlier record of the same slot.  Use rcu_txn_record_chain() when the same
 * slot may be written twice.
 *
 * A slot recorded twice gets two records.  Readers can then see the slot go
 * back from its final target to an intermediate one.  After the flip, the
 * first settle stores the first record's new target over the second proxy.
 * If the second record was computed from the committed value, the first edit
 * is also lost.  CONFIG_DEBUG_RCU_TXN warns about it at commit.
 *
 * Call this before commit().  On a handle in the OOM state it does nothing.
 *
 * Context: The caller excludes other writers of @slot.  May sleep if the
 * handle is full and its gfp_t allows it.
 * Return: true, or false if it cannot allocate, which is sticky.
 */
static inline bool rcu_txn_record(struct rcu_txn *t, void __rcu **slot,
				  void *old_ptr, void *new_ptr,
				  unsigned long tag)
{
	struct rcu_txn_record *r;

	if (unlikely(t->state != RCU_TXN_PREPARE)) {
		/* OOM is sticky.  DONE: commit() or cancel() consumed it. */
		WARN_ON_ONCE(t->state != RCU_TXN_OOM);
		return false;
	}
	/* Neither value may look like a proxy under @tag. */
	RCU_TXN_WARN_ON(__rcu_txn_holds_proxy(old_ptr, tag));
	RCU_TXN_WARN_ON(__rcu_txn_holds_proxy(new_ptr, tag));
	__rcu_txn_excl_owner(t, "record()");
	__rcu_txn_excl_slot_free(slot, tag, "record()");
	if (unlikely(t->nr == t->cap) && !__rcu_txn_grow(t))
		return false;			/* OOM, now sticky */
	r = &t->records[t->nr++];
	__rcu_txn_record_set(r, slot, old_ptr, new_ptr, tag);
	return true;
}

/*
 * Read-your-own-writes pair (rcu_txn_load() / rcu_txn_record_chain())
 * ====================================================================
 *
 * This pair lets one transaction write the same slot twice.  rcu_txn_load()
 * returns the value that the transaction will leave in a slot.
 * rcu_txn_record_chain() then updates the slot's pending record, instead of
 * adding a second one:
 *
 *     old = rcu_txn_load(t, slot, TAG);
 *     rcu_txn_record_chain(t, slot, old, f(old), TAG);
 *
 * The transaction then keeps at most one record per slot.  For example,
 * deleting two adjacent nodes of a list in one transaction writes the
 * predecessor's next slot twice.  The first store skips one node, the second
 * skips the other.
 *
 * rcu_txn_record() is for slots that are distinct by construction, such as
 * the two edges that a list operation records.  Unlike the pair, it pays no
 * scan per store.
 *
 * There is no read set: a load records nothing and is not validated, since a
 * single writer has nothing to validate against.
 *
 * The pair sees a pending write only through rcu_txn_load().  A list
 * computes a new next pointer from a neighbour's pointer.  If it loads that
 * neighbour's slot directly, it misses a write pending on it.  Such an
 * embedder must also traverse with rcu_txn_load().
 *
 * After an OOM, the failed record() and every later one store nothing.  A
 * load() of such a slot then returns an older value.  An embedder that
 * updates its own data while it records must read "OOM is sticky" above.
 */

/**
 * rcu_txn_declare_disjoint() - declare the write set slot-disjoint
 * @t: the handle
 *
 * Declare that no slot is recorded twice.  rcu_txn_load() and
 * rcu_txn_record_chain() then skip their scan of the records so far.  The
 * scan is linear, so it costs more as the transaction grows.
 *
 * Distinctness is about slot addresses, not about the nodes edited.  Two
 * operations on distinct nodes may write the same slot.  The deletion of two
 * adjacent nodes of a list does.
 *
 * Recording a slot twice on such a handle breaks the rule of rcu_txn_record(),
 * with the consequence stated there.  CONFIG_DEBUG_RCU_TXN warns about it at
 * the offending rcu_txn_load() or rcu_txn_record_chain().
 *
 * Call after init and before the first record().  On a handle whose reserve()
 * failed it does nothing: the failure is sticky, and commit() reports it.
 */
static inline void rcu_txn_declare_disjoint(struct rcu_txn *t)
{
	if (t->state == RCU_TXN_OOM)
		return;
	/* Later, the records so far would no longer be looked up. */
	if (WARN_ON_ONCE(t->state != RCU_TXN_PREPARE || t->nr))
		return;
	t->disjoint = true;
}

/*
 * On a handle declared disjoint, warn when a load or a record targets a slot
 * that the transaction has already recorded.  The load would return the
 * committed value where its caller expects the pending one, and the record
 * would install a second proxy on the slot.
 */
#ifdef CONFIG_DEBUG_RCU_TXN
static inline void __rcu_txn_disjoint_check(const struct rcu_txn *t,
					    void __rcu **slot, const char *what)
{
	WARN(t->disjoint && __rcu_txn_scan(t, slot),
	     "rcu_txn %p: slot %p is already recorded at %s, on a handle declared disjoint\n",
	     t, slot, what);
}
#else
static inline void __rcu_txn_disjoint_check(const struct rcu_txn *t,
					    void __rcu **slot, const char *what)
{
}
#endif

/**
 * rcu_txn_load() - load a slot as the transaction will leave it
 * @t: the handle
 * @slot: the slot
 * @tag: the slot's proxy tag, used by the debug checks only
 *
 * Return the pending new value of the transaction's record for @slot, if it
 * has one.  Otherwise return the slot's current value.  A handle declared
 * disjoint always returns the current value.
 *
 * CONFIG_DEBUG_RCU_TXN checks that an unrecorded slot holds no proxy under
 * @tag.  A proxy there is another writer's.  This writer's earlier
 * transactions settled before their commit() returned.
 *
 * Context: The caller excludes other writers of @slot.
 * Return: the pending or the current value of @slot, as described above.
 */
static inline void *rcu_txn_load(struct rcu_txn *t, void __rcu **slot,
				 unsigned long tag)
{
	struct rcu_txn_record *r;
	void *v;

	__rcu_txn_excl_owner(t, "load()");
	/* A consumed handle has no record left: it reads committed values. */
	WARN_ON_ONCE(t->state == RCU_TXN_DONE);
	if (!t->disjoint) {
		r = __rcu_txn_scan(t, slot);
		if (r)
			return r->ptr[1];	/* our own pending write */
	}
	__rcu_txn_disjoint_check(t, slot, "load()");
	v = rcu_dereference_protected(*slot, 1);
	RCU_TXN_WARN_ON(__rcu_txn_holds_proxy(v, tag));
	return v;
}

/*
 * The read-your-own-writes half of rcu_txn_record_chain(): update this
 * transaction's record for @slot, or append one if it has none.
 */
static inline bool __rcu_txn_chain(struct rcu_txn *t, void __rcu **slot,
				   void *old_ptr, void *new_ptr,
				   unsigned long tag)
{
	struct rcu_txn_record *r;

	r = __rcu_txn_scan(t, slot);
	if (!r)
		return rcu_txn_record(t, slot, old_ptr, new_ptr, tag);
	RCU_TXN_WARN_ON(r->tag != tag);
	/* The caller must have read its own write. */
	RCU_TXN_WARN_ON(r->ptr[1] != old_ptr);
	/* A tagged value would pass for a proxy once committed. */
	RCU_TXN_WARN_ON(__rcu_txn_holds_proxy(new_ptr, tag));
	r->ptr[1] = new_ptr;		/* committed old preserved */
	return true;
}

/**
 * rcu_txn_record_chain() - record an edge on a slot that may repeat
 * @t: the handle
 * @slot: the slot to switch
 * @old_ptr: what rcu_txn_load() returned for @slot
 * @new_ptr: the target the transaction gives it
 * @tag: the slot's proxy tag
 *
 * Record that the transaction switches @slot from @old_ptr to @new_ptr.  If
 * the transaction already has a record for @slot, update it: that record
 * keeps its old value and takes @new_ptr.  Otherwise, append a record as
 * rcu_txn_record() does.  See "Read-your-own-writes pair" in
 * <linux/rcu_txn.h>.
 *
 * When it updates a record, @old_ptr should be that record's pending value.
 * A different @old_ptr means that the caller computed @new_ptr from a stale
 * read.  CONFIG_DEBUG_RCU_TXN warns about it.
 *
 * Context: As rcu_txn_record().
 * Return: As rcu_txn_record().
 */
static inline bool rcu_txn_record_chain(struct rcu_txn *t, void __rcu **slot,
					void *old_ptr, void *new_ptr,
					unsigned long tag)
{
	if (unlikely(t->state != RCU_TXN_PREPARE)) {
		/* OOM is sticky.  DONE: commit() or cancel() consumed it. */
		WARN_ON_ONCE(t->state != RCU_TXN_OOM);
		return false;
	}
	__rcu_txn_excl_owner(t, "record_chain()");
	if (t->disjoint) {		/* no slot repeats: skip the lookup */
		__rcu_txn_disjoint_check(t, slot, "record_chain()");
		return rcu_txn_record(t, slot, old_ptr, new_ptr, tag);
	}
	return __rcu_txn_chain(t, slot, old_ptr, new_ptr, tag);
}

/*
 * Return true once a reserve() or a record() of @t has failed to allocate.
 * The later records are dropped, and commit() returns -ENOMEM.
 * rcu_txn_load() then returns the committed value of a slot whose record was
 * dropped.  A caller that checks the state of a node it recorded can use this
 * to tell an OOM from a bug.
 */
static inline bool __rcu_txn_oom(const struct rcu_txn *t)
{
	return t->state == RCU_TXN_OOM;
}

/**
 * rcu_txn_cancel() - drop a transaction instead of committing it
 * @t: the handle
 *
 * Drop the records.  Nothing is published.  The descriptor is freed as
 * described at __rcu_txn_free_desc(), in lib/rcu_txn.c.  A local handle's
 * descriptor goes back to its pool instead, and preemption is enabled again.
 * cancel() consumes the handle.
 *
 * A handle must end in commit() or in cancel().  A handle that is merely
 * dropped leaks its descriptor.  A handle in the OOM state may be cancelled
 * as well.
 *
 * Only the records are dropped: what an embedder changed outside the
 * transaction as it recorded is not rolled back.
 *
 * Context: Does not sleep, and may be called under a raw or a bit spinlock.
 * Any context but NMI: it may call kfree_rcu().
 */
static inline void rcu_txn_cancel(struct rcu_txn *t)
{
	__rcu_txn_excl_owner(t, "cancel()");
	/* A consumed handle must be initialized again before reuse. */
	if (WARN_ON_ONCE(t->state == RCU_TXN_DONE))
		return;
	__rcu_txn_release_desc(t);
	__rcu_txn_done(t);
}

/*
 * Install, commit and settle the first @nr records of @desc.  Then free
 * @desc after a grace period.  This is the commit of a transaction of two
 * records or more, which installs proxies.  If @local, @desc is a local
 * handle's, and goes back to its pool instead.
 */
void __rcu_txn_commit_desc(struct rcu_txn_desc *desc, unsigned int nr,
			   bool local);

/**
 * rcu_txn_commit() - commit a transaction
 * @t: the handle
 *
 * Publish the record set, in the three steps described at the top of this
 * file.  With one record, install no proxy: one store-release to the slot is
 * the whole commit.  An empty transaction publishes nothing.  commit()
 * consumes the handle.
 *
 * The descriptor is freed with kfree_rcu(), whatever the number of records.
 * A local handle's descriptor goes back to its pool instead: see
 * rcu_txn_init_local().
 *
 * Context: The caller excludes other writers of the recorded slots.  Does not
 * sleep, and may be called under a raw or a bit spinlock.  Any context but
 * NMI: it may call kfree_rcu().
 * Return: 0 on success.  -ENOMEM if a reserve() or a record() of this
 * transaction failed: nothing is published then.  A local handle also
 * returns -ENOMEM after one of the bugs listed at rcu_txn_init_local().
 * -EINVAL, with a warning, if the handle was already consumed.
 */
static inline int rcu_txn_commit(struct rcu_txn *t)
{
	const unsigned int nr = t->nr;

	__rcu_txn_excl_owner(t, "commit()");
	/* A consumed handle must be initialized again before reuse. */
	if (WARN_ON_ONCE(t->state == RCU_TXN_DONE))
		return -EINVAL;
	if (unlikely(t->state == RCU_TXN_OOM)) {
		rcu_txn_cancel(t);
		return -ENOMEM;
	}
	if (nr <= 1) {
		if (nr == 1) {
			struct rcu_txn_record *r = &t->records[0];

			/* One record: its settle store is the whole commit. */
			__rcu_txn_excl_slot_unchanged(r, "commit");
			__rcu_txn_record_settle(r);
		}
		__rcu_txn_release_desc(t);
	} else {
		__rcu_txn_commit_desc(t->desc, nr, t->local);
	}
	__rcu_txn_done(t);
	return 0;
}

#endif /* _LINUX_RCU_TXN_H */
