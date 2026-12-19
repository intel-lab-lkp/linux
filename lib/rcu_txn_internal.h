/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Single-writer RCU pseudo-transactions: the steps of a commit
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 */
#ifndef _LIB_RCU_TXN_INTERNAL_H
#define _LIB_RCU_TXN_INTERNAL_H

/*
 * The steps of a commit that installs proxies, and the resolve sections that
 * proxies are read in.  See __rcu_txn_commit_desc() in rcu_txn.c.  The KUnit
 * tests include this as well.  They stage a transaction between two steps,
 * and hold resolve sections open.
 */

#include <linux/rcu_txn.h>

/*
 * Resolve a proxy to its current target.
 *
 * The selector is read with a load-acquire, even though it indexes
 * proxy->ptr[] directly and so gives an address dependency.  The dependency
 * is not enough, for two reasons.  The reader's later loads need not depend
 * on the target.  And as the selector is 0 or 1, a compiler may turn the
 * index into a branch.
 *
 * @proxy must come from a load-acquire of its slot, within the same resolve
 * section as this call.  That load orders the loads below after it.  What
 * else orders them is described under "Store-release / load-acquire pairs" at
 * the top of <linux/rcu_txn.h>.
 */
static inline void *__rcu_txn_proxy_resolve(const struct rcu_txn_record *proxy)
{
	unsigned long sel;

	/*
	 * Load-acquire (A) pairs with the store-release (B) of
	 * __rcu_txn_group_commit().  It also orders the load of the target.
	 */
	sel = smp_load_acquire(&proxy->group->selector);
	return proxy->ptr[sel];
}

/*
 * Resolve sections: see lib/rcu_txn.c.  The KUnit tests hold sections open
 * with these two.
 */

/*
 * Enter a resolve section.  Interrupts must be disabled.  Return its SRCU
 * index.
 */
int __rcu_txn_resolve_enter(void);

/* Leave the section of @idx, which __rcu_txn_resolve_enter() returned. */
void __rcu_txn_resolve_exit(int idx);

/*
 * Make every reader that resolves a proxy wait @us microseconds before it
 * enters its resolve section.  This widens the window between the reader's
 * first load of the slot and its section.  A reader that resolved a value
 * loaded in that window would then often read a reused record.  0 removes
 * the delay.  This exists only with CONFIG_KUNIT.
 */
void __rcu_txn_set_resolve_delay(unsigned int us);

/*
 * Wait for the resolve sections in flight, without sleeping.  On return, no
 * reader still reads a record whose slot was settled before the call.  A
 * reader may still hold the tagged pointer it loaded earlier.  It never
 * dereferences it.  Call this from any context except NMI and a resolve
 * section.  It disables interrupts while it waits.
 */
void __rcu_txn_synchronize_resolve(void);

/*
 * The number of descriptors in a CPU's pool, for local transactions.  It
 * covers the open handles of every context of that CPU, and the descriptors
 * that wait for a grace period.  See "Local transactions" in lib/rcu_txn.c.
 */
#define RCU_TXN_LOCAL_POOL	64

/*
 * Give a local handle's descriptor back to its pool.  All its proxies must be
 * settled.  The descriptor is free again a grace period later, or earlier if a
 * steal takes it back.
 */
void __rcu_txn_local_retire(struct rcu_txn_desc *desc);

/*
 * Count the descriptors of this CPU's pool that no handle holds: free, settled
 * or in a batch.  Return RCU_TXN_LOCAL_POOL when no handle of this CPU is in
 * flight.  A lost descriptor, or one in two lists, gives another count.  The
 * caller must stay on its CPU.
 */
unsigned int __rcu_txn_local_count(void);

/* Return the number of steals so far, summed over every CPU. */
unsigned long __rcu_txn_local_steals(void);

/*
 * Set a function that every pool calls between marking a batch queued and
 * calling call_rcu_hurry() on that batch.  A KUnit test uses it to act in
 * that window, as an interrupt would.  This exists only with CONFIG_KUNIT.
 *
 * The function gets @arg.  It runs on the pool's CPU, with preemption
 * disabled, in the context that queued the batch.  Interrupts are as the
 * caller of the pool had them.  A NULL @fn removes the function, then waits
 * until no CPU still runs the old one.  So a call with a NULL @fn may sleep.
 */
void __rcu_txn_local_set_window_hook(void (*fn)(void *arg), void *arg);

static inline void __rcu_txn_group_init(struct rcu_txn_group *group)
{
	group->selector = 0;
}

/*
 * Commit the flip group: this is the flip.  Call it once every record is
 * installed.  See "Store-release / load-acquire pairs" in <linux/rcu_txn.h>.
 */
static inline void __rcu_txn_group_commit(struct rcu_txn_group *group)
{
	/*
	 * Store-release (B) pairs with the load-acquire (A) of
	 * __rcu_txn_proxy_resolve().
	 */
	smp_store_release(&group->selector, 1);
}

/*
 * Install record @r's tagged proxy into its slot, bound to flip group @group.
 * Readers resolve it to old until the group commits.  The installed value is
 * @r's address OR'd with the record's tag.
 */
static inline void __rcu_txn_record_install(struct rcu_txn_group *group,
					    struct rcu_txn_record *r)
{
	/*
	 * The tag must be non-zero and within RCU_TXN_TAG_MASK.  Every value
	 * matches a zero tag: see __rcu_txn_holds_proxy().  Readers would
	 * then resolve plain values as proxies.
	 */
	RCU_TXN_WARN_ON(!r->tag || (r->tag & ~RCU_TXN_TAG_MASK));
	/*
	 * No bit of the tag may be set in the record's address.  The OR would
	 * leave such a bit as it is.  __rcu_txn_untag() would then subtract
	 * to a wrong address.
	 */
	RCU_TXN_WARN_ON((unsigned long)r & r->tag);
	r->group = group;
	/*
	 * Store-release of slot pairs with the load-acquire of the slot in
	 * __rcu_txn_resolve_slow().  A reader dereferences only the proxy
	 * that this load returns.
	 */
	rcu_assign_pointer(*r->slot, (void *)((unsigned long)r | r->tag));
}

/*
 * The install and settle checks of CONFIG_DEBUG_RCU_TXN: see
 * <linux/rcu_txn.h>.
 */
#ifdef CONFIG_DEBUG_RCU_TXN

/* At settle, @r's slot must still hold the proxy this writer installed. */
static inline void __rcu_txn_excl_slot_ours(struct rcu_txn_record *r)
{
	void *want = (void *)((unsigned long)r | r->tag);
	void *v = rcu_access_pointer(*r->slot);

	WARN(v != want,
	     "rcu_txn: slot %p holds %p at settle, expected our installed proxy %p: a concurrent writer overwrote it, or this transaction recorded the slot twice\n",
	     r->slot, v, want);
}

/*
 * At the multi-record install, @r's slot must hold no proxy.  It must also
 * still hold the recorded old value.
 *
 * The value check catches a lost update.  Another writer committed on the
 * slot after this transaction's record() and before its install.  It left a
 * plain value, so the no-proxy check passes.  Installing would make readers
 * see the recorded old value again.  The settle would then overwrite the
 * other writer's value.
 *
 * A correct single-writer program never trips it.  This transaction has not
 * written the slot yet.  The writer's earlier transactions settled before
 * they returned.  Chaining keeps the committed old value in ptr[0].
 */
static inline void __rcu_txn_excl_slot_installable(struct rcu_txn_record *r)
{
	__rcu_txn_excl_slot_free(r->slot, r->tag, "install");
	__rcu_txn_excl_slot_unchanged(r, "install");
}

/*
 * Records must target pairwise-distinct slots: see rcu_txn_record().  They are
 * in record order, not sorted by slot, so check every pair.
 */
static inline void
__rcu_txn_assert_distinct_slots(const struct rcu_txn_record *records,
				unsigned int nr)
{
	unsigned int i, j;

	for (i = 1; i < nr; i++)
		for (j = 0; j < i; j++)
			WARN_ON(records[i].slot == records[j].slot);
}

#else	/* !CONFIG_DEBUG_RCU_TXN */

static inline void __rcu_txn_excl_slot_ours(struct rcu_txn_record *r)
{
}

static inline void __rcu_txn_excl_slot_installable(struct rcu_txn_record *r)
{
}

static inline void
__rcu_txn_assert_distinct_slots(const struct rcu_txn_record *records,
				unsigned int nr)
{
}

#endif	/* CONFIG_DEBUG_RCU_TXN */

#endif /* _LIB_RCU_TXN_INTERNAL_H */
