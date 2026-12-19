// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Single-writer RCU pseudo-transactions: the out-of-line paths
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 *
 * The inline paths are in <linux/rcu_txn.h>.  What lives here is what
 * allocates a transaction's descriptor, and the commit that installs proxies.
 */

#include <linux/align.h>
#include <linux/bug.h>
#include <linux/cache.h>
#include <linux/export.h>
#include <linux/math.h>
#include <linux/overflow.h>
#include <linux/rcu_txn.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "rcu_txn_internal.h"

/*
 * Allocate a transaction descriptor for at least @cap records, with its flip
 * group initialized.  Its capacity is what the allocation holds, which may be
 * more.  Return NULL if it cannot allocate.
 *
 * The descriptor needs two alignments:
 *
 * - RCU_TXN_RECORD_ALIGN (16 bytes) for its records.  A proxy is the address
 *   of a record plus a tag, so the low bits of that address must be zero.
 * - A cache line (SMP_CACHE_BYTES) for the descriptor as a whole.  Readers
 *   on other CPUs read its flip group and its records through installed
 *   proxies.  If the descriptor shared a cache line with another object,
 *   writes to that object would slow these readers down (false sharing).
 *
 * kmalloc() aligns an object at least on the largest power of two that
 * divides its size.  So the size is made a multiple of both alignments:
 *
 * - The size of a record is a multiple of RCU_TXN_RECORD_ALIGN, and so is
 *   the offset of the records.  The static_assert()s that follow struct
 *   rcu_txn_desc check both.  So the size of a descriptor is a multiple of
 *   RCU_TXN_RECORD_ALIGN too.
 * - The size is rounded up to a multiple of SMP_CACHE_BYTES below.
 *
 * kmalloc_size_roundup() then keeps the size a multiple of both.  It returns
 * a power of two, or 96, or 192.  A power of two keeps both.  96 is a
 * multiple of 32, and no multiple of a larger cache line size is rounded up
 * to 96.  192 is a multiple of 64, and no multiple of a larger cache line
 * size is rounded up to 192.
 */
static struct rcu_txn_desc *rcu_txn_desc_alloc(unsigned int cap, gfp_t gfp)
{
	struct rcu_txn_desc *desc;
	size_t size;

	/* An overflow saturates, and kmalloc() then fails. */
	size = size_add(struct_size(desc, records, cap), SMP_CACHE_BYTES - 1);
	size = kmalloc_size_roundup(round_down(size, SMP_CACHE_BYTES));
	desc = kmalloc(size, gfp);
	if (!desc)
		return NULL;
	WARN_ON_ONCE(!IS_ALIGNED((unsigned long)desc, SMP_CACHE_BYTES));
	__rcu_txn_group_init(&desc->group);
	desc->cap = (size - sizeof(*desc)) / sizeof(desc->records[0]);
	return desc;
}

/*
 * Free a descriptor that installed no proxy.  It owes no grace period.  It is
 * still freed with kfree_rcu(), because commit() and cancel() may run under a
 * raw or a bit spinlock.  kfree_rcu() is allowed under both.  kfree() is not
 * allowed under a raw spinlock.  Once the per-CPU sheaves are full, SLUB takes
 * a spinlock_t, and PROVE_RAW_LOCK_NESTING reports it.  On PREEMPT_RT, this
 * also holds under a bit spinlock.
 */
void __rcu_txn_free_desc(struct rcu_txn_desc *desc)
{
	kfree_rcu(desc, rcu_head);
}
EXPORT_SYMBOL_GPL(__rcu_txn_free_desc);

/* See <linux/rcu_txn.h>. */
bool __rcu_txn_resize(struct rcu_txn *t, unsigned int cap)
{
	struct rcu_txn_desc *desc;

	desc = rcu_txn_desc_alloc(cap, t->gfp);
	if (!desc)
		goto fail;
	if (t->nr)		/* @records is NULL until first allocated */
		memcpy(desc->records, t->records,
		       (size_t)t->nr * sizeof(*desc->records));
	if (t->desc)		/* NULL until first allocated */
		__rcu_txn_free_desc(t->desc);	/* record() may hold a lock */
	t->desc = desc;
	t->records = desc->records;
	t->cap = desc->cap;
	return true;

fail:
	t->state = RCU_TXN_OOM;	/* sticky */
	return false;
}
EXPORT_SYMBOL_GPL(__rcu_txn_resize);

/* See <linux/rcu_txn.h>. */
bool __rcu_txn_grow(struct rcu_txn *t)
{
	return __rcu_txn_resize(t, t->cap ? t->cap * 2 : RCU_TXN_CAP);
}
EXPORT_SYMBOL_GPL(__rcu_txn_grow);

/* See <linux/rcu_txn.h>. */
void __rcu_txn_commit_desc(struct rcu_txn_desc *desc, unsigned int nr)
{
	struct rcu_txn_record *records = desc->records;
	unsigned int i;

	__rcu_txn_assert_distinct_slots(records, nr);
	/* Install: readers still resolve to old, the selector being 0. */
	for (i = 0; i < nr; i++) {
		__rcu_txn_excl_slot_installable(&records[i]);
		__rcu_txn_record_install(&desc->group, &records[i]);
	}
	/* Commit: the flip.  Every proxy resolves to new. */
	__rcu_txn_group_commit(&desc->group);
	/* Settle. */
	for (i = 0; i < nr; i++) {
		__rcu_txn_excl_slot_ours(&records[i]);
		__rcu_txn_record_settle(&records[i]);
	}
	/* A reader may still hold a proxy, which points into the descriptor. */
	kfree_rcu(desc, rcu_head);
}
EXPORT_SYMBOL_GPL(__rcu_txn_commit_desc);
