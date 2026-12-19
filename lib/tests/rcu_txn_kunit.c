// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * KUnit tests of the single-writer RCU pseudo-transactions
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 */

#include <kunit/test.h>
#include <linux/align.h>
#include <linux/bug.h>
#include <linux/cache.h>
#include <linux/cpumask.h>
#include <linux/debug_locks.h>
#include <linux/delay.h>
#include <linux/irqflags.h>
#include <linux/kthread.h>
#include <linux/list_bl.h>
#include <linux/module.h>
#include <linux/panic.h>
#include <linux/rcu_txn.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/task.h>
#include <linux/string.h>

#include "../rcu_txn_internal.h"	/* the steps of a commit */

/* The proxy tag: bit 0.  No T() value below carries it. */
#define TAG	1UL

/* Opaque slot values with the tag bit clear. */
#define T(n)	((void *)(((unsigned long)(n) + 1) << 8))

/*
 * Without __WARN_FLAGS, WARN_ON_ONCE() uses DO_ONCE_LITE_IF(), which marks the
 * warning done even when KUnit suppresses it.  A later run of the suite then
 * sees none, so check for at most one.  With __WARN_FLAGS, report_bug() checks
 * for suppression first.  A suppressed warning then does not use up its one
 * warning, and the count is exact.
 */
#ifdef __WARN_FLAGS
# define EXPECT_ONE_WARNING(test)					\
	KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1)
#else
# define EXPECT_ONE_WARNING(test)					\
	KUNIT_EXPECT_LE(test, KUNIT_SUPPRESSED_WARNING_COUNT(), 1)
#endif

/*
 * Each test is the only writer of the structures it builds.  It reads them
 * as a writer, outside of any RCU read-side critical section.  It uses
 * rcu_access_pointer(), or rcu_txn_dereference_check() with a true condition.
 *
 * Some tests read as a reader instead, through read_slot() below.  They check
 * what they read only after rcu_read_unlock(), because a failed
 * KUNIT_EXPECT_*() may sleep: it allocates with GFP_KERNEL.
 */

/* Load @slot and resolve it, as a reader does. */
static void *read_slot(void __rcu **slot)
{
	void *v;

	rcu_read_lock();
	v = rcu_txn_resolve(slot, rcu_dereference(*slot), TAG);
	rcu_read_unlock();
	return v;		/* a test value: never dereferenced */
}

/* Load @slot with a load-acquire and resolve it, as a reader does. */
static void *read_slot_acquire(void __rcu **slot)
{
	void *v;

	rcu_read_lock();
	v = rcu_txn_dereference_acquire(*slot, TAG);
	rcu_read_unlock();
	return v;		/* a test value: never dereferenced */
}

/* One record: the commit stores the new target directly, with no proxy. */
static void rcu_txn_test_single_record(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, rcu_txn_reserve(&txn, 4));
	rcu_txn_record(&txn, &slot, T(0), T(1), TAG);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(slot), T(1));
	KUNIT_EXPECT_FALSE(test,
			   rcu_txn_is_proxy(rcu_access_pointer(slot), TAG));
}

/* Two records or more: the commit uses proxies.  Check the settled values. */
static void rcu_txn_test_multi_record(struct kunit *test)
{
	void __rcu *s1 = RCU_INITIALIZER(T(0));
	void __rcu *s2 = RCU_INITIALIZER(T(1));
	void __rcu *s3 = RCU_INITIALIZER(T(2));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_reserve(&txn, 4);
	rcu_txn_record(&txn, &s1, T(0), T(10), TAG);
	rcu_txn_record(&txn, &s2, T(1), T(11), TAG);
	rcu_txn_record(&txn, &s3, T(2), T(12), TAG);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(10));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(11));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s3), T(12));
}

/*
 * Run the three steps of a commit by hand.  Check what a reader resolves
 * after each one.
 */
static void rcu_txn_test_commit_steps(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_group group;
	struct rcu_txn_record rec;

	__rcu_txn_group_init(&group);
	__rcu_txn_record_set(&rec, &slot, T(0), T(1), TAG);
	__rcu_txn_record_install(&group, &rec);
	KUNIT_EXPECT_TRUE(test,
			  rcu_txn_is_proxy(rcu_access_pointer(slot), TAG));
	KUNIT_EXPECT_PTR_EQ(test, read_slot(&slot), T(0));
	KUNIT_EXPECT_PTR_EQ(test, read_slot_acquire(&slot), T(0));
	__rcu_txn_group_commit(&group);
	KUNIT_EXPECT_TRUE(test,
			  rcu_txn_is_proxy(rcu_access_pointer(slot), TAG));
	KUNIT_EXPECT_PTR_EQ(test, read_slot(&slot), T(1));
	KUNIT_EXPECT_PTR_EQ(test, read_slot_acquire(&slot), T(1));
	__rcu_txn_record_settle(&rec);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(slot), T(1));
	KUNIT_EXPECT_PTR_EQ(test, read_slot_acquire(&slot), T(1));
}

struct item {
	struct item __rcu *next;
	int key;
};

/*
 * Use a typed __rcu pointer as a slot.  rcu_txn_slot() hands its address to
 * the engine.  rcu_txn_dereference_check() reads it back with its type,
 * through a proxy or not.
 */
static void rcu_txn_test_typed_slot(struct kunit *test)
{
	struct item a = { .key = 1 }, b = { .key = 2 }, c = { .key = 3 };
	struct item __rcu *head = RCU_INITIALIZER(&a);
	struct rcu_txn_group group;
	struct rcu_txn_record rec;
	struct rcu_txn txn;
	struct item *it;

	/* Through an installed proxy, before and after the flip. */
	__rcu_txn_group_init(&group);
	__rcu_txn_record_set(&rec, rcu_txn_slot(&head), &a, &b, TAG);
	__rcu_txn_record_install(&group, &rec);
	it = rcu_txn_dereference_check(head, TAG, true);
	KUNIT_EXPECT_PTR_EQ(test, it, &a);
	__rcu_txn_group_commit(&group);
	it = rcu_txn_dereference_check(head, TAG, true);
	KUNIT_EXPECT_PTR_EQ(test, it, &b);
	__rcu_txn_record_settle(&rec);

	/* Two typed slots in one transaction: head -> c -> b. */
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, rcu_txn_slot(&head), &b, &c, TAG);
	rcu_txn_record(&txn, rcu_txn_slot(&c.next), NULL, &b, TAG);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	it = rcu_txn_dereference_check(head, TAG, true);
	KUNIT_EXPECT_EQ(test, it->key, 3);
	it = rcu_txn_dereference_check(it->next, TAG, true);
	KUNIT_EXPECT_EQ(test, it->key, 2);
	KUNIT_EXPECT_NULL(test, rcu_txn_dereference_check(it->next, TAG, true));
}

/* Record @nr edges on distinct slots.  Return false if a record() failed. */
static bool record_all(struct rcu_txn *txn, void __rcu **slots, unsigned int nr)
{
	bool all_recorded = true;
	unsigned int i;

	for (i = 0; i < nr; i++) {
		RCU_INIT_POINTER(slots[i], T(i));
		if (!rcu_txn_record(txn, &slots[i], T(i), T(100 + i), TAG))
			all_recorded = false;
	}
	return all_recorded;
}

static bool all_settled(void __rcu **slots, unsigned int nr)
{
	unsigned int i;

	for (i = 0; i < nr; i++)
		if (rcu_access_pointer(slots[i]) != T(100 + i))
			return false;
	return true;
}

/*
 * Record more edges than the first capacity without a reserve(): the
 * descriptor grows, and the commit settles the whole set.
 */
static void rcu_txn_test_grow(struct kunit *test)
{
	enum { NR = 3 * RCU_TXN_CAP + 1 };
	void __rcu *slots[NR];
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, record_all(&txn, slots, 1));
	KUNIT_EXPECT_GE(test, txn.cap, RCU_TXN_CAP);
	rcu_txn_cancel(&txn);

	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, record_all(&txn, slots, NR));
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_TRUE(test, all_settled(slots, NR));
}

/*
 * reserve() gives the handle room for its bound, and recording up to the bound
 * does not move the records.  Recording past it grows the descriptor.
 */
static void rcu_txn_test_reserve(struct kunit *test)
{
	enum { NR = 2 * RCU_TXN_CAP + 1 };
	struct rcu_txn_record *records;
	void __rcu *slots[NR];
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, rcu_txn_reserve(&txn, 2));
	KUNIT_EXPECT_GE(test, txn.cap, 2);
	records = txn.records;
	KUNIT_EXPECT_TRUE(test, record_all(&txn, slots, 2));
	KUNIT_EXPECT_PTR_EQ(test, txn.records, records);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_TRUE(test, all_settled(slots, 2));

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_reserve(&txn, 2);
	KUNIT_EXPECT_TRUE(test, record_all(&txn, slots, NR));
	KUNIT_EXPECT_GE(test, txn.cap, NR);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_TRUE(test, all_settled(slots, NR));
}

/* Return true if no record of the handle's descriptor has a tag bit set. */
static bool records_aligned(const struct rcu_txn *txn)
{
	unsigned int i;

	for (i = 0; i < txn->cap; i++)
		if ((unsigned long)&txn->records[i] & RCU_TXN_TAG_MASK)
			return false;
	return true;
}

#define ALIGN_TXNS	16

/*
 * Give each of ALIGN_TXNS handles a descriptor, then check its alignment.
 * The handles stay alive together, so that one descriptor aligned by
 * chance does not hide a misaligned one.  If @reserve is not 0, reserve
 * that many records first.  Then record until the handle has allocated
 * @allocs descriptors.  Cancel the handles at the end.
 */
static void desc_align_check(struct kunit *test, unsigned int reserve,
			     unsigned int allocs)
{
	struct rcu_txn txns[ALIGN_TXNS];
	void __rcu *slots[32];
	unsigned int i, n, done;

	for (i = 0; i < ALIGN_TXNS; i++) {
		struct rcu_txn *txn = &txns[i];

		rcu_txn_init(txn, GFP_KERNEL);
		if (reserve)
			KUNIT_EXPECT_TRUE(test, rcu_txn_reserve(txn, reserve));
		for (n = 0, done = 0; done < allocs; n++) {
			struct rcu_txn_desc *desc = txn->desc;

			KUNIT_ASSERT_LT(test, n, (unsigned int)ARRAY_SIZE(slots));
			RCU_INIT_POINTER(slots[n], T(n));
			KUNIT_ASSERT_TRUE(test,
					  rcu_txn_record(txn, &slots[n], T(n),
							 T(100 + n), TAG));
			if (txn->desc != desc)
				done++;
		}
	}
	for (i = 0; i < ALIGN_TXNS; i++) {
		KUNIT_EXPECT_TRUE(test, IS_ALIGNED((unsigned long)txns[i].desc,
						   SMP_CACHE_BYTES));
		KUNIT_EXPECT_TRUE(test, records_aligned(&txns[i]));
		rcu_txn_cancel(&txns[i]);
	}
}

/*
 * A descriptor starts on a cache line, and the address of each of its records
 * has the tag bits clear.  Check descriptors of several sizes.
 */
static void rcu_txn_test_desc_align(struct kunit *test)
{
	desc_align_check(test, 1, 0);
	desc_align_check(test, 2, 0);
	desc_align_check(test, 3, 0);
	/* The first capacity of a handle that did not reserve. */
	desc_align_check(test, 0, 1);
	/* A handle that grew twice. */
	desc_align_check(test, 0, 3);
}

/*
 * A single-record transaction installs no proxy, so a zero tag is legal there.
 * Readers must not resolve such a slot: see rcu_txn_record().
 */
static void rcu_txn_test_zero_tag(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	kunit_warning_suppress(test) {
		rcu_txn_record(&txn, &slot, T(0), T(1), 0);
		KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(slot), T(1));
}

/*
 * A cancelled transaction publishes nothing and consumes the handle, which
 * commits as usual once initialized again.
 */
static void rcu_txn_test_cancel(struct kunit *test)
{
	void __rcu *s1 = RCU_INITIALIZER(T(0));
	void __rcu *s2 = RCU_INITIALIZER(T(1));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &s1, T(0), T(10), TAG);
	rcu_txn_record(&txn, &s2, T(1), T(11), TAG);
	rcu_txn_cancel(&txn);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(0));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(1));
	KUNIT_EXPECT_NULL(test, txn.desc);
	KUNIT_EXPECT_NULL(test, txn.records);
	KUNIT_EXPECT_EQ(test, txn.state, RCU_TXN_DONE);

	/* A handle that recorded nothing. */
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_cancel(&txn);
	KUNIT_EXPECT_EQ(test, txn.state, RCU_TXN_DONE);

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &s1, T(0), T(10), TAG);
	rcu_txn_record(&txn, &s2, T(1), T(11), TAG);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(10));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(11));
}

/*
 * OOM is sticky.  A small GFP_KERNEL allocation does not fail in practice, so
 * set the OOM state by hand.  A later reserve(), record() or record_chain()
 * then fails, without a warning.  commit() and cancel() both consume the
 * handle and publish nothing.  rcu_txn_test_alloc_fail() covers a real
 * allocation failure.
 */
static void rcu_txn_test_oom(struct kunit *test)
{
	void __rcu *s1 = RCU_INITIALIZER(T(0));
	void __rcu *s2 = RCU_INITIALIZER(T(1));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &s1, T(0), T(10), TAG);
	txn.state = RCU_TXN_OOM;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_FALSE(test, rcu_txn_reserve(&txn, 8));
		KUNIT_EXPECT_FALSE(test,
				   rcu_txn_record(&txn, &s2, T(1), T(11), TAG));
		KUNIT_EXPECT_FALSE(test,
				   rcu_txn_record_chain(&txn, &s2, T(1), T(11),
							TAG));
		KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -ENOMEM);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_NULL(test, txn.desc);
	KUNIT_EXPECT_EQ(test, txn.state, RCU_TXN_DONE);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(0));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(1));

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &s1, T(0), T(10), TAG);
	rcu_txn_record(&txn, &s2, T(1), T(11), TAG);
	txn.state = RCU_TXN_OOM;
	rcu_txn_cancel(&txn);
	KUNIT_EXPECT_NULL(test, txn.desc);
	KUNIT_EXPECT_EQ(test, txn.state, RCU_TXN_DONE);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(0));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(1));

	/* On a handle in the OOM state, declare_disjoint() does not warn. */
	rcu_txn_init(&txn, GFP_KERNEL);
	txn.state = RCU_TXN_OOM;
	kunit_warning_suppress(test) {
		rcu_txn_declare_disjoint(&txn);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_FALSE(test, txn.disjoint);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -ENOMEM);
}

/*
 * A reserve too large for the allocator fails for real.  The failure is
 * sticky, and the commit publishes nothing.
 */
static void rcu_txn_test_alloc_fail(struct kunit *test)
{
	void __rcu *s1 = RCU_INITIALIZER(T(0));
	void __rcu *s2 = RCU_INITIALIZER(T(1));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL | __GFP_NOWARN);
	KUNIT_EXPECT_TRUE(test, rcu_txn_record(&txn, &s1, T(0), T(10), TAG));
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_FALSE(test, rcu_txn_reserve(&txn, 1U << 30));
		KUNIT_EXPECT_EQ(test, txn.state, RCU_TXN_OOM);
		KUNIT_EXPECT_FALSE(test,
				   rcu_txn_record(&txn, &s2, T(1), T(11), TAG));
		KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -ENOMEM);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_NULL(test, txn.desc);
	KUNIT_EXPECT_EQ(test, txn.state, RCU_TXN_DONE);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(0));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(1));
}

/*
 * load() returns the transaction's pending value of a recorded slot.  A second
 * record_chain() of that slot updates its record, and adds none.
 */
static void rcu_txn_test_ryw_chain(struct kunit *test)
{
	enum { NR = 6 };
	void __rcu *other = RCU_INITIALIZER(T(50));
	void __rcu *slots[NR];
	struct rcu_txn txn;
	unsigned int i;

	for (i = 0; i < NR; i++)
		RCU_INIT_POINTER(slots[i], T(i));
	rcu_txn_init(&txn, GFP_KERNEL);
	for (i = 0; i < NR; i++) {
		void *v = rcu_txn_load(&txn, &slots[i], TAG);

		KUNIT_EXPECT_PTR_EQ(test, v, T(i));
		rcu_txn_record_chain(&txn, &slots[i], v, T(20 + i), TAG);
	}
	/* Every slot is recorded: loads return the pending values. */
	for (i = 0; i < NR; i++) {
		void *v = rcu_txn_load(&txn, &slots[i], TAG);

		KUNIT_EXPECT_PTR_EQ(test, v, T(20 + i));
		rcu_txn_record_chain(&txn, &slots[i], v, T(100 + i), TAG);
	}
	KUNIT_EXPECT_EQ(test, txn.nr, NR);		/* no record added */
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_load(&txn, &other, TAG), T(50));
	for (i = 0; i < NR; i++)		/* nothing is published yet */
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(slots[i]), T(i));
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_TRUE(test, all_settled(slots, NR));
}

/*
 * A handle declared disjoint still records with record_chain(), and commits.
 * Each slot is loaded and recorded once, as a disjoint handle requires.  So the
 * test cannot tell whether the lookup was skipped.
 */
static void rcu_txn_test_disjoint(struct kunit *test)
{
	void __rcu *a = RCU_INITIALIZER(T(0));
	void __rcu *b = RCU_INITIALIZER(T(1));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_declare_disjoint(&txn);
	rcu_txn_record_chain(&txn, &a, rcu_txn_load(&txn, &a, TAG), T(10), TAG);
	rcu_txn_record_chain(&txn, &b, rcu_txn_load(&txn, &b, TAG), T(11), TAG);
	KUNIT_EXPECT_EQ(test, txn.nr, 2);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(a), T(10));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(b), T(11));
}

/*
 * A handle that commit() consumed must be initialized again.  Each entry
 * point called on it warns once.  load() still returns the slot's current
 * value.  The others change nothing: reserve() and the record functions
 * return false, and commit() returns -EINVAL.
 */
static void rcu_txn_test_consumed_handle(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &slot, T(0), T(1), TAG);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);

	kunit_warning_suppress(test) {
		KUNIT_EXPECT_FALSE(test, rcu_txn_reserve(&txn, 4));
		EXPECT_ONE_WARNING(test);
	}
	kunit_warning_suppress(test) {
		bool recorded = rcu_txn_record(&txn, &slot, T(1), T(2), TAG);

		KUNIT_EXPECT_FALSE(test, recorded);
		EXPECT_ONE_WARNING(test);
	}
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_FALSE(test,
				   rcu_txn_record_chain(&txn, &slot, T(1), T(2),
							TAG));
		EXPECT_ONE_WARNING(test);
	}
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_PTR_EQ(test, rcu_txn_load(&txn, &slot, TAG), T(1));
		EXPECT_ONE_WARNING(test);
	}
	kunit_warning_suppress(test) {
		rcu_txn_declare_disjoint(&txn);
		KUNIT_EXPECT_FALSE(test, txn.disjoint);
		EXPECT_ONE_WARNING(test);
	}
	kunit_warning_suppress(test) {
		rcu_txn_cancel(&txn);
		EXPECT_ONE_WARNING(test);
	}
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -EINVAL);
		EXPECT_ONE_WARNING(test);
	}
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(slot), T(1));
}

/*
 * CONFIG_DEBUG_RCU_TXN
 *
 * The cases below check that the debug checks report each way to break the
 * contract.  They also check that a correct transaction does not warn.
 *
 * Each violation is staged in one task.  For a writer/writer race, the test
 * stores by hand what a real race would leave in the slot: the other
 * writer's proxy or its committed value.  For the owner checks, it sets the
 * owner fields of the handle by hand.
 *
 * Three cases trip their checks through rcu_txn_commit():
 *
 * - debug_single_record_changed: the check of a single-record commit;
 * - debug_commit_install_changed: the install check;
 * - debug_commit_duplicate_slot: the duplicate-slot, install and settle
 *   checks.
 *
 * The other cases on install, settle and a duplicate slot call the check
 * helper of that step directly.  The two tag cases call
 * __rcu_txn_record_install() directly.
 */

static void need_debug(struct kunit *test)
{
	if (!IS_ENABLED(CONFIG_DEBUG_RCU_TXN))
		kunit_skip(test, "CONFIG_DEBUG_RCU_TXN is off");
}

#ifdef CONFIG_DEBUG_RCU_TXN
static void set_owner(struct rcu_txn *t, struct task_struct *task)
{
	t->owner = task;
}

/* Set the context level of @t's owner: hardirq, or task. */
static void set_owner_ctx(struct rcu_txn *t, bool hardirq)
{
	t->owner_ctx = hardirq ? RCU_TXN_CTX_HARDIRQ : RCU_TXN_CTX_TASK;
}
#else
static void set_owner(struct rcu_txn *t, struct task_struct *task)
{
}

static void set_owner_ctx(struct rcu_txn *t, bool hardirq)
{
}
#endif

/*
 * Install a proxy into @slot by hand, as a writer stopped between its install
 * and its flip leaves it.
 */
static void install_by_hand(struct rcu_txn_group *group,
			    struct rcu_txn_record *rec, void __rcu **slot,
			    void *old_ptr, void *new_ptr)
{
	__rcu_txn_group_init(group);
	__rcu_txn_record_set(rec, slot, old_ptr, new_ptr, TAG);
	__rcu_txn_record_install(group, rec);
}

/* A well-formed single-writer transaction trips nothing. */
static void rcu_txn_test_debug_control(struct kunit *test)
{
	void __rcu *a = RCU_INITIALIZER(T(0));
	void __rcu *b = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;
	unsigned int i;

	need_debug(test);
	kunit_warning_suppress(test) {
		for (i = 0; i < 100; i++) {
			void *to = T(1 + i), *from = T(i);

			rcu_txn_init(&txn, GFP_KERNEL);
			rcu_txn_record(&txn, &a, from, to, TAG);
			rcu_txn_record_chain(&txn, &b,
					     rcu_txn_load(&txn, &b, TAG), to,
					     TAG);
			KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
		}
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(a), T(100));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(b), T(100));
}

/* A handle driven by a task other than the one that initialized it. */
static void rcu_txn_test_debug_owner(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	set_owner(&txn, &init_task);	/* as if another task initialized it */
	kunit_warning_suppress(test) {
		rcu_txn_record(&txn, &slot, T(0), T(1), TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	set_owner(&txn, current);
	rcu_txn_cancel(&txn);
}

/*
 * A handle driven at a context level other than the one that initialized it.
 * The task is the same.
 */
static void rcu_txn_test_debug_owner_ctx(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	set_owner_ctx(&txn, true);	/* as if a hardirq initialized it */
	kunit_warning_suppress(test) {
		rcu_txn_record(&txn, &slot, T(0), T(1), TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	set_owner_ctx(&txn, false);
	rcu_txn_cancel(&txn);
}

/* Record a slot that holds another writer's proxy. */
static void rcu_txn_test_debug_record_over_proxy(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_group group;
	struct rcu_txn_record rec;
	struct rcu_txn txn;

	need_debug(test);
	install_by_hand(&group, &rec, &slot, T(0), T(1));
	rcu_txn_init(&txn, GFP_KERNEL);
	kunit_warning_suppress(test) {
		rcu_txn_record(&txn, &slot, T(1), T(2), TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
}

/*
 * Install onto a slot that holds another writer's proxy.  The slot was
 * recorded before that proxy was installed.  Both install checks warn: the
 * slot holds a proxy, and not the recorded old value.
 */
static void rcu_txn_test_debug_install_over_proxy(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_record rec, other;
	struct rcu_txn_group group;

	need_debug(test);
	__rcu_txn_record_set(&rec, &slot, T(0), T(2), TAG);
	install_by_hand(&group, &other, &slot, T(0), T(1));
	kunit_warning_suppress(test) {
		__rcu_txn_excl_slot_installable(&rec);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
	}
}

/*
 * Another writer committed on the slot between our record() and our install:
 * see __rcu_txn_excl_slot_installable().
 */
static void rcu_txn_test_debug_install_over_settled(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_record rec;

	need_debug(test);
	__rcu_txn_record_set(&rec, &slot, T(0), T(1), TAG);
	rcu_assign_pointer(slot, T(2));	/* another writer committed 0 -> 2 */
	kunit_warning_suppress(test) {
		__rcu_txn_excl_slot_installable(&rec);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/* Our proxy is gone by the time we settle: another writer overwrote it. */
static void rcu_txn_test_debug_settle_clobbered(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_group group;
	struct rcu_txn_record rec;

	need_debug(test);
	/* Stands for our install. */
	install_by_hand(&group, &rec, &slot, T(0), T(1));
	rcu_assign_pointer(slot, T(2));	/* another writer overwrites it */
	kunit_warning_suppress(test) {
		__rcu_txn_excl_slot_ours(&rec);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/*
 * Another writer changed the slot between our record() and our single-record
 * commit: see __rcu_txn_excl_slot_unchanged().
 */
static void rcu_txn_test_debug_single_record_changed(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &slot, T(0), T(1), TAG);
	rcu_assign_pointer(slot, T(2));	/* another writer changed it */
	kunit_warning_suppress(test) {
		rcu_txn_commit(&txn);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/*
 * As debug_install_over_settled, but through rcu_txn_commit().  Another writer
 * committed on the first of two recorded slots.  The install check warns once.
 * The commit still publishes both records.
 */
static void rcu_txn_test_debug_commit_install_changed(struct kunit *test)
{
	void __rcu *a = RCU_INITIALIZER(T(0));
	void __rcu *b = RCU_INITIALIZER(T(1));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &a, T(0), T(10), TAG);
	rcu_txn_record(&txn, &b, T(1), T(11), TAG);
	rcu_assign_pointer(a, T(2));	/* another writer committed 0 -> 2 */
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(a), T(10));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(b), T(11));
}

/* One slot recorded twice, not adjacently: see rcu_txn_record(). */
static void rcu_txn_test_debug_duplicate_slot(struct kunit *test)
{
	void __rcu *a = RCU_INITIALIZER(T(0));
	void __rcu *b = RCU_INITIALIZER(T(1));
	struct rcu_txn_record recs[3];

	need_debug(test);
	__rcu_txn_record_set(&recs[0], &a, T(0), T(10), TAG);
	__rcu_txn_record_set(&recs[1], &b, T(1), T(11), TAG);
	__rcu_txn_record_set(&recs[2], &a, T(10), T(12), TAG);
	kunit_warning_suppress(test) {
		__rcu_txn_assert_distinct_slots(recs, ARRAY_SIZE(recs));
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/*
 * As debug_duplicate_slot, but through rcu_txn_commit().  rcu_txn_record()
 * accepts a second record of slot a.  The commit warns five times:
 *
 * - The duplicate-slot check warns once.
 * - The install of the second record finds the proxy of the first one.  Both
 *   install checks warn.
 * - The settle of the first record finds the proxy of the second one.  The
 *   settle of the second record finds the new value of the first one.  The
 *   settle check warns both times.
 *
 * The slots are settled in record order, so slot a ends with the new value of
 * its second record.
 */
static void rcu_txn_test_debug_commit_duplicate_slot(struct kunit *test)
{
	void __rcu *a = RCU_INITIALIZER(T(0));
	void __rcu *b = RCU_INITIALIZER(T(1));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record(&txn, &a, T(0), T(10), TAG);
	rcu_txn_record(&txn, &b, T(1), T(11), TAG);
	rcu_txn_record(&txn, &a, T(10), T(12), TAG);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 5);
	}
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(a), T(12));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(b), T(11));
}

/* record() warns about an old or a new value that carries the slot's tag. */
static void rcu_txn_test_debug_tagged_value(struct kunit *test)
{
	void *tagged = (void *)((unsigned long)T(1) | TAG);
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	kunit_warning_suppress(test) {
		rcu_txn_record(&txn, &slot, T(0), tagged, TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);

	rcu_txn_init(&txn, GFP_KERNEL);
	kunit_warning_suppress(test) {
		rcu_txn_record(&txn, &slot, tagged, T(2), TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
}

/* A proxy cannot be installed under a zero tag: nothing would mark it. */
static void rcu_txn_test_debug_install_zero_tag(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_group group;
	struct rcu_txn_record rec;

	need_debug(test);
	__rcu_txn_group_init(&group);
	__rcu_txn_record_set(&rec, &slot, T(0), T(1), 0);
	kunit_warning_suppress(test) {
		__rcu_txn_record_install(&group, &rec);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/*
 * A tag must be within RCU_TXN_TAG_MASK.  No bit of it may be set in the
 * record's address.
 */
static void rcu_txn_test_debug_install_bad_tag(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_group group;
	struct rcu_txn_record rec;
	unsigned long addr = (unsigned long)&rec;
	unsigned long bit;

	need_debug(test);
	__rcu_txn_group_init(&group);

	/* A bit above the mask, clear in the record's address. */
	for (bit = RCU_TXN_TAG_MASK + 1; addr & bit; bit <<= 1)
		;
	KUNIT_ASSERT_NE(test, bit, 0);
	__rcu_txn_record_set(&rec, &slot, T(0), T(1), bit);
	kunit_warning_suppress(test) {
		__rcu_txn_record_install(&group, &rec);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}

	/*
	 * The lowest bit set in the record's address.  A record is aligned,
	 * so this bit is above the mask as well: both checks warn.
	 */
	bit = addr & -addr;
	__rcu_txn_record_set(&rec, &slot, T(0), T(1), bit);
	kunit_warning_suppress(test) {
		__rcu_txn_record_install(&group, &rec);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
	}
}

/*
 * record_chain() updates a record.  It warns about a tag other than the
 * record's, and about a new value that carries the tag.
 */
static void rcu_txn_test_debug_chain_tag(struct kunit *test)
{
	void *tagged = (void *)((unsigned long)T(2) | TAG);
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record_chain(&txn, &slot, T(0), T(1), TAG);
	kunit_warning_suppress(test) {
		rcu_txn_record_chain(&txn, &slot, T(1), T(2), 2UL);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record_chain(&txn, &slot, T(0), T(1), TAG);
	kunit_warning_suppress(test) {
		rcu_txn_record_chain(&txn, &slot, T(1), tagged, TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
}

/*
 * On a handle declared disjoint, load and record a slot that is already
 * recorded.  Both warn: see __rcu_txn_disjoint_check().
 */
static void rcu_txn_test_debug_disjoint(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_declare_disjoint(&txn);
	rcu_txn_record_chain(&txn, &slot, T(0), T(1), TAG);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_PTR_EQ(test, rcu_txn_load(&txn, &slot, TAG), T(0));
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	kunit_warning_suppress(test) {
		rcu_txn_record_chain(&txn, &slot, T(0), T(2), TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
}

/* record_chain() warns about an old value that is not the pending one. */
static void rcu_txn_test_debug_stale_chain(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn txn;

	need_debug(test);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_record_chain(&txn, &slot, T(0), T(1), TAG);
	kunit_warning_suppress(test) {
		rcu_txn_record_chain(&txn, &slot, T(0), T(2), TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
}

/* load() finds another writer's proxy in a slot it has not recorded. */
static void rcu_txn_test_debug_load_proxy(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	struct rcu_txn_group group;
	struct rcu_txn_record rec;
	struct rcu_txn txn;

	need_debug(test);
	install_by_hand(&group, &rec, &slot, T(0), T(1));
	rcu_txn_init(&txn, GFP_KERNEL);
	kunit_warning_suppress(test) {
		rcu_txn_load(&txn, &slot, TAG);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
}

/*
 * Expect no new lockdep or might_sleep() report since @tainted and @locks
 * were sampled.
 */
static void expect_no_report(struct kunit *test, bool tainted, int locks)
{
	KUNIT_EXPECT_EQ(test, test_taint(TAINT_WARN), tainted);
	KUNIT_EXPECT_EQ(test, debug_locks, locks);
}

/*
 * Check that a commit and a cancel can run under a bit spinlock and under a
 * raw spinlock.  Lockdep and the might_sleep() checks must report nothing.  A
 * hash table with hlist_bl buckets takes a bit spinlock to exclude its
 * writers.
 *
 * A one-record commit and a cancel each get their own step.  They install no
 * proxy, so their descriptors owe no grace period.  They must still go to
 * kfree_rcu(), not to kfree().
 *
 * The bulk steps make a kfree() under the raw spinlock take SLUB's
 * barn->lock, a spinlock_t.  They reserve ATOMIC_BULK descriptors first.
 * Then they commit, or cancel, all of them under the raw spinlock.  A kfree()
 * takes barn->lock only once the per-CPU sheaves are full.  If each free
 * followed its own reserve, it would only put back the object that the
 * reserve took, and the sheaves would never fill.
 *
 * The checks look for a change in debug_locks and in TAINT_WARN since the test
 * started.  If lockdep has already turned itself off, or TAINT_WARN is already
 * set, no change can show.  The test is skipped then.
 */
#define ATOMIC_BULK	4096	/* descriptors: more than the sheaves hold */

static void rcu_txn_test_commit_atomic(struct kunit *test)
{
	static DEFINE_RAW_SPINLOCK(raw_lock);
	void __rcu *s1 = RCU_INITIALIZER(T(0));
	void __rcu *s2 = RCU_INITIALIZER(T(1));
	bool tainted = test_taint(TAINT_WARN);
	struct hlist_bl_head bucket;
	int locks = debug_locks;
	struct rcu_txn txn, *txns;
	unsigned long flags;
	int err, i;

	if (!IS_ENABLED(CONFIG_PROVE_RAW_LOCK_NESTING))
		kunit_skip(test, "needs CONFIG_PROVE_RAW_LOCK_NESTING");
	/* Lockdep does not see a bit spinlock.  might_sleep() reports there. */
	if (!IS_ENABLED(CONFIG_DEBUG_ATOMIC_SLEEP))
		kunit_skip(test, "needs CONFIG_DEBUG_ATOMIC_SLEEP");
	if (!locks)
		kunit_skip(test, "lockdep is already off");
	if (tainted)
		kunit_skip(test, "TAINT_WARN is already set");

	INIT_HLIST_BL_HEAD(&bucket);

	/* Two records, under a bit spinlock. */
	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txn, 2));
	hlist_bl_lock(&bucket);
	rcu_txn_record(&txn, &s1, T(0), T(10), TAG);
	rcu_txn_record(&txn, &s2, T(1), T(11), TAG);
	err = rcu_txn_commit(&txn);
	hlist_bl_unlock(&bucket);
	KUNIT_EXPECT_EQ(test, err, 0);
	expect_no_report(test, tainted, locks);

	/* Two records, under a raw spinlock with interrupts off. */
	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txn, 2));
	raw_spin_lock_irqsave(&raw_lock, flags);
	rcu_txn_record(&txn, &s1, T(10), T(20), TAG);
	rcu_txn_record(&txn, &s2, T(11), T(21), TAG);
	err = rcu_txn_commit(&txn);
	raw_spin_unlock_irqrestore(&raw_lock, flags);
	KUNIT_EXPECT_EQ(test, err, 0);
	expect_no_report(test, tainted, locks);

	/* One record, under the bit spinlock: no proxy. */
	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txn, 2));
	hlist_bl_lock(&bucket);
	rcu_txn_record(&txn, &s1, T(20), T(40), TAG);
	err = rcu_txn_commit(&txn);
	hlist_bl_unlock(&bucket);
	KUNIT_EXPECT_EQ(test, err, 0);
	expect_no_report(test, tainted, locks);

	/* A cancel of one record, under the bit spinlock. */
	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txn, 2));
	hlist_bl_lock(&bucket);
	rcu_txn_record(&txn, &s1, T(40), T(50), TAG);
	rcu_txn_cancel(&txn);
	hlist_bl_unlock(&bucket);
	expect_no_report(test, tainted, locks);

	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(40));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(21));

	/*
	 * Commit ATOMIC_BULK one-record transactions under the raw spinlock.
	 * Reserve their descriptors first.  A failed expectation allocates, so
	 * count the failures under the lock and check them after.
	 */
	txns = kunit_kcalloc(test, ATOMIC_BULK, sizeof(*txns), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, txns);
	for (i = 0; i < ATOMIC_BULK; i++) {
		rcu_txn_init(&txns[i], GFP_KERNEL);
		KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txns[i], 1));
	}
	err = 0;
	raw_spin_lock_irqsave(&raw_lock, flags);
	for (i = 0; i < ATOMIC_BULK; i++) {
		rcu_txn_record(&txns[i], &s1, T(40 + i), T(41 + i), TAG);
		if (rcu_txn_commit(&txns[i]))
			err++;
	}
	raw_spin_unlock_irqrestore(&raw_lock, flags);
	KUNIT_EXPECT_EQ(test, err, 0);
	expect_no_report(test, tainted, locks);

	/* As many cancels. */
	for (i = 0; i < ATOMIC_BULK; i++) {
		rcu_txn_init(&txns[i], GFP_KERNEL);
		KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txns[i], 1));
	}
	raw_spin_lock_irqsave(&raw_lock, flags);
	for (i = 0; i < ATOMIC_BULK; i++) {
		rcu_txn_record(&txns[i], &s2, T(21), T(22), TAG);
		rcu_txn_cancel(&txns[i]);
	}
	raw_spin_unlock_irqrestore(&raw_lock, flags);
	expect_no_report(test, tainted, locks);

	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s1), T(40 + ATOMIC_BULK));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s2), T(21));
}

/*
 * Resolve sections
 * ================
 *
 * See "Readers and reclaim" in <linux/rcu_txn.h>, and lib/rcu_txn.c.
 */

/*
 * A slot holds a proxy whose transaction has not flipped.  Two resolve
 * sections are nested, as an NMI would nest them.  A resolve within both
 * enters a third section and returns the slot's old target.  Once all
 * sections are left, a wait returns.
 */
static void rcu_txn_test_resolve_nest(struct kunit *test)
{
	void __rcu *slot = RCU_INITIALIZER(T(0));
	int outer, inner;
	struct rcu_txn_group group;
	struct rcu_txn_record rec;
	unsigned long flags;
	void *v;

	__rcu_txn_group_init(&group);
	__rcu_txn_record_set(&rec, &slot, T(0), T(1), TAG);
	__rcu_txn_record_install(&group, &rec);

	local_irq_save(flags);
	outer = __rcu_txn_resolve_enter();
	inner = __rcu_txn_resolve_enter();
	v = rcu_txn_resolve(&slot, rcu_dereference_raw(slot), TAG);
	__rcu_txn_resolve_exit(inner);
	__rcu_txn_resolve_exit(outer);
	local_irq_restore(flags);

	KUNIT_EXPECT_PTR_EQ(test, v, T(0));

	__rcu_txn_group_commit(&group);
	__rcu_txn_record_settle(&rec);
	/* No section in flight here: the wait returns. */
	__rcu_txn_synchronize_resolve();
	KUNIT_EXPECT_PTR_EQ(test, read_slot(&slot), T(1));
}

/*
 * A kthread holds @levels nested resolve sections open on another CPU, as an
 * NMI would nest them.  It leaves them innermost first, each after spinning
 * for PARK_HOLD_NS.  Just before it leaves the outermost, it sets @done.
 */
#define PARK_HOLD_NS	(20 * NSEC_PER_MSEC)

struct park {
	int levels;
	int entered;	/* every section is open */
	int done;
};

static int park_fn(void *arg)
{
	struct park *p = arg;
	int idx[2];
	unsigned long flags;
	int i;

	local_irq_save(flags);
	for (i = 0; i < p->levels; i++)
		idx[i] = __rcu_txn_resolve_enter();
	/* Pairs with the test's load-acquire. */
	smp_store_release(&p->entered, 1);
	for (i = p->levels - 1; i >= 0; i--) {
		u64 start = local_clock();

		while (local_clock() - start < PARK_HOLD_NS)
			cpu_relax();
		if (!i)
			WRITE_ONCE(p->done, 1);
		__rcu_txn_resolve_exit(idx[i]);
	}
	local_irq_restore(flags);

	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/*
 * The wait outlasts a section in flight.  park_fn() sets @done just before it
 * leaves its outermost section, so the test reads @done set once the wait
 * returns.  With two nested sections, the inner one ends first, and the wait
 * still outlasts the outer one.
 */
static void rcu_txn_test_resolve_wait(struct kunit *test)
{
	struct task_struct *task;
	struct park p;
	int levels, done;
	unsigned int cpu;

	for (levels = 1; levels <= 2; levels++) {
		p = (struct park){ .levels = levels };

		/* The test spins on its CPU, the kthread on another. */
		migrate_disable();
		cpu = cpumask_any_but(cpu_online_mask, smp_processor_id());
		if (cpu >= nr_cpu_ids) {
			migrate_enable();
			kunit_skip(test, "needs two CPUs online");
		}
		task = kthread_create(park_fn, &p, "rcu_txn_park");
		if (IS_ERR(task)) {
			migrate_enable();
			KUNIT_FAIL(test, "cannot create the kthread");
			return;
		}
		kthread_bind(task, cpu);
		wake_up_process(task);
		/* Pairs with the store-release of park_fn(). */
		while (!smp_load_acquire(&p.entered))
			cpu_relax();
		__rcu_txn_synchronize_resolve();
		done = READ_ONCE(p.done);
		migrate_enable();
		kthread_stop(task);

		KUNIT_EXPECT_EQ_MSG(test, done, 1, "%d nested section(s)",
				    levels);
	}
}

/*
 * Check that the records can be reused as soon as the wait for the resolve
 * sections in flight returns, against concurrent readers.
 *
 * The writer commits two slots, round after round.  It uses the same two
 * records and the same flip group each time, as a descriptor reused at once
 * would.  Once it has settled both slots, it waits for the resolve sections in
 * flight.  Then it poisons the records, as the next transaction to use the
 * descriptor may.
 *
 * Each round swaps which record serves which slot.  So a stale proxy, if one
 * were resolved, would read the other slot's values.  Slot i holds
 * REUSE_V(i, k) after round k.  A reader checks that every target it
 * resolves:
 *
 *   - is not the poison,
 *   - is a value of its slot,
 *   - is of no older round than the last one it read there.
 */
#define REUSE_READERS	4
#define REUSE_ROUNDS	20000
#define REUSE_V(i, k)	T(2 * (k) + (i))
/* Bit 1 is set: no T() value has it.  Bit 0, the tag, is clear. */
#define REUSE_POISON	((void *)0xdead02UL)

struct reuse_desc {
	struct rcu_txn_group group;
	struct rcu_txn_record rec[2];
};

struct reuse {
	void __rcu *slot[2];
	struct reuse_desc desc;
	struct rcu_txn_group poison_group;	/* selector 1: reads ptr[1] */
};

struct reuse_reader {
	struct reuse *reuse;
	struct task_struct *task;
	long reads;
	long proxies;		/* loads that found a proxy */
	long violations;
};

static int reuse_reader_fn(void *arg)
{
	struct reuse_reader *r = arg;
	struct reuse *ru = r->reuse;
	unsigned long last[2] = { 0, 0 };
	int i;

	while (!kthread_should_stop()) {
		for (i = 0; i < 2; i++) {
			unsigned long n;
			void *v, *t;

			rcu_read_lock();
			v = rcu_dereference(ru->slot[i]);
			if (rcu_txn_is_proxy(v, TAG))
				r->proxies++;
			t = rcu_txn_resolve(&ru->slot[i], v, TAG);
			rcu_read_unlock();

			n = ((unsigned long)t >> 8) - 1;	/* T(n) */
			if (t == REUSE_POISON || (n & 1) != i ||
			    n / 2 < last[i])
				r->violations++;
			else
				last[i] = n / 2;
			r->reads++;
		}
		if (!(r->reads & 1023))
			cond_resched();
	}
	return 0;
}

static void reuse_round(struct reuse *ru, unsigned long k)
{
	struct reuse_desc *d = &ru->desc;
	struct rcu_txn_record *r0 = &d->rec[k & 1];
	struct rcu_txn_record *r1 = &d->rec[!(k & 1)];
	int i;

	__rcu_txn_group_init(&d->group);
	__rcu_txn_record_set(r0, &ru->slot[0], REUSE_V(0, k - 1),
			     REUSE_V(0, k), TAG);
	__rcu_txn_record_set(r1, &ru->slot[1], REUSE_V(1, k - 1),
			     REUSE_V(1, k), TAG);
	__rcu_txn_record_install(&d->group, r0);
	__rcu_txn_record_install(&d->group, r1);
	/*
	 * Hold the proxies installed for a while, before and after the flip,
	 * so that the readers resolve many of them.
	 */
	udelay(1);
	__rcu_txn_group_commit(&d->group);
	udelay(1);
	__rcu_txn_record_settle(r0);
	__rcu_txn_record_settle(r1);

	__rcu_txn_synchronize_resolve();
	for (i = 0; i < 2; i++) {
		d->rec[i].ptr[0] = REUSE_POISON;
		d->rec[i].ptr[1] = REUSE_POISON;
		d->rec[i].group = &ru->poison_group;
	}
}

/*
 * Run the readers against @rounds rounds of @round, then check what they read.
 * Returns how many of their loads found a proxy.
 */
static long reuse_test(struct kunit *test,
		       void (*round)(struct reuse *ru, unsigned long k),
		       unsigned long rounds)
{
	struct reuse_reader *readers;
	long reads = 0, proxies = 0, violations = 0;
	struct reuse *ru;
	unsigned long k;
	int i;

	/* kmalloc() aligns the records as a descriptor's: see rcu_txn.c. */
	ru = kunit_kzalloc(test, sizeof(*ru), GFP_KERNEL);
	readers = kunit_kcalloc(test, REUSE_READERS, sizeof(*readers),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ru);
	KUNIT_ASSERT_NOT_NULL(test, readers);
	RCU_INIT_POINTER(ru->slot[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(ru->slot[1], REUSE_V(1, 0));
	ru->poison_group.selector = 1;

	for (i = 0; i < REUSE_READERS; i++) {
		readers[i].reuse = ru;
		readers[i].task = kthread_run(reuse_reader_fn, &readers[i],
					      "rcu_txn_reuse/%d", i);
		if (IS_ERR(readers[i].task))
			readers[i].task = NULL;
	}

	for (k = 1; k <= rounds; k++) {
		round(ru, k);
		if (!(k & 255))
			cond_resched();
	}

	for (i = 0; i < REUSE_READERS; i++) {
		if (readers[i].task)
			kthread_stop(readers[i].task);
		reads += readers[i].reads;
		proxies += readers[i].proxies;
		violations += readers[i].violations;
	}

	kunit_info(test, "%ld reads, %ld through a proxy\n", reads, proxies);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(ru->slot[0]),
			    REUSE_V(0, rounds));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(ru->slot[1]),
			    REUSE_V(1, rounds));
	/* No reader read a record once it was reused. */
	KUNIT_EXPECT_EQ(test, violations, 0);
	return proxies;
}

static void rcu_txn_test_resolve_reuse(struct kunit *test)
{
	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs online");
	/* The readers raced the commits. */
	KUNIT_EXPECT_GT(test, reuse_test(test, reuse_round, REUSE_ROUNDS), 0);
}

/*
 * The same, with each reader delayed before it enters its resolve section.  A
 * reader that loaded the slot again before the section would then often
 * resolve a proxy whose records were already poisoned.
 */
#define REUSE_DELAY_US		5

static void reuse_no_delay(void *arg)
{
	__rcu_txn_set_resolve_delay(0);
}

static void rcu_txn_test_resolve_reuse_delayed(struct kunit *test)
{
	long proxies;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs online");
	__rcu_txn_set_resolve_delay(REUSE_DELAY_US);
	/* A failed assertion must not leave the delay to later tests. */
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, reuse_no_delay,
							NULL), 0);
	proxies = reuse_test(test, reuse_round, REUSE_ROUNDS);
	kunit_release_action(test, reuse_no_delay, NULL);
	/* The readers raced the commits. */
	KUNIT_EXPECT_GT(test, proxies, 0);
}

/*
 * Local transactions
 * ==================
 *
 * A local handle takes its descriptor from its CPU's pool.  After a commit
 * that installed proxies, the descriptor is free again a grace period
 * later, or earlier if a steal takes it back.  After a cancel, it is free
 * at once.  See lib/rcu_txn.c.
 */

/* In a local handle, commit slot i from REUSE_V(i, k - 1) to REUSE_V(i, k). */
static void local_commit(void __rcu **slot, unsigned long k)
{
	struct rcu_txn txn;
	int i;

	rcu_txn_init_local(&txn);
	/* Each round records the slots the other way round. */
	for (i = 0; i < 2; i++) {
		int j = (k & 1) ? 1 - i : i;

		rcu_txn_record(&txn, &slot[j], REUSE_V(j, k - 1),
			       REUSE_V(j, k), TAG);
	}
	rcu_txn_commit(&txn);
}

/*
 * Leave this CPU's pool with each descriptor free, or in a batch whose callback
 * ran.  Earlier tests may have left settled descriptors in no batch: a commit
 * queues them, with its own.  The caller keeps to its CPU.
 */
static void local_drain(void)
{
	void __rcu *d[2];

	RCU_INIT_POINTER(d[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(d[1], REUSE_V(1, 0));
	rcu_barrier();
	local_commit(d, 1);
	rcu_barrier();
}

/*
 * A local handle runs with preemption disabled, and its commit or cancel
 * enables it again.  RCU_TXN_LOCAL_CAP records fit.  The address of each
 * record has the tag bits clear.
 */
static void rcu_txn_test_local_commit(struct kunit *test)
{
	void __rcu *slots[RCU_TXN_LOCAL_CAP];
	void __rcu *s[2];
	int count = preempt_count(), within[3];
	struct rcu_txn txn;
	bool all_recorded, aligned;
	int err[3];

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	/* Two records: the descriptor waits for the readers of its proxies. */
	rcu_txn_init_local(&txn);
	within[0] = preempt_count();
	rcu_txn_record(&txn, &s[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &s[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	err[0] = rcu_txn_commit(&txn);
	KUNIT_EXPECT_EQ(test, preempt_count(), count);

	/* One record, then a cancel: the descriptor goes back at once. */
	rcu_txn_init_local(&txn);
	within[1] = preempt_count();
	rcu_txn_record(&txn, &s[0], REUSE_V(0, 1), REUSE_V(0, 2), TAG);
	err[1] = rcu_txn_commit(&txn);
	KUNIT_EXPECT_EQ(test, preempt_count(), count);
	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &s[1], REUSE_V(1, 1), T(0), TAG);
	rcu_txn_cancel(&txn);
	KUNIT_EXPECT_EQ(test, preempt_count(), count);

	/* As many records as a local handle holds. */
	rcu_txn_init_local(&txn);
	within[2] = preempt_count();
	aligned = txn.cap == RCU_TXN_LOCAL_CAP && records_aligned(&txn);
	all_recorded = record_all(&txn, slots, RCU_TXN_LOCAL_CAP);
	err[2] = rcu_txn_commit(&txn);
	KUNIT_EXPECT_EQ(test, preempt_count(), count);

	KUNIT_EXPECT_EQ(test, err[0], 0);
	KUNIT_EXPECT_EQ(test, err[1], 0);
	KUNIT_EXPECT_EQ(test, err[2], 0);
	KUNIT_EXPECT_TRUE(test, all_recorded);
	KUNIT_EXPECT_TRUE(test, aligned);
	KUNIT_EXPECT_TRUE(test, all_settled(slots, RCU_TXN_LOCAL_CAP));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, 2));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, 1));
	if (IS_ENABLED(CONFIG_PREEMPT_COUNT)) {
		KUNIT_EXPECT_EQ(test, within[0], count + 1);
		KUNIT_EXPECT_EQ(test, within[1], count + 1);
		KUNIT_EXPECT_EQ(test, within[2], count + 1);
	}
}

/*
 * A local handle does not grow.  A record past RCU_TXN_LOCAL_CAP warns and
 * makes the handle OOM, and so does a reserve.  Its commit then publishes
 * nothing.
 */
static void rcu_txn_test_local_over_cap(struct kunit *test)
{
	void __rcu *slots[RCU_TXN_LOCAL_CAP + 1];
	int count = preempt_count(), err[2];
	struct rcu_txn txn;
	bool recorded, reserved;
	unsigned int i;

	kunit_warning_suppress(test) {
		rcu_txn_init_local(&txn);
		recorded = record_all(&txn, slots, RCU_TXN_LOCAL_CAP + 1);
		err[0] = rcu_txn_commit(&txn);
		EXPECT_ONE_WARNING(test);
	}
	KUNIT_EXPECT_FALSE(test, recorded);
	KUNIT_EXPECT_EQ(test, err[0], -ENOMEM);
	for (i = 0; i <= RCU_TXN_LOCAL_CAP; i++)
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(slots[i]), T(i));
	KUNIT_EXPECT_EQ(test, preempt_count(), count);

	kunit_warning_suppress(test) {
		rcu_txn_init_local(&txn);
		reserved = rcu_txn_reserve(&txn, RCU_TXN_LOCAL_CAP + 1);
		err[1] = rcu_txn_commit(&txn);
		EXPECT_ONE_WARNING(test);
	}
	KUNIT_EXPECT_FALSE(test, reserved);
	KUNIT_EXPECT_EQ(test, err[1], -ENOMEM);
	KUNIT_EXPECT_EQ(test, preempt_count(), count);
}

/*
 * A context may hold one local handle at a time.  CONFIG_DEBUG_RCU_TXN warns
 * when the task opens a second one.  Both handles still commit.  A handle
 * opened after both commits does not warn.
 */
static void rcu_txn_test_local_debug_second(struct kunit *test)
{
	struct rcu_txn txn[2];
	void __rcu *s[2];
	int err[2];

	need_debug(test);
	RCU_INIT_POINTER(s[0], T(0));
	RCU_INIT_POINTER(s[1], T(1));
	kunit_warning_suppress(test) {
		rcu_txn_init_local(&txn[0]);
		rcu_txn_init_local(&txn[1]);
		rcu_txn_record(&txn[0], &s[0], T(0), T(10), TAG);
		rcu_txn_record(&txn[1], &s[1], T(1), T(11), TAG);
		err[1] = rcu_txn_commit(&txn[1]);
		err[0] = rcu_txn_commit(&txn[0]);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	kunit_warning_suppress(test) {
		rcu_txn_init_local(&txn[0]);
		rcu_txn_cancel(&txn[0]);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_EQ(test, err[0], 0);
	KUNIT_EXPECT_EQ(test, err[1], 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), T(10));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), T(11));
}

/*
 * Commits spaced by grace periods find their descriptors back without a
 * steal.  Each burst takes half its CPU's pool.  A burst leaves most of its
 * descriptors settled, in no batch.  The next burst queues them, so they are
 * free one burst after that.  Before each burst, rcu_barrier() has run the
 * callbacks of the previous one.
 */
static void rcu_txn_test_local_recycle(struct kunit *test)
{
	unsigned long k = 0, steals;
	void __rcu *s[2];
	int round, i;

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	local_drain();
	steals = __rcu_txn_local_steals();
	for (round = 0; round < 3; round++) {
		for (i = 0; i < RCU_TXN_LOCAL_POOL / 2; i++)
			local_commit(s, ++k);
		rcu_barrier();
	}
	steals = __rcu_txn_local_steals() - steals;
	migrate_enable();

	KUNIT_EXPECT_EQ(test, steals, 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, k));
}

/* Record both slots in @txn, an open local handle, and commit it. */
static void local_commit_open(struct rcu_txn *txn, void __rcu **slot,
			      unsigned long k)
{
	int i;

	for (i = 0; i < 2; i++)
		rcu_txn_record(txn, &slot[i], REUSE_V(i, k - 1), REUSE_V(i, k),
			       TAG);
	rcu_txn_commit(txn);
}

/*
 * The free list of a pool is a stack.  rcu_txn_init_local() takes the
 * descriptor that came back last:
 *
 * - Two cancels put back A, then B.  The next two handles get B, then A.
 * - The batch of B is done, and the pool takes it back.  The next handle gets
 *   B, before the older free descriptors.
 * - C, then D, are settled and go in one batch.  The batch is done, and the
 *   pool takes it back.  The next two handles get D, then C.
 *
 * The task holds two local handles at a time, to take two descriptors.
 * CONFIG_DEBUG_RCU_TXN warns about each second handle: four times.
 */
static void rcu_txn_test_local_order(struct kunit *test)
{
	unsigned int warnings = IS_ENABLED(CONFIG_DEBUG_RCU_TXN) ? 4 : 0;
	struct rcu_txn_desc *a, *b, *c, *d, *got[5];
	unsigned long flags, k = 0;
	struct rcu_txn txn[2];
	void __rcu *s[2];

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	local_drain();
	kunit_warning_suppress(test) {
		rcu_txn_init_local(&txn[0]);
		rcu_txn_init_local(&txn[1]);
		a = txn[0].desc;
		b = txn[1].desc;
		rcu_txn_cancel(&txn[0]);
		rcu_txn_cancel(&txn[1]);
		rcu_txn_init_local(&txn[0]);
		rcu_txn_init_local(&txn[1]);
		got[0] = txn[0].desc;
		got[1] = txn[1].desc;

		/*
		 * No grace period ends while interrupts are disabled.  So B
		 * and A each go in a batch, and both batches stay queued.  C
		 * and D then stay settled.
		 */
		local_irq_save(flags);
		local_commit_open(&txn[0], s, ++k);
		local_commit_open(&txn[1], s, ++k);
		rcu_txn_init_local(&txn[0]);
		rcu_txn_init_local(&txn[1]);
		c = txn[0].desc;
		d = txn[1].desc;
		local_commit_open(&txn[0], s, ++k);
		local_commit_open(&txn[1], s, ++k);
		local_irq_restore(flags);
		rcu_barrier();

		/* This queues C and D in the batch of B, and takes B back. */
		rcu_txn_init_local(&txn[0]);
		got[2] = txn[0].desc;
		rcu_txn_cancel(&txn[0]);
		rcu_barrier();

		/* This commit queues B in the batch of C and D. */
		rcu_txn_init_local(&txn[0]);
		local_commit_open(&txn[0], s, ++k);
		rcu_txn_init_local(&txn[0]);
		rcu_txn_init_local(&txn[1]);
		got[3] = txn[0].desc;
		got[4] = txn[1].desc;
		rcu_txn_cancel(&txn[0]);
		rcu_txn_cancel(&txn[1]);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, warnings);
	}
	migrate_enable();

	KUNIT_EXPECT_PTR_NE(test, a, b);
	KUNIT_EXPECT_PTR_NE(test, c, d);
	KUNIT_EXPECT_PTR_EQ(test, got[0], b);
	KUNIT_EXPECT_PTR_EQ(test, got[1], a);
	KUNIT_EXPECT_PTR_EQ(test, got[2], b);
	KUNIT_EXPECT_PTR_EQ(test, got[3], d);
	KUNIT_EXPECT_PTR_EQ(test, got[4], c);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, k));
}

/*
 * A burst of commits on one CPU, faster than grace periods end, steals the
 * descriptors back.  It steals about once per pool's worth.
 */
static void rcu_txn_test_local_steal(struct kunit *test)
{
	unsigned long k, steals;
	void __rcu *s[2];

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	steals = __rcu_txn_local_steals();
	for (k = 1; k <= 8 * RCU_TXN_LOCAL_POOL; k++)
		local_commit(s, k);
	steals = __rcu_txn_local_steals() - steals;
	migrate_enable();

	kunit_info(test, "%lu steals\n", steals);
	KUNIT_EXPECT_GT(test, steals, 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]),
			    REUSE_V(0, 8 * RCU_TXN_LOCAL_POOL));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]),
			    REUSE_V(1, 8 * RCU_TXN_LOCAL_POOL));
}

/*
 * A steal waits for a resolve section that holds a proxy of the descriptor
 * it takes back.  If the pool reused the descriptor before the section ends,
 * the proxy would resolve to a target of a later round.  A steal that does
 * not wait would do that, and so would a reuse before the grace period.
 *
 * CPU 0 is the CPU of rcu_txn_test_local_steal_waits(), the writer.  CPU 1
 * is another CPU, where steal_park_fn() runs as the reader.  D is the local
 * descriptor of round 1, and s[0] is one of its two slots.  The writer first
 * runs local_drain(), so that no batch is queued.  __rcu_txn_local_retire()
 * then moves D to a batch of its own.  The reader runs its section with
 * interrupts disabled, so the section also holds off the grace period that D
 * waits for.  So the writer can only get D back by a steal.
 *
 *   CPU 0 (writer)                                CPU 1 (reader)
 *   rcu_txn_init_local(): takes D
 *   __rcu_txn_record_install()
 *     s[0] = proxy to a record of D
 *                                                 __rcu_txn_resolve_enter()
 *                                                 v = smp_load_acquire(&s[0])
 *                                                   v is the proxy
 *   __rcu_txn_group_commit()
 *   __rcu_txn_record_settle()
 *     s[0] = REUSE_V(0, 1)
 *   __rcu_txn_local_retire(D)
 *   local_commit(), 2 * RCU_TXN_LOCAL_POOL times
 *     rcu_txn_local_steal(): takes D back
 *       __rcu_txn_synchronize_resolve()
 *         spins
 *                                                 __rcu_txn_proxy_resolve(v)
 *                                                   returns REUSE_V(0, 1)
 *                                                 __rcu_txn_resolve_exit()
 *         returns
 *     the next commits reuse D
 */
struct steal_park {
	void __rcu **slot;
	int holding;		/* the section is open, the proxy loaded */
	void *loaded;
	void *resolved;
};

static int steal_park_fn(void *arg)
{
	struct steal_park *sp = arg;
	unsigned long flags;
	int idx;
	u64 start;
	void *v;

	local_irq_save(flags);
	idx = __rcu_txn_resolve_enter();
	/* A load-acquire, as in __rcu_txn_resolve_slow(). */
	v = unrcu_pointer(smp_load_acquire(sp->slot));
	/* Pairs with the test's load-acquire. */
	smp_store_release(&sp->holding, 1);
	start = local_clock();
	while (local_clock() - start < PARK_HOLD_NS)
		cpu_relax();
	sp->loaded = v;
	if (rcu_txn_is_proxy(v, TAG))
		v = __rcu_txn_proxy_resolve(__rcu_txn_untag(v, TAG));
	sp->resolved = v;
	__rcu_txn_resolve_exit(idx);
	local_irq_restore(flags);

	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

static void rcu_txn_test_local_steal_waits(struct kunit *test)
{
	struct steal_park sp = { };
	struct task_struct *task;
	unsigned long k, steals;
	struct rcu_txn txn;
	void __rcu *s[2];
	void *proxy;
	unsigned int cpu;
	int i;

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));
	sp.slot = &s[0];

	/* The test commits here, the reader on another CPU. */
	migrate_disable();
	cpu = cpumask_any_but(cpu_online_mask, smp_processor_id());
	if (cpu >= nr_cpu_ids) {
		migrate_enable();
		kunit_skip(test, "needs two CPUs online");
	}
	task = kthread_create(steal_park_fn, &sp, "rcu_txn_park");
	if (IS_ERR(task)) {
		migrate_enable();
		KUNIT_FAIL(test, "cannot create the kthread");
		return;
	}
	kthread_bind(task, cpu);
	/* Round 1's descriptor then goes into a batch of its own. */
	local_drain();

	/* Round 1, by hand: keep the proxies until the reader holds one. */
	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &s[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &s[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);
	proxy = rcu_access_pointer(s[0]);
	wake_up_process(task);
	/* Pairs with the store-release of steal_park_fn(). */
	while (!smp_load_acquire(&sp.holding))
		cpu_relax();
	__rcu_txn_group_commit(&txn.desc->group);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_local_retire(txn.desc);
	__rcu_txn_done(&txn);

	/* Then commit twice what the pool holds: steal, and reuse each one. */
	steals = __rcu_txn_local_steals();
	for (k = 2; k < 2 + 2 * RCU_TXN_LOCAL_POOL; k++)
		local_commit(s, k);
	steals = __rcu_txn_local_steals() - steals;
	migrate_enable();
	kthread_stop(task);

	KUNIT_EXPECT_GT(test, steals, 0);
	KUNIT_EXPECT_PTR_EQ(test, sp.loaded, proxy);
	/* Selector flipped: round 1's new target, not a later round's. */
	KUNIT_EXPECT_PTR_EQ(test, sp.resolved, REUSE_V(0, 1));
}

/*
 * Commit as local_commit() does, but by hand.  Keep each round's proxies
 * installed for a while before and after the flip, as reuse_round() does.  The
 * readers then resolve many of them.  The descriptor then goes back to its
 * pool, as rcu_txn_commit() would put it there.
 */
static void local_round(struct reuse *ru, unsigned long k)
{
	struct rcu_txn txn;
	int i;

	rcu_txn_init_local(&txn);
	for (i = 0; i < 2; i++) {
		int j = (k & 1) ? 1 - i : i;

		rcu_txn_record(&txn, &ru->slot[j], REUSE_V(j, k - 1),
			       REUSE_V(j, k), TAG);
	}
	for (i = 0; i < 2; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);
	udelay(1);
	__rcu_txn_group_commit(&txn.desc->group);
	udelay(1);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_local_retire(txn.desc);
	__rcu_txn_done(&txn);
}

/*
 * Reuse descriptors stolen back, against concurrent readers.  This is
 * rcu_txn_test_resolve_reuse() through a pool.  It runs more commits within a
 * grace period than the pool holds.
 */
#define LOCAL_REUSE_ROUNDS	REUSE_ROUNDS

static void rcu_txn_test_local_reuse(struct kunit *test)
{
	unsigned long steals = __rcu_txn_local_steals();
	long proxies;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs online");
	proxies = reuse_test(test, local_round, LOCAL_REUSE_ROUNDS);
	steals = __rcu_txn_local_steals() - steals;
	kunit_info(test, "%lu steals\n", steals);
	/* The readers raced the commits, and descriptors stolen back. */
	KUNIT_EXPECT_GT(test, proxies, 0);
	KUNIT_EXPECT_GT(test, steals, 0);
}

/*
 * Run local handles under a raw spinlock with interrupts off, and under a bit
 * spinlock.  The run must steal at least once.  Check that neither
 * call_rcu_hurry() nor the steal's busy-wait takes a sleeping lock.  On
 * PREEMPT_RT, lockdep would report one.
 */
static void rcu_txn_test_local_atomic(struct kunit *test)
{
	static DEFINE_RAW_SPINLOCK(raw_lock);
	bool tainted = test_taint(TAINT_WARN);
	unsigned long k = 0, steals;
	struct hlist_bl_head bucket;
	int locks = debug_locks;
	unsigned long flags;
	void __rcu *s[2];
	int i;

	INIT_HLIST_BL_HEAD(&bucket);
	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	steals = __rcu_txn_local_steals();
	raw_spin_lock_irqsave(&raw_lock, flags);
	for (i = 0; i < 4 * RCU_TXN_LOCAL_POOL; i++)
		local_commit(s, ++k);
	raw_spin_unlock_irqrestore(&raw_lock, flags);
	expect_no_report(test, tainted, locks);

	hlist_bl_lock(&bucket);
	for (i = 0; i < 4 * RCU_TXN_LOCAL_POOL; i++)
		local_commit(s, ++k);
	hlist_bl_unlock(&bucket);
	expect_no_report(test, tainted, locks);

	KUNIT_EXPECT_GT(test, __rcu_txn_local_steals() - steals, 0);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, k));
}

static struct kunit_case rcu_txn_test_cases[] = {
	KUNIT_CASE(rcu_txn_test_single_record),
	KUNIT_CASE(rcu_txn_test_multi_record),
	KUNIT_CASE(rcu_txn_test_commit_steps),
	KUNIT_CASE(rcu_txn_test_typed_slot),
	KUNIT_CASE(rcu_txn_test_grow),
	KUNIT_CASE(rcu_txn_test_reserve),
	KUNIT_CASE(rcu_txn_test_desc_align),
	KUNIT_CASE(rcu_txn_test_zero_tag),
	KUNIT_CASE(rcu_txn_test_cancel),
	KUNIT_CASE(rcu_txn_test_oom),
	KUNIT_CASE(rcu_txn_test_alloc_fail),
	KUNIT_CASE(rcu_txn_test_ryw_chain),
	KUNIT_CASE(rcu_txn_test_disjoint),
	KUNIT_CASE(rcu_txn_test_consumed_handle),
	KUNIT_CASE(rcu_txn_test_debug_control),
	KUNIT_CASE(rcu_txn_test_debug_owner),
	KUNIT_CASE(rcu_txn_test_debug_owner_ctx),
	KUNIT_CASE(rcu_txn_test_debug_record_over_proxy),
	KUNIT_CASE(rcu_txn_test_debug_install_over_proxy),
	KUNIT_CASE(rcu_txn_test_debug_install_over_settled),
	KUNIT_CASE(rcu_txn_test_debug_settle_clobbered),
	KUNIT_CASE(rcu_txn_test_debug_single_record_changed),
	KUNIT_CASE(rcu_txn_test_debug_commit_install_changed),
	KUNIT_CASE(rcu_txn_test_debug_duplicate_slot),
	KUNIT_CASE(rcu_txn_test_debug_commit_duplicate_slot),
	KUNIT_CASE(rcu_txn_test_debug_tagged_value),
	KUNIT_CASE(rcu_txn_test_debug_install_zero_tag),
	KUNIT_CASE(rcu_txn_test_debug_install_bad_tag),
	KUNIT_CASE(rcu_txn_test_debug_chain_tag),
	KUNIT_CASE(rcu_txn_test_debug_disjoint),
	KUNIT_CASE(rcu_txn_test_debug_stale_chain),
	KUNIT_CASE(rcu_txn_test_debug_load_proxy),
	KUNIT_CASE(rcu_txn_test_commit_atomic),
	KUNIT_CASE(rcu_txn_test_resolve_nest),
	KUNIT_CASE(rcu_txn_test_resolve_wait),
	KUNIT_CASE_SLOW(rcu_txn_test_resolve_reuse),
	KUNIT_CASE_SLOW(rcu_txn_test_resolve_reuse_delayed),
	KUNIT_CASE(rcu_txn_test_local_commit),
	KUNIT_CASE(rcu_txn_test_local_over_cap),
	KUNIT_CASE(rcu_txn_test_local_debug_second),
	KUNIT_CASE(rcu_txn_test_local_recycle),
	KUNIT_CASE(rcu_txn_test_local_order),
	KUNIT_CASE(rcu_txn_test_local_steal),
	KUNIT_CASE(rcu_txn_test_local_steal_waits),
	KUNIT_CASE_SLOW(rcu_txn_test_local_reuse),
	KUNIT_CASE(rcu_txn_test_local_atomic),
	{}
};

static struct kunit_suite rcu_txn_test_suite = {
	.name = "rcu_txn",
	.test_cases = rcu_txn_test_cases,
};

kunit_test_suite(rcu_txn_test_suite);

MODULE_DESCRIPTION("KUnit tests of the single-writer RCU pseudo-transactions");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
