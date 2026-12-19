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
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/debug_locks.h>
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/irqflags.h>
#include <linux/kthread.h>
#include <linux/list_bl.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/panic.h>
#include <linux/rcu_txn.h>
#include <linux/rcu_txn_hlist.h>
#include <linux/rcu_txn_list.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/task.h>
#include <linux/smp.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#ifdef CONFIG_X86_LOCAL_APIC
#include <asm/apic.h>
#include <asm/nmi.h>	/* register_nmi_handler() */
#endif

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
 * As EXPECT_ONE_WARNING(), with @n more warnings that fire every time.
 * Without __WARN_FLAGS, the check subtracts @n from the count.  @n is
 * unsigned, so if fewer than @n warnings fired, the difference wraps and the
 * check fails.
 */
#ifdef __WARN_FLAGS
# define EXPECT_ONE_WARNING_AND(test, n)				\
	KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1 + (n))
#else
# define EXPECT_ONE_WARNING_AND(test, n)				\
	KUNIT_EXPECT_LE(test, KUNIT_SUPPRESSED_WARNING_COUNT() - (n), 1U)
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
 * <linux/rcu_txn_hlist.h>
 */

struct hn {
	struct rcu_txn_hlist_node node;
	int key;
};

/* Freed with the test: a removed node stays valid for any reader. */
static struct rcu_txn_hlist_node *hn_new(struct kunit *test, int key)
{
	struct hn *n = kunit_kzalloc(test, sizeof(*n), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, n);
	n->key = key;
	rcu_txn_hlist_node_init(&n->node);
	return &n->node;
}

/* Build the list @keys by prepending in reverse. */
static void hlist_build(struct kunit *test, struct rcu_txn_hlist_head *head,
			const int *keys, int nr)
{
	int i;

	for (i = nr - 1; i >= 0; i--)
		rcu_txn_hlist_add_head_rcu(hn_new(test, keys[i]), head);
}

/* The test is the chain's only writer, and owns every node until it ends. */
static struct rcu_txn_hlist_node *hlist_find(struct rcu_txn_hlist_head *head,
					     int key)
{
	struct hn *n;

	rcu_txn_hlist_for_each_entry_rcu(n, head, node, true)
		if (n->key == key)
			return &n->node;
	return NULL;
}

/*
 * Check that the forward walk gives @want.  Also check that each node's pprev
 * points to the slot that points to the node.  That slot is &head->first for
 * the first node, and &prev->next for the others.  The forward walk does not
 * see a wrong pprev, but the next edit uses it.  Hence the separate check.
 */
static void hlist_expect(struct kunit *test, struct rcu_txn_hlist_head *head,
			 const int *want, int nr)
{
	struct rcu_txn_hlist_node __rcu **slot = &head->first;
	struct rcu_txn_hlist_node *p;
	int i = 0;

	rcu_txn_hlist_for_each_rcu(p, head, true) {
		if (i < nr)
			KUNIT_EXPECT_EQ(test,
					container_of(p, struct hn, node)->key,
					want[i]);
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(p->pprev), slot);
		slot = &p->next;
		i++;
	}
	KUNIT_EXPECT_EQ(test, i, nr);
}

static void rcu_txn_test_hlist_add(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int behind[] = { 1, 2, 9, 3 };
	static const int before[] = { 1, 8, 2, 9, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *fresh = hn_new(test, 0);

	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_empty(&head, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(fresh, true));
	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	hlist_expect(test, &head, keys, ARRAY_SIZE(keys));
	fresh = hlist_find(&head, 2);
	KUNIT_EXPECT_FALSE(test, rcu_txn_hlist_unhashed(fresh, true));

	rcu_txn_hlist_add_behind_rcu(hn_new(test, 9), hlist_find(&head, 2));
	hlist_expect(test, &head, behind, ARRAY_SIZE(behind));

	rcu_txn_hlist_add_before_rcu(hn_new(test, 8), hlist_find(&head, 2));
	hlist_expect(test, &head, before, ARRAY_SIZE(before));
}

static void rcu_txn_test_hlist_del(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int middle[] = { 1, 2, 4, 5 };
	static const int ends[] = { 2, 4 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *removed;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	removed = hlist_find(&head, 3);
	rcu_txn_hlist_del_rcu(removed);
	hlist_expect(test, &head, middle, ARRAY_SIZE(middle));
	/* A reader standing on the removed node still reaches the chain. */
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_hlist_next_check(removed, true),
			    hlist_find(&head, 4));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(removed, true));

	rcu_txn_hlist_del_rcu(hlist_find(&head, 1));	/* first */
	rcu_txn_hlist_del_rcu(hlist_find(&head, 5));	/* last */
	hlist_expect(test, &head, ends, ARRAY_SIZE(ends));
}

static void rcu_txn_test_hlist_replace(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 22, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *old;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	old = hlist_find(&head, 2);
	rcu_txn_hlist_replace_rcu(old, hn_new(test, 22));
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(old, true));
}

/*
 * Compose edits of neighbouring nodes of one bucket.  This is why the
 * _prepare forms read their own writes.
 */

/* Delete the adjacent 2 and 3 from 1..5 in one transaction. */
static void rcu_txn_test_hlist_compose_adjacent_del(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int want[] = { 1, 4, 5 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e2, *e3;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = hlist_find(&head, 2);
	e3 = hlist_find(&head, 3);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, e2);
	rcu_txn_hlist_del_prepare(&txn, e3);	/* the neighbour of e2 */
	/* The records: &1->next (chained), and the pprev of 2, 3 and 4. */
	KUNIT_EXPECT_EQ(test, txn.nr, 4);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/* Delete 2 and insert 9 into the same gap, behind 1, in one transaction. */
static void rcu_txn_test_hlist_compose_del_and_add(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 9, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e1, *e2;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = hlist_find(&head, 1);
	e2 = hlist_find(&head, 2);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, e2);
	rcu_txn_hlist_add_behind_prepare(&txn, hn_new(test, 9), e1);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/* Three consecutive deletes in one transaction: &1->next is chained twice. */
static void rcu_txn_test_hlist_compose_triple_del(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int want[] = { 1, 5 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e[3];
	struct rcu_txn txn;
	int i;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	for (i = 0; i < ARRAY_SIZE(e); i++)
		e[i] = hlist_find(&head, i + 2);	/* 2, 3, 4 */
	rcu_txn_init(&txn, GFP_KERNEL);
	for (i = 0; i < ARRAY_SIZE(e); i++)
		rcu_txn_hlist_del_prepare(&txn, e[i]);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * On 1 -> 2 -> 3, insert 9 behind 1, then delete 1.  The fresh node 9
 * inherits &1->next as the slot that points to it.  The delete then removes
 * the node that holds that slot.  add_behind must have recorded &9->next as
 * 2's pprev.  del(1) must then re-point head->first to the pending 9, not to
 * the committed 2.  It must also record &head->first as 9's pprev.
 *
 * A wrong pprev for 2 leaves the forward order intact here.  Only the pprev
 * check catches it.
 */
static void rcu_txn_test_hlist_compose_add_then_del_host(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 9, 2, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e1;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = hlist_find(&head, 1);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_add_behind_prepare(&txn, hn_new(test, 9), e1);
	rcu_txn_hlist_del_prepare(&txn, e1);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * On 1 -> 2 -> 3, delete 1, then insert 9 before 2.  add_before loads 2's
 * pending pprev.  It is &head->first, which del(1) recorded.  Reading 2's
 * committed pprev, &1->next, instead would link 9 behind the removed node 1.
 * The bucket would then hold 2, 3, without 9.
 */
static void rcu_txn_test_hlist_compose_del_then_add_before(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 9, 2, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e1, *e2;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = hlist_find(&head, 1);
	e2 = hlist_find(&head, 2);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, e1);
	rcu_txn_hlist_add_before_prepare(&txn, hn_new(test, 9), e2);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * Two buckets in one transaction: a node leaves one bucket and its copy
 * enters the other.  One commit switches the edges of both buckets.  This
 * test has no reader.  It checks both chains after the commit.  "Read side"
 * in <linux/rcu_txn_hlist.h> says how a lookup finds the key during such a
 * move.
 */
static void rcu_txn_test_hlist_move(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int from[] = { 1, 3 };
	static const int to[] = { 2 };
	struct rcu_txn_hlist_head a = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_head b = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn txn;

	hlist_build(test, &a, keys, ARRAY_SIZE(keys));
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, hlist_find(&a, 2));
	rcu_txn_hlist_add_head_prepare(&txn, hn_new(test, 2), &b);
	/* The two forward edges, and the pprev of both 2s and of 3. */
	KUNIT_EXPECT_EQ(test, txn.nr, 5);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &a, from, ARRAY_SIZE(from));
	hlist_expect(test, &b, to, ARRAY_SIZE(to));
}

/*
 * One _prepare alone.  A delete makes three records: its forward edge, the
 * successor's pprev and its own pprev.  Its commit installs proxies.
 * The removed node is unhashed from the commit on, not before.
 */
static void rcu_txn_test_hlist_prepare_alone(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e2;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = hlist_find(&head, 2);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, e2);
	KUNIT_EXPECT_EQ(test, txn.nr, 3);
	KUNIT_EXPECT_FALSE(test, rcu_txn_hlist_unhashed(e2, true));
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(e2, true));
}

/*
 * Make every kind of edit in one transaction over 1..5:
 * del(2), add_behind(9, 1), replace(4, 44) and add_before(8, 5).
 * The last one re-points the slot that the replace gave to 5.  That slot is
 * inside the fresh node 44.  So add_before loads 5's pending pprev to find it.
 */
static void hlist_prepare_mixed(struct kunit *test, struct rcu_txn *txn,
				struct rcu_txn_hlist_head *head)
{
	struct rcu_txn_hlist_node *e1 = hlist_find(head, 1);
	struct rcu_txn_hlist_node *e2 = hlist_find(head, 2);
	struct rcu_txn_hlist_node *e4 = hlist_find(head, 4);
	struct rcu_txn_hlist_node *e5 = hlist_find(head, 5);

	rcu_txn_hlist_del_prepare(txn, e2);
	rcu_txn_hlist_add_behind_prepare(txn, hn_new(test, 9), e1);
	rcu_txn_hlist_replace_prepare(txn, e4, hn_new(test, 44));
	rcu_txn_hlist_add_before_prepare(txn, hn_new(test, 8), e5);
}

static void rcu_txn_test_hlist_compose_mixed(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int want[] = { 1, 9, 3, 44, 8, 5 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	rcu_txn_init(&txn, GFP_KERNEL);
	hlist_prepare_mixed(test, &txn, &head);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * Cancel the same transaction.  Nothing was written outside it.  So the chain
 * and every pprev are as they were.  A later single update then finds the
 * pprev it relies on.  The nodes that the adds and the replace would have
 * hashed are still unhashed.
 */
static void rcu_txn_test_hlist_cancel(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int want[] = { 1, 2, 4, 5 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *n7, *n8, *n44;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	rcu_txn_init(&txn, GFP_KERNEL);
	hlist_prepare_mixed(test, &txn, &head);
	rcu_txn_cancel(&txn);
	hlist_expect(test, &head, keys, ARRAY_SIZE(keys));

	n7 = hn_new(test, 7);
	n8 = hn_new(test, 8);
	n44 = hn_new(test, 44);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_add_head_prepare(&txn, n7, &head);
	rcu_txn_hlist_add_before_prepare(&txn, n8, hlist_find(&head, 5));
	rcu_txn_hlist_replace_prepare(&txn, hlist_find(&head, 4), n44);
	rcu_txn_cancel(&txn);
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n7, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n8, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n44, true));
	hlist_expect(test, &head, keys, ARRAY_SIZE(keys));

	rcu_txn_hlist_del_rcu(hlist_find(&head, 3));
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * Run out of memory after two edits.  The test sets the sticky state by
 * hand, as a failed record() leaves it.  commit() reports it and publishes
 * nothing.  The edits recorded before the failure change no pprev either:
 * the node they would have added stays unhashed.
 */
static void rcu_txn_test_hlist_oom(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3, 4, 5 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e1, *e2, *e4, *n9, *n44;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = hlist_find(&head, 1);
	e2 = hlist_find(&head, 2);
	e4 = hlist_find(&head, 4);
	n9 = hn_new(test, 9);
	n44 = hn_new(test, 44);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, e2);
	rcu_txn_hlist_add_behind_prepare(&txn, n9, e1);
	txn.state = RCU_TXN_OOM;
	rcu_txn_hlist_replace_prepare(&txn, e4, n44);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -ENOMEM);
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n9, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n44, true));
	hlist_expect(test, &head, keys, ARRAY_SIZE(keys));
}

/*
 * Run out of memory, then anchor edits on a node that the transaction added
 * after the failure.  The add recorded nothing, so the node still reads as
 * unhashed.  That is not a caller bug: each edit is skipped without a
 * warning, and commit() reports -ENOMEM.
 */
static void rcu_txn_test_hlist_oom_anchor(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *n9, *n10, *n11, *n12;
	struct rcu_txn txn;

	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	n9 = hn_new(test, 9);
	n10 = hn_new(test, 10);
	n11 = hn_new(test, 11);
	n12 = hn_new(test, 12);
	rcu_txn_init(&txn, GFP_KERNEL);
	txn.state = RCU_TXN_OOM;
	kunit_warning_suppress(test) {
		rcu_txn_hlist_add_head_prepare(&txn, n9, &head);
		rcu_txn_hlist_add_behind_prepare(&txn, n10, n9);
		rcu_txn_hlist_add_before_prepare(&txn, n11, n9);
		rcu_txn_hlist_replace_prepare(&txn, n9, n12);
		rcu_txn_hlist_del_prepare(&txn, n9);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -ENOMEM);
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n9, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n10, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n11, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n12, true));
	hlist_expect(test, &head, keys, ARRAY_SIZE(keys));
}

/*
 * Single updates anchored on an unhashed node.  Each one warns once and does
 * nothing, with or without CONFIG_DEBUG_RCU_TXN.
 */
static void rcu_txn_test_hlist_rcu_unhashed(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e2, *n9;

	/* CHECK_DATA_CORRUPTION() is then a BUG. */
	if (IS_ENABLED(CONFIG_BUG_ON_DATA_CORRUPTION))
		kunit_skip(test, "CONFIG_BUG_ON_DATA_CORRUPTION is on");
	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = hlist_find(&head, 2);
	n9 = hn_new(test, 9);
	rcu_txn_hlist_del_rcu(e2);
	kunit_warning_suppress(test) {
		rcu_txn_hlist_del_rcu(e2);		/* a second delete */
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
		rcu_txn_hlist_replace_rcu(e2, n9);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
		rcu_txn_hlist_add_behind_rcu(n9, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 3);
		rcu_txn_hlist_add_before_rcu(n9, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 4);
	}
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_hlist_next_check(e2, true),
			    hlist_find(&head, 3));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(e2, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n9, true));
	KUNIT_EXPECT_NULL(test, rcu_txn_hlist_next_check(n9, true));
}

/*
 * Edits anchored on a node that the same transaction deleted.  The anchor's
 * pending pprev is NULL.  Each edit warns once and records nothing, with or
 * without CONFIG_DEBUG_RCU_TXN.  The delete still commits.
 */
static void rcu_txn_test_hlist_ghost_anchor(struct kunit *test)
{
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 3 };
	struct rcu_txn_hlist_head head = RCU_TXN_HLIST_HEAD_INIT;
	struct rcu_txn_hlist_node *e2, *n9;
	struct rcu_txn txn;
	unsigned int nr;

	/* CHECK_DATA_CORRUPTION() is then a BUG. */
	if (IS_ENABLED(CONFIG_BUG_ON_DATA_CORRUPTION))
		kunit_skip(test, "CONFIG_BUG_ON_DATA_CORRUPTION is on");
	hlist_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = hlist_find(&head, 2);
	n9 = hn_new(test, 9);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_hlist_del_prepare(&txn, e2);
	nr = txn.nr;
	kunit_warning_suppress(test) {
		rcu_txn_hlist_add_behind_prepare(&txn, n9, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
		rcu_txn_hlist_add_before_prepare(&txn, n9, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
		rcu_txn_hlist_replace_prepare(&txn, e2, n9);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 3);
		rcu_txn_hlist_del_prepare(&txn, e2);	/* a second delete */
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 4);
	}
	KUNIT_EXPECT_EQ(test, txn.nr, nr);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	hlist_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(e2, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_hlist_unhashed(n9, true));
}

/*
 * <linux/rcu_txn_list.h>
 */

struct ln {
	struct rcu_txn_list_node node;
	int key;
};

/* Freed with the test: a removed node stays valid for any reader. */
static struct rcu_txn_list_node *ln_new(struct kunit *test, int key)
{
	struct ln *n = kunit_kzalloc(test, sizeof(*n), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, n);
	n->key = key;
	return &n->node;
}

/* Build the list @keys by appending. */
static void list_build(struct kunit *test, struct rcu_txn_list_head *head,
		       const int *keys, int nr)
{
	int i;

	for (i = 0; i < nr; i++)
		rcu_txn_list_add_tail_rcu(ln_new(test, keys[i]), head);
}

/* The test is the list's only writer, and owns every node until it ends. */
static struct rcu_txn_list_node *list_find(struct rcu_txn_list_head *head,
					   int key)
{
	struct ln *n;

	rcu_txn_list_for_each_entry_rcu(n, head, node, true)
		if (n->key == key)
			return &n->node;
	return NULL;
}

/*
 * Check that the forward walk gives @want and the backward walk its mirror.
 * Check that next and prev are mutual inverses at every edge of the ring,
 * sentinel included.
 */
static void list_expect(struct kunit *test, struct rcu_txn_list_head *head,
			const int *want, int nr)
{
	struct rcu_txn_list_node *p, *q;
	struct ln *n;
	int i = 0;

	rcu_txn_list_for_each_entry_rcu(n, head, node, true) {
		if (i < nr)
			KUNIT_EXPECT_EQ(test, n->key, want[i]);
		i++;
	}
	KUNIT_EXPECT_EQ(test, i, nr);
	rcu_txn_list_for_each_entry_reverse_rcu(n, head, node, true) {
		i--;
		if (i >= 0)
			KUNIT_EXPECT_EQ(test, n->key, want[i]);
	}
	KUNIT_EXPECT_EQ(test, i, 0);
	p = &head->node;
	do {
		q = rcu_txn_list_next_check(p, true);
		KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(q, true), p);
		p = q;
	} while (p != &head->node);
}

/* The value that the next of a removed node holds, when @next follows it. */
static void *list_dead(struct rcu_txn_list_node *next)
{
	return (void *)((unsigned long)next | RCU_TXN_LIST_DEAD);
}

/*
 * Walk forward from @from to the head, as a reader standing on @from does.
 * Check that the walk gives @want.  @from may be a removed node.  No step may
 * return a pointer that carries the proxy tag or the unlinked mark.
 */
static void list_expect_from(struct kunit *test, struct rcu_txn_list_head *head,
			     struct rcu_txn_list_node *from, const int *want,
			     int nr)
{
	struct rcu_txn_list_node *p = from;
	int i;

	for (i = 0; i <= nr; i++) {
		p = rcu_txn_list_next_check(p, true);
		KUNIT_ASSERT_EQ(test, (unsigned long)p &
				(RCU_TXN_LIST_TAG | RCU_TXN_LIST_DEAD), 0);
		if (p == &head->node)
			break;
		if (i < nr)
			KUNIT_EXPECT_EQ(test,
					container_of(p, struct ln, node)->key,
					want[i]);
	}
	KUNIT_EXPECT_EQ(test, i, nr);
}

/* Step forward with a load-acquire, as a reader does. */
static struct rcu_txn_list_node *
list_next_acquire(struct rcu_txn_list_node *node)
{
	struct rcu_txn_list_node *next;

	rcu_read_lock();
	next = rcu_txn_list_next_acquire_rcu(node);
	rcu_read_unlock();
	return next;
}

/* Test the unlinked mark of @node, as a reader does. */
static bool list_unlinked_rcu(struct rcu_txn_list_node *node)
{
	bool unlinked;

	rcu_read_lock();
	unlinked = rcu_txn_list_unlinked(node);
	rcu_read_unlock();
	return unlinked;
}

static void rcu_txn_test_list_add(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	RCU_TXN_LIST_HEAD(tail);
	static const int at_head[] = { 3, 2, 1 };
	static const int keys[] = { 1, 2, 3 };
	static const int middle[] = { 1, 8, 2, 9, 3 };
	int i;

	KUNIT_EXPECT_TRUE(test, rcu_txn_list_empty(&head, true));
	list_expect(test, &head, NULL, 0);
	rcu_read_lock();
	KUNIT_EXPECT_NULL(test, rcu_txn_list_first_or_null_rcu(&head, struct ln,
								node));
	KUNIT_EXPECT_NULL(test, rcu_txn_list_last_or_null_rcu(&head, struct ln,
							       node));
	rcu_read_unlock();

	for (i = 1; i <= 3; i++)
		rcu_txn_list_add_rcu(ln_new(test, i), &head);
	list_expect(test, &head, at_head, ARRAY_SIZE(at_head));

	list_build(test, &tail, keys, ARRAY_SIZE(keys));
	list_expect(test, &tail, keys, ARRAY_SIZE(keys));
	rcu_read_lock();
	KUNIT_EXPECT_EQ(test, rcu_txn_list_first_or_null_rcu(&tail, struct ln,
							     node)->key, 1);
	KUNIT_EXPECT_EQ(test, rcu_txn_list_last_or_null_rcu(&tail, struct ln,
							    node)->key, 3);
	/* The load-acquire accessors step as the plain ones do. */
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_acquire_rcu(&tail.node),
			    rcu_txn_list_next_rcu(&tail.node));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_acquire_rcu(&tail.node),
			    rcu_txn_list_prev_rcu(&tail.node));
	rcu_read_unlock();

	rcu_txn_list_add_after_rcu(ln_new(test, 9), list_find(&tail, 2));
	rcu_txn_list_add_before_rcu(ln_new(test, 8), list_find(&tail, 2));
	list_expect(test, &tail, middle, ARRAY_SIZE(middle));
}

static void rcu_txn_test_list_del(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int middle[] = { 1, 2, 4, 5 };
	static const int ends[] = { 2, 4 };
	static const int after[] = { 4, 5 };
	struct rcu_txn_list_node *removed;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	removed = list_find(&head, 3);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(removed, true));
	rcu_txn_list_del_rcu(removed);
	list_expect(test, &head, middle, ARRAY_SIZE(middle));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(removed, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(list_find(&head, 2),
						       true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(list_find(&head, 4),
						       true));
	/* A reader standing on the removed node leaves in either direction. */
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(removed, true),
			    list_find(&head, 4));
	KUNIT_EXPECT_PTR_EQ(test, list_next_acquire(removed),
			    list_find(&head, 4));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(removed, true),
			    list_find(&head, 2));
	list_expect_from(test, &head, removed, after, ARRAY_SIZE(after));

	rcu_txn_list_del_rcu(list_find(&head, 1));	/* first */
	rcu_txn_list_del_rcu(list_find(&head, 5));	/* last */
	list_expect(test, &head, ends, ARRAY_SIZE(ends));

	rcu_txn_list_del_rcu(list_find(&head, 2));
	rcu_txn_list_del_rcu(list_find(&head, 4));
	list_expect(test, &head, NULL, 0);
}

static void rcu_txn_test_list_replace(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 22, 3 };
	struct rcu_txn_list_node *old, *new = ln_new(test, 22);

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	old = list_find(&head, 2);
	rcu_txn_list_replace_rcu(old, new);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	/* The replace marks the old node, not the new one. */
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(old, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(new, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(old, true),
			    list_find(&head, 3));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(old, true),
			    list_find(&head, 1));
}

/*
 * Run the install, commit and settle steps of a delete by hand.  Check what a
 * reader sees of its two edges.  Both directions are old until the single
 * flip, and new after it.
 *
 * Ring: head <-> A <-> B <-> head.  Delete A:
 *   forward edge:  head->next: A -> B
 *   backward edge: B->prev:    A -> head
 */
static void rcu_txn_test_list_proxy_phases(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2 };
	static const int want[] = { 2 };
	struct rcu_txn_list_node *a, *b;
	struct rcu_txn_record rec[2];
	struct rcu_txn_group group;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	a = list_find(&head, 1);
	b = list_find(&head, 2);

	__rcu_txn_group_init(&group);
	__rcu_txn_record_set(&rec[0], rcu_txn_slot(&head.node.next), a, b,
			     RCU_TXN_LIST_TAG);
	__rcu_txn_record_set(&rec[1], rcu_txn_slot(&b->prev), a, &head.node,
			     RCU_TXN_LIST_TAG);
	__rcu_txn_record_install(&group, &rec[0]);
	__rcu_txn_record_install(&group, &rec[1]);

	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(&head.node, true), a);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(b, true), a);

	__rcu_txn_group_commit(&group);	/* one flip switches both edges */

	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(&head.node, true), b);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(b, true), &head.node);

	/* No reader holds a proxy here: the records need no grace period. */
	__rcu_txn_record_settle(&rec[0]);
	__rcu_txn_record_settle(&rec[1]);
	list_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * Run the commit of rcu_txn_list_del_prepare() step by step.  It has three
 * records.  The third one marks the removed node.  A reader sees the node
 * linked and both edges old until the single flip.  After the flip, it sees
 * the node unlinked and both edges new.
 *
 * Ring: head <-> A <-> B <-> C <-> head.  Delete B.
 */
static void rcu_txn_test_list_del_phases(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 3 };
	static const int after[] = { 3 };
	struct rcu_txn_list_node *a, *b, *c;
	struct rcu_txn txn;
	unsigned int i;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	a = list_find(&head, 1);
	b = list_find(&head, 2);
	c = list_find(&head, 3);

	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txn, 3));
	rcu_txn_list_del_prepare(&txn, b);
	KUNIT_ASSERT_EQ(test, txn.nr, 3);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_pending_unlinked(&txn, b));
	for (i = 0; i < txn.nr; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);

	/* The next of B holds a proxy.  Its old target has no mark. */
	KUNIT_EXPECT_TRUE(test, rcu_txn_is_proxy(rcu_access_pointer(b->next),
						 RCU_TXN_LIST_TAG));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(b, true));
	KUNIT_EXPECT_FALSE(test, list_unlinked_rcu(b));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(a, true), b);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(c, true), b);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(b, true), c);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(b, true), a);

	__rcu_txn_group_commit(&txn.desc->group);	/* one flip */

	/* The new target of that proxy carries the mark.  A step clears it. */
	KUNIT_EXPECT_TRUE(test, rcu_txn_is_proxy(rcu_access_pointer(b->next),
						 RCU_TXN_LIST_TAG));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(b, true));
	KUNIT_EXPECT_TRUE(test, list_unlinked_rcu(b));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(a, true), c);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(c, true), a);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(b, true), c);
	KUNIT_EXPECT_PTR_EQ(test, list_next_acquire(b), c);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(b, true), a);

	/* No reader holds a proxy here: the records need no grace period. */
	for (i = 0; i < txn.nr; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_free_desc(txn.desc);
	__rcu_txn_done(&txn);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(b->next), list_dead(c));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(b, true));
	list_expect(test, &head, want, ARRAY_SIZE(want));
	list_expect_from(test, &head, b, after, ARRAY_SIZE(after));
}

/*
 * Delete the adjacent 2 and 3 from 1..5 in one transaction, in either order.
 * A reader standing on 2 steps to the removed 3, then to 4.
 */
static void list_compose_adjacent_del(struct kunit *test, bool reverse)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int want[] = { 1, 4, 5 };
	static const int after[] = { 3, 4, 5 };
	struct rcu_txn_list_node *e2, *e3;
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);
	rcu_txn_init(&txn, GFP_KERNEL);
	if (!reverse) {
		rcu_txn_list_del_prepare(&txn, e2);
		rcu_txn_list_del_prepare(&txn, e3);	/* e2's neighbour */
		/*
		 * &1->next is chained.  &3->prev, &4->prev, &2->next and
		 * &3->next are one record each.
		 */
		KUNIT_EXPECT_EQ(test, txn.nr, 5);
	} else {
		rcu_txn_list_del_prepare(&txn, e3);
		rcu_txn_list_del_prepare(&txn, e2);
		/*
		 * &4->prev and &2->next are chained.  &3->next and &1->next
		 * are one record each.
		 */
		KUNIT_EXPECT_EQ(test, txn.nr, 4);
	}
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e3, true));
	if (!reverse)
		list_expect_from(test, &head, e2, after, ARRAY_SIZE(after));
	else
		list_expect_from(test, &head, e2, after + 1,
				 ARRAY_SIZE(after) - 1);
	list_expect_from(test, &head, e3, after + 1, ARRAY_SIZE(after) - 1);
}

static void rcu_txn_test_list_compose_adjacent_del(struct kunit *test)
{
	list_compose_adjacent_del(test, false);
}

static void rcu_txn_test_list_compose_adjacent_del_reverse(struct kunit *test)
{
	list_compose_adjacent_del(test, true);
}

/*
 * Delete 2 and insert 9 into the same gap in one transaction: both edges of
 * the gap are written twice.
 */
static void rcu_txn_test_list_compose_del_and_add(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 9, 3 };
	struct rcu_txn_list_node *e1, *e2, *n9 = ln_new(test, 9);
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e2 = list_find(&head, 2);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_del_prepare(&txn, e2);
	rcu_txn_list_add_after_prepare(&txn, n9, e1);
	/* The two edges of the gap, and the mark in &2->next. */
	KUNIT_EXPECT_EQ(test, txn.nr, 3);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(n9, true));
	/* A reader standing on 2 leaves past 9. */
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(e2, true),
			    list_find(&head, 3));
}

/*
 * Add 9 after 1, then delete a node next to it, in one transaction.  The
 * delete reads the links that the add left pending.
 */
static void rcu_txn_test_list_compose_add_then_del(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int succ[] = { 1, 9, 3 };		/* then delete 2 */
	static const int anchor[] = { 9, 3 };		/* then delete 1 */
	static const int itself[] = { 3 };		/* then delete 9 */
	struct rcu_txn_list_node *e1, *e2, *e3, *n9;
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);

	n9 = ln_new(test, 9);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_add_after_prepare(&txn, n9, e1);
	rcu_txn_list_del_prepare(&txn, e2);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, succ, ARRAY_SIZE(succ));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(n9, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(e2, true), e3);

	/* Delete the anchor of the add. */
	rcu_txn_list_del_rcu(n9);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_add_after_prepare(&txn, n9, e1);
	rcu_txn_list_del_prepare(&txn, e1);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, anchor, ARRAY_SIZE(anchor));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e1, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(n9, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(e1, true), n9);

	/* Delete the node that the transaction has just added. */
	rcu_txn_list_del_rcu(n9);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_add_before_prepare(&txn, n9, e3);
	rcu_txn_list_del_prepare(&txn, n9);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, itself, ARRAY_SIZE(itself));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n9, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(n9->next), list_dead(e3));
}

/*
 * Add 9 after 1, then move 3 after 9, in one transaction.  The move is
 * anchored on a node that is linked only in the transaction.
 */
static void rcu_txn_test_list_compose_add_then_move(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 9, 3, 2 };
	struct rcu_txn_list_node *e3, *n9 = ln_new(test, 9);
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e3 = list_find(&head, 3);
	rcu_txn_list_node_init(n9);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_add_after_prepare(&txn, n9, list_find(&head, 1));
	rcu_txn_list_move_after_prepare(&txn, e3, n9);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e3, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(n9, true));
}

/*
 * Move 3 to the front, then delete it, in one transaction.  The mark chains
 * onto the next that the move gave to 3.
 */
static void rcu_txn_test_list_compose_move_then_del(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 2 };
	struct rcu_txn_list_node *e1, *e3;
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e3 = list_find(&head, 3);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_move_after_prepare(&txn, e3, &head.node);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_pending_unlinked(&txn, e3));
	rcu_txn_list_del_prepare(&txn, e3);
	/* The delete chains onto three of the six records of the move. */
	KUNIT_EXPECT_EQ(test, txn.nr, 6);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e3, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e3->next), list_dead(e1));
}

/* Three consecutive deletes in one transaction: &1->next is chained twice. */
static void rcu_txn_test_list_compose_triple_del(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int want[] = { 1, 5 };
	struct rcu_txn_list_node *e[3];
	struct rcu_txn txn;
	int i;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	for (i = 0; i < ARRAY_SIZE(e); i++)
		e[i] = list_find(&head, i + 2);		/* 2, 3, 4 */
	rcu_txn_init(&txn, GFP_KERNEL);
	for (i = 0; i < ARRAY_SIZE(e); i++)
		rcu_txn_list_del_prepare(&txn, e[i]);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
}

/* The moves of a node, in a transaction of their own. */
static void rcu_txn_test_list_move(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4, 5 };
	static const int front[] = { 4, 1, 2, 3, 5 };
	static const int tail[] = { 1, 2, 3, 5, 4 };
	static const int past_next[] = { 1, 3, 2, 5, 4 };
	struct rcu_txn_list_node *e1, *e2, *e3, *e4;
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);
	e4 = list_find(&head, 4);

	rcu_txn_list_move_rcu(e4, &head);
	list_expect(test, &head, front, ARRAY_SIZE(front));
	rcu_txn_list_move_tail_rcu(e4, &head);
	list_expect(test, &head, tail, ARRAY_SIZE(tail));
	/* Past its next, then back before it: @pos is next to the node. */
	rcu_txn_list_move_after_rcu(e2, e3);
	list_expect(test, &head, past_next, ARRAY_SIZE(past_next));
	rcu_txn_list_move_before_rcu(e2, e3);
	list_expect(test, &head, tail, ARRAY_SIZE(tail));

	/* Where it already is: nothing is recorded. */
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_move_after_prepare(&txn, e2, e1);
	rcu_txn_list_move_before_prepare(&txn, e1, e2);
	KUNIT_EXPECT_EQ(test, txn.nr, 0);
	rcu_txn_cancel(&txn);
}

/*
 * Check what a reader sees of the six edges of a move, across install, commit
 * and settle.  It sees the old list until the single flip, and the new one
 * after.  This includes the links of the moved node itself.
 *
 * Ring: head <-> A <-> B <-> C <-> D <-> head.  Move D after A.
 */
static void rcu_txn_test_list_move_phases(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4 };
	static const int want[] = { 1, 4, 2, 3 };
	struct rcu_txn_list_node *a, *b, *c, *d, *h = &head.node;
	struct rcu_txn txn;
	unsigned int i;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	a = list_find(&head, 1);
	b = list_find(&head, 2);
	c = list_find(&head, 3);
	d = list_find(&head, 4);

	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, rcu_txn_reserve(&txn, 6));
	rcu_txn_list_move_after_prepare(&txn, d, a);
	KUNIT_ASSERT_EQ(test, txn.nr, 6);
	for (i = 0; i < txn.nr; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);

	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(a, true), b);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(b, true), a);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(c, true), d);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(h, true), d);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(d, true), h);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(d, true), c);

	/* One flip switches the six edges. */
	__rcu_txn_group_commit(&txn.desc->group);

	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(a, true), d);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(b, true), d);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(c, true), h);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(h, true), c);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(d, true), b);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(d, true), a);

	/* No reader holds a proxy here: the records need no grace period. */
	for (i = 0; i < txn.nr; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_free_desc(txn.desc);
	__rcu_txn_done(&txn);
	list_expect(test, &head, want, ARRAY_SIZE(want));
}

/* Two moves to the front in one transaction: their edges chain. */
static void rcu_txn_test_list_compose_moves(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4 };
	static const int want[] = { 4, 3, 1, 2 };
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_move_after_prepare(&txn, list_find(&head, 3), &head.node);
	rcu_txn_list_move_after_prepare(&txn, list_find(&head, 4), &head.node);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * A transaction declared disjoint turns off what makes edits compose.
 * CONFIG_DEBUG_RCU_TXN then warns when an edit loads or records a link that an
 * earlier edit already recorded.  Here the transaction deletes 2 and then 3,
 * which share links.  The second delete warns three times:
 *
 *   - the load of &3->prev;
 *   - the load of &2->next, by the check of CONFIG_DEBUG_RCU_TXN that 3 is
 *     linked;
 *   - the record of &2->next.
 */
static void rcu_txn_test_list_debug_disjoint_compose(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3, 4 };
	struct rcu_txn_list_node *e2, *e3;
	struct rcu_txn txn;

	need_debug(test);
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_declare_disjoint(&txn);
	rcu_txn_list_del_prepare(&txn, e2);
	kunit_warning_suppress(test) {
		rcu_txn_list_del_prepare(&txn, e3);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 3);
	}
	rcu_txn_cancel(&txn);
	list_expect(test, &head, keys, ARRAY_SIZE(keys));
}

/*
 * On 1 -> 2 -> 3, delete node 2, then add it again after 1, in the same
 * transaction.  This is a caller bug, and only CONFIG_DEBUG_RCU_TXN warns
 * about it.  The add is at the place that 2 has, so its plain stores leave
 * the links of 2 as they are.  The test cancels the transaction, and the list
 * is unchanged.  A commit would leave 2 in the list with the unlinked mark.
 */
static void rcu_txn_test_list_debug_del_then_add(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	struct rcu_txn_list_node *e2;
	struct rcu_txn txn;

	need_debug(test);
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = list_find(&head, 2);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_del_prepare(&txn, e2);
	kunit_warning_suppress(test) {
		rcu_txn_list_add_after_prepare(&txn, e2, list_find(&head, 1));
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
	list_expect(test, &head, keys, ARRAY_SIZE(keys));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));
}

/*
 * Reach the check that only CONFIG_DEBUG_RCU_TXN makes: the neighbours of a
 * node to delete must point back to it.
 *
 * On 1 -> 2 -> 3, a first transaction deletes 2 and adds 9 after 1.  It
 * commits.  The list is 1 -> 9 -> 3.  Node 2 is unlinked, and still points
 * to 1 and 3.  In every build, the unlinked mark would make a second delete
 * of 2 a skipped operation.  So the test clears the mark of 2 by hand.
 *
 * A second transaction then deletes 2.  It warns once: 1 and 3 do not point
 * back to 2.  The warning does not stop the delete.  So the test cancels
 * this transaction.  Its commit would link 1 to 3 and drop node 9.
 */
static void rcu_txn_test_list_debug_unlinked(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 9, 3 };
	struct rcu_txn_list_node *e2;
	struct rcu_txn txn;

	need_debug(test);
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = list_find(&head, 2);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_del_prepare(&txn, e2);
	rcu_txn_list_add_after_prepare(&txn, ln_new(test, 9),
				       list_find(&head, 1));
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	RCU_INIT_POINTER(e2->next, list_find(&head, 3));
	rcu_txn_init(&txn, GFP_KERNEL);
	kunit_warning_suppress(test) {
		rcu_txn_list_del_prepare(&txn, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	rcu_txn_cancel(&txn);
	list_expect(test, &head, want, ARRAY_SIZE(want));
}

/*
 * The unlinked state of a node through its life.  The node is unlinked after
 * its initialization, linked after an add, and unlinked again after a delete
 * or a replace.  A move keeps it linked.
 */
static void rcu_txn_test_list_unlinked(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int gone[] = { 1, 3 };
	static const int back[] = { 2, 1, 3 };
	static const int replaced[] = { 2, 1, 33 };
	static const int moved[] = { 1, 33, 2 };
	struct rcu_txn_list_node fresh = RCU_TXN_LIST_NODE_INIT;
	struct rcu_txn_list_node *e1, *e2, *e3, *n33 = ln_new(test, 33);
	struct rcu_txn txn;

	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(&fresh, true));
	rcu_txn_list_node_init(n33);
	KUNIT_EXPECT_TRUE(test, list_unlinked_rcu(n33));

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_FALSE(test, list_unlinked_rcu(e2));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(&head.node, true));

	/* A cancelled delete leaves the node linked. */
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_del_prepare(&txn, e2);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_pending_unlinked(&txn, e2));
	rcu_txn_cancel(&txn);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));

	/* A delete marks its node from the commit on, not before. */
	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_pending_unlinked(&txn, e2));
	rcu_txn_list_del_prepare(&txn, e2);
	/* The two edges, and the mark in &2->next. */
	KUNIT_EXPECT_EQ(test, txn.nr, 3);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_pending_unlinked(&txn, e2));
	/* The pending next is read without the mark. */
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_pending(&txn, &e2->next), e3);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_TRUE(test, list_unlinked_rcu(e2));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e2->next), list_dead(e3));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e2->prev), e1);
	list_expect(test, &head, gone, ARRAY_SIZE(gone));

	/* An add links the node again.  It clears the mark. */
	rcu_txn_list_add_rcu(e2, &head);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e2->next), e1);
	list_expect(test, &head, back, ARRAY_SIZE(back));

	/* A replace marks the old node, not the new one. */
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_replace_prepare(&txn, e3, n33);
	KUNIT_EXPECT_EQ(test, txn.nr, 3);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e3, true));
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(n33, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e3->next),
			    list_dead(&head.node));
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_next_check(e3, true),
			    &head.node);
	KUNIT_EXPECT_PTR_EQ(test, rcu_txn_list_prev_check(e3, true), e1);
	list_expect(test, &head, replaced, ARRAY_SIZE(replaced));

	/* A move keeps the node linked. */
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_move_before_prepare(&txn, e2, &head.node);
	KUNIT_EXPECT_EQ(test, txn.nr, 6);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_pending_unlinked(&txn, e2));
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e2->next), &head.node);
	list_expect(test, &head, moved, ARRAY_SIZE(moved));
	rcu_txn_list_move_rcu(e2, &head);
	KUNIT_EXPECT_FALSE(test, rcu_txn_list_unlinked(e2, true));
	list_expect(test, &head, replaced, ARRAY_SIZE(replaced));
}

/*
 * Operations on an unlinked node, and operations anchored on one.  Each one
 * warns once and does nothing, with or without CONFIG_DEBUG_RCU_TXN.  The
 * list is as it was.
 *
 * On 1 -> 2 -> 3, the test first deletes 2, then adds 9 after 1.  The list
 * is 1 -> 9 -> 3, and 2 still points to 1 and 3.  So a second delete of 2
 * that went through would link 1 to 3 and drop node 9.
 */
static void rcu_txn_test_list_unlinked_skipped(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 9, 3 };
	struct rcu_txn_list_node *e1, *e2, *e3;
	struct rcu_txn_list_node *n8 = ln_new(test, 8), *n9 = ln_new(test, 9);

	/* CHECK_DATA_CORRUPTION() is then a BUG. */
	if (IS_ENABLED(CONFIG_BUG_ON_DATA_CORRUPTION))
		kunit_skip(test, "CONFIG_BUG_ON_DATA_CORRUPTION is on");
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);
	rcu_txn_list_node_init(n8);
	rcu_txn_list_del_rcu(e2);
	rcu_txn_list_add_after_rcu(n9, e1);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	kunit_warning_suppress(test) {
		rcu_txn_list_del_rcu(e2);		/* a second delete */
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
		rcu_txn_list_replace_rcu(e2, n8);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
		rcu_txn_list_move_rcu(e2, &head);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 3);
		rcu_txn_list_move_tail_rcu(e2, &head);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 4);
		/* Anchored on the unlinked node. */
		rcu_txn_list_add_after_rcu(n8, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 5);
		rcu_txn_list_add_before_rcu(n8, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 6);
		rcu_txn_list_move_after_rcu(e3, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 7);
		rcu_txn_list_move_before_rcu(e3, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 8);
		/* A node that was never added. */
		rcu_txn_list_del_rcu(n8);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 9);
	}
	list_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n8, true));
	/* The links of node 2 are as its delete left them. */
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e2->next), list_dead(e3));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(e2->prev), e1);
}

/*
 * A zeroed node that never went through rcu_txn_list_node_init() carries no
 * unlinked mark.  Its next is NULL, which also means unlinked.  A delete, a
 * replace and a move of it each warn once and do nothing.  So does an add
 * anchored on it.  Without the NULL test, each one would dereference NULL.
 */
static void rcu_txn_test_list_zeroed_skipped(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	struct rcu_txn_list_node *zeroed = ln_new(test, 7);
	struct rcu_txn_list_node *n8 = ln_new(test, 8);
	struct rcu_txn txn;

	/* CHECK_DATA_CORRUPTION() is then a BUG. */
	if (IS_ENABLED(CONFIG_BUG_ON_DATA_CORRUPTION))
		kunit_skip(test, "CONFIG_BUG_ON_DATA_CORRUPTION is on");
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	KUNIT_ASSERT_NULL(test, rcu_access_pointer(zeroed->next));
	/* Stop here if the node passes for linked: the edits would crash. */
	KUNIT_ASSERT_TRUE(test, rcu_txn_list_unlinked(zeroed, true));
	KUNIT_ASSERT_TRUE(test, list_unlinked_rcu(zeroed));
	rcu_txn_init(&txn, GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_pending_unlinked(&txn, zeroed));
	rcu_txn_cancel(&txn);
	kunit_warning_suppress(test) {
		rcu_txn_list_del_rcu(zeroed);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
		rcu_txn_list_replace_rcu(zeroed, n8);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
		rcu_txn_list_move_rcu(zeroed, &head);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 3);
		rcu_txn_list_move_tail_rcu(zeroed, &head);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 4);
		/* Anchored on the zeroed node. */
		rcu_txn_list_add_after_rcu(n8, zeroed);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 5);
	}
	list_expect(test, &head, keys, ARRAY_SIZE(keys));
	KUNIT_EXPECT_NULL(test, rcu_access_pointer(zeroed->next));
	KUNIT_EXPECT_NULL(test, rcu_access_pointer(zeroed->prev));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n8, true));
}

/*
 * The same, for a node that an earlier edit of the transaction deleted.  Each
 * edit warns once and records nothing.  The delete still commits.
 */
static void rcu_txn_test_list_ghost_anchor(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static const int want[] = { 1, 3 };
	struct rcu_txn_list_node *e1, *e2, *e3, *n9 = ln_new(test, 9);
	struct rcu_txn txn;
	unsigned int nr;

	/* CHECK_DATA_CORRUPTION() is then a BUG. */
	if (IS_ENABLED(CONFIG_BUG_ON_DATA_CORRUPTION))
		kunit_skip(test, "CONFIG_BUG_ON_DATA_CORRUPTION is on");
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e1 = list_find(&head, 1);
	e2 = list_find(&head, 2);
	e3 = list_find(&head, 3);
	rcu_txn_list_node_init(n9);
	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_list_del_prepare(&txn, e2);
	nr = txn.nr;
	kunit_warning_suppress(test) {
		rcu_txn_list_add_after_prepare(&txn, n9, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
		rcu_txn_list_add_before_prepare(&txn, n9, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2);
		rcu_txn_list_replace_prepare(&txn, e2, n9);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 3);
		rcu_txn_list_del_prepare(&txn, e2);	/* a second delete */
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 4);
		rcu_txn_list_move_after_prepare(&txn, e2, e1);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 5);
		rcu_txn_list_move_after_prepare(&txn, e3, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 6);
		rcu_txn_list_move_before_prepare(&txn, e1, e2);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 7);
	}
	KUNIT_EXPECT_EQ(test, txn.nr, nr);
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), 0);
	list_expect(test, &head, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(e2, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n9, true));
}

/*
 * A single operation that finds no descriptor is not done.  It warns, and the
 * list is unchanged.  The test first opens as many local handles as the pool
 * holds.  The operation then warns in two places.  rcu_txn_init_local()
 * warns once per boot.  CHECK_DATA_CORRUPTION() warns each time.
 *
 * All these handles are open in the task context.  So with
 * CONFIG_DEBUG_RCU_TXN, each one warns too, except the first one.  That is
 * RCU_TXN_LOCAL_POOL - 1 more warnings.
 */
static void rcu_txn_test_list_rcu_skipped(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	static struct rcu_txn txns[RCU_TXN_LOCAL_POOL];
	struct rcu_txn_list_node *n9 = ln_new(test, 9);
	unsigned int every_time = 1;
	int i;

	/* CHECK_DATA_CORRUPTION() is then a BUG. */
	if (IS_ENABLED(CONFIG_BUG_ON_DATA_CORRUPTION))
		kunit_skip(test, "CONFIG_BUG_ON_DATA_CORRUPTION is on");
	if (IS_ENABLED(CONFIG_DEBUG_RCU_TXN))
		every_time += RCU_TXN_LOCAL_POOL - 1;
	list_build(test, &head, keys, ARRAY_SIZE(keys));
	kunit_warning_suppress(test) {
		for (i = 0; i < RCU_TXN_LOCAL_POOL; i++)
			rcu_txn_init_local(&txns[i]);
		rcu_txn_list_add_tail_rcu(n9, &head);
		for (i = RCU_TXN_LOCAL_POOL - 1; i >= 0; i--)
			rcu_txn_cancel(&txns[i]);
		EXPECT_ONE_WARNING_AND(test, every_time);
	}
	list_expect(test, &head, keys, ARRAY_SIZE(keys));
	/* A later delete of n9 must find it unlinked, and refuse. */
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n9, true));
}

/*
 * Run out of memory, then edit the list.  An add, an add_before and a
 * replace leave their new node unlinked.  An edit anchored on a node that
 * the transaction added after the failure is skipped without a warning.
 * commit() reports -ENOMEM.
 */
static void rcu_txn_test_list_oom(struct kunit *test)
{
	RCU_TXN_LIST_HEAD(head);
	static const int keys[] = { 1, 2, 3 };
	struct rcu_txn_list_node *e2, *n9, *n10, *n11, *n12;
	struct rcu_txn txn;

	list_build(test, &head, keys, ARRAY_SIZE(keys));
	e2 = list_find(&head, 2);
	n9 = ln_new(test, 9);
	n10 = ln_new(test, 10);
	n11 = ln_new(test, 11);
	n12 = ln_new(test, 12);
	rcu_txn_init(&txn, GFP_KERNEL);
	txn.state = RCU_TXN_OOM;
	kunit_warning_suppress(test) {
		rcu_txn_list_add_after_prepare(&txn, n9, e2);
		rcu_txn_list_add_before_prepare(&txn, n10, e2);
		rcu_txn_list_replace_prepare(&txn, e2, n11);
		rcu_txn_list_add_after_prepare(&txn, n12, n9);
		rcu_txn_list_del_prepare(&txn, n9);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_EQ(test, rcu_txn_commit(&txn), -ENOMEM);
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n9, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n10, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n11, true));
	KUNIT_EXPECT_TRUE(test, rcu_txn_list_unlinked(n12, true));
	list_expect(test, &head, keys, ARRAY_SIZE(keys));
}

/*
 * A stress test: a reader must never see an insert or a delete half
 * published.  One writer changes a key-sorted list while several readers walk
 * it forward and backward.  An insert or a delete re-points two edges, one
 * forward and one backward.  It is torn if a reader can see one edge changed
 * and not the other.
 *
 * The writer runs phases of three kinds: insert-only, delete-only and mixed.
 * What a reader checks depends on the kind of the phase.  The insert-only and
 * delete-only phases run on 100 keys, then on 8.  On 8 keys, a walk crosses
 * the links that the writer changes at almost every step.  So a reader meets
 * more operations in flight.  There is one fewer reader than there are CPUs
 * online, at least one and at most CONC_READERS.  This leaves a CPU for the
 * writer.
 *
 * The readers check two invariants.
 *
 * (1) Monotonicity, per direction.  The writer keeps the list sorted by key at
 * all times.  So a forward walk must see strictly increasing keys, and a
 * reverse walk strictly decreasing ones.  This also catches out-of-range keys
 * and runaway walks.
 *
 * Invariant (1) cannot catch a torn insert or delete.  Take an insert of Y
 * between P and X that has published only its forward edge.  A forward walk
 * sees P -> Y -> X, still strictly increasing.  A reverse walk sees X -> P,
 * still strictly decreasing.  Every torn state is sorted in each direction
 * separately.
 *
 * (2) Cross-direction agreement.  This is where a torn publish shows.  After
 * each step, the reader also loads the opposite link of the node it stepped
 * to.  It compares the key of the node it finds with the key of the node it
 * stepped from.  The second load is ordered after the first: it loads a slot
 * of the node that the first one returned.  The head counts as the smallest
 * key in a forward step, and as the largest key in a reverse step.
 *
 * Insert-only phase.  After a forward step from P to Q, the key of the prev
 * of Q is at least the key of P.  After a reverse step from X to P, the key
 * of the next of P is at most the key of X.  No node is deleted, so a reader
 * stands on nodes of the list only.  The prev of Q is P, or a node inserted
 * between P and Q.  The next of P is X, or a node inserted between P and X.
 *
 * These two checks catch a torn insert of Y between P and X:
 *
 *   - If the forward edge shows first, a reader steps forward from Y to X.
 *     The prev of X is still P, whose key is smaller than the key of Y.
 *     This is the order of list_add_rcu() on a plain list.
 *   - If the backward edge shows first, a reader steps back from Y to P.  The
 *     next of P is still X, whose key is larger than the key of Y.
 *
 * Delete-only phase.  The two comparisons are the other way round.  After a
 * forward step from P to Q, the key of the prev of Q is at most the key of P.
 * This holds for a deleted P or Q as well.  After a reverse step from X to P,
 * the key of the next of P is at least the key of X.
 *
 * The reason: the next of a node only moves to a larger key, and its prev to
 * a smaller key.  A deleted node keeps its two links, and a reader may stand
 * on it.  The delete gives its next the unlinked mark, but both links keep
 * their targets, and these no longer change.  A delete of E between A and B
 * makes B the next of A, and A the prev of B, in one commit.  No link changes
 * in another way.  So for each step:
 *
 *   - Forward from P to Q.  A delete made Q the next of P, or Q was the next
 *     of P when the phase began.  P was then the prev of Q: the delete set
 *     both links.  Since then, the prev of Q only moved to smaller keys.
 *   - Reverse from X to P.  A delete made P the prev of X, or P was the prev
 *     of X when the phase began.  X was then the next of P.  Since then, the
 *     next of P only moved to larger keys.
 *
 * These two checks catch a torn delete of Y between P and X:
 *
 *   - If the forward edge shows first, a reader steps forward from P to X.
 *     The prev of X is still Y, whose key is larger than the key of P.
 *   - If the backward edge shows first, a reader steps back from X to P.  The
 *     next of P is still Y, whose key is smaller than the key of X.
 *
 * Mixed phase.  Inserts, deletes and replaces run at random.  It is the only
 * phase with replaces, and with operations of different kinds interleaved.
 * None of the four checks holds, so the readers check invariant (1) only.  A
 * torn replace is not caught.  Nor is a torn insert or a torn delete of this
 * phase.
 *
 * What a run shows.  The four checks were tried against a writer that tears
 * on purpose.  It publishes the two links of an insert or a delete with two
 * stores.  Either store can come first, which makes four cases.  The check
 * meant for each case failed in every run, with one microsecond between the
 * two stores and with the two stores back to back.
 *
 * A walk never applies the checks of one phase to the operations of the
 * next.  Before the first operation of a phase, the writer publishes its
 * kind.  Then it waits until every reader has acknowledged the phase.  It
 * spins for this, or sleeps on one CPU.  A reader acknowledges at the top of
 * an iteration, so its walks of the previous phase are over.
 *
 * The readers also count the loads that found a proxy.  With more than one
 * CPU, the test requires that some did.  It does not show which step of a
 * commit a reader met.  list_proxy_phases and list_del_phases check what a
 * reader sees at each step of a delete.
 */

#define CONC_KEY_MAX		100		/* keys are 1..CONC_KEY_MAX */
#define CONC_READERS		4
#define CONC_STEP_LIMIT		(CONC_KEY_MAX + 8)	/* runaway-walk guard */
#define CONC_ROUNDS		20
#define CONC_SHORT_KEYS		8
#define CONC_SHORT_ROUNDS	40000
#define CONC_MIXED_OPS		20000

/* The kind of a phase: the low bits of struct conc::phase. */
enum conc_kind {
	CONC_MIXED,		/* invariant (1) only */
	CONC_INSERT,		/* inserts only */
	CONC_DELETE,		/* deletes only */
	CONC_NR_KINDS
};

#define CONC_KIND_BITS		2
#define CONC_KIND_MASK		((1UL << CONC_KIND_BITS) - 1)

enum { CONC_FORWARD, CONC_REVERSE };

struct cn {
	struct rcu_txn_list_node node;
	struct rcu_head rcu;
	int key;
};

struct conc {
	struct rcu_txn_list_head head;
	unsigned long phase;	/* count << CONC_KIND_BITS | kind */
	struct cn *live[CONC_KEY_MAX + 1];	/* the writer's: node per key */
};

struct conc_reader {
	struct conc *conc;
	struct task_struct *task;
	long walks;
	long proxies;		/* loads that found a proxy */
	long violations;	/* invariant (1) */
	/* Invariant (2), per kind of phase and per direction of the step. */
	long cross_checks[CONC_NR_KINDS][2];
	long cross_violations[CONC_NR_KINDS][2];
	/* The last phase seen.  No walk of an older phase is in flight. */
	unsigned long ack;
};

/* Return the key of @node.  The head counts as @head_key. */
static int conc_key(struct rcu_txn_list_head *head,
		    struct rcu_txn_list_node *node, int head_key)
{
	if (node == &head->node)
		return head_key;
	return container_of(node, struct cn, node)->key;
}

/*
 * Invariant (2), after a step from a node of key @from.  @other is the key
 * reached through the opposite link of the node stepped to.  In an
 * insert-only phase, a forward step requires @other >= @from, and a reverse
 * step @other <= @from.  In a delete-only phase, it is the other way round.
 */
static void conc_cross_check(struct conc_reader *r, enum conc_kind kind,
			     int dir, int from, int other)
{
	bool not_below = (kind == CONC_INSERT) == (dir == CONC_FORWARD);

	if (kind == CONC_MIXED)
		return;
	r->cross_checks[kind][dir]++;
	if (not_below ? other < from : other > from)
		r->cross_violations[kind][dir]++;
}

/*
 * Step forward or backward from @node, as rcu_txn_list_next_rcu() and
 * rcu_txn_list_prev_rcu() do.  Count the loads that find a proxy.
 */
static struct rcu_txn_list_node *conc_next(struct conc_reader *r,
					   struct rcu_txn_list_node *node)
{
	void *v = rcu_dereference(node->next);

	if (rcu_txn_is_proxy(v, RCU_TXN_LIST_TAG))
		r->proxies++;
	return __rcu_txn_list_next_resolve(&node->next, v);
}

static struct rcu_txn_list_node *conc_prev(struct conc_reader *r,
					   struct rcu_txn_list_node *node)
{
	void *v = rcu_dereference(node->prev);

	if (rcu_txn_is_proxy(v, RCU_TXN_LIST_TAG))
		r->proxies++;
	return rcu_txn_resolve(rcu_txn_slot(&node->prev), v, RCU_TXN_LIST_TAG);
}

static int conc_reader_fn(void *arg)
{
	struct conc_reader *r = arg;
	struct rcu_txn_list_head *head = &r->conc->head;

	while (!kthread_should_stop()) {
		/* Pairs with the writer's store-release of the phase. */
		unsigned long phase = smp_load_acquire(&r->conc->phase);
		enum conc_kind kind = phase & CONC_KIND_MASK;
		struct rcu_txn_list_node *p;
		int prev_key, steps;

		/* Pairs with the writer's load-acquire of the ack. */
		smp_store_release(&r->ack, phase);

		/* Forward: strictly increasing keys, bounded. */
		rcu_read_lock();
		prev_key = 0;
		steps = 0;
		for (p = conc_next(r, &head->node); p != &head->node;
		     p = conc_next(r, p)) {
			int key = container_of(p, struct cn, node)->key;

			if (key < 1 || key > CONC_KEY_MAX || key <= prev_key ||
			    ++steps > CONC_STEP_LIMIT) {
				r->violations++;
				break;
			}
			conc_cross_check(r, kind, CONC_FORWARD, prev_key,
					 conc_key(head, conc_prev(r, p), 0));
			prev_key = key;
		}
		rcu_read_unlock();

		/* Reverse: strictly decreasing keys, bounded. */
		rcu_read_lock();
		prev_key = CONC_KEY_MAX + 1;
		steps = 0;
		for (p = conc_prev(r, &head->node); p != &head->node;
		     p = conc_prev(r, p)) {
			int key = container_of(p, struct cn, node)->key;

			if (key < 1 || key > CONC_KEY_MAX || key >= prev_key ||
			    ++steps > CONC_STEP_LIMIT) {
				r->violations++;
				break;
			}
			conc_cross_check(r, kind, CONC_REVERSE, prev_key,
					 conc_key(head, conc_next(r, p),
						  CONC_KEY_MAX + 1));
			prev_key = key;
		}
		rcu_read_unlock();

		r->walks += 2;
		cond_resched();
	}
	return 0;
}

/* Insert @key, keeping the list sorted.  Returns false if it cannot. */
static bool conc_insert(struct conc *c, int key)
{
	struct rcu_txn_list_node *succ = &c->head.node;	/* default: last */
	struct cn *n = kmalloc(sizeof(*n), GFP_KERNEL);
	int i;

	if (!n)
		return false;
	n->key = key;
	for (i = key + 1; i <= CONC_KEY_MAX; i++) {
		if (c->live[i]) {
			succ = &c->live[i]->node;
			break;
		}
	}
	rcu_txn_list_add_before_rcu(&n->node, succ);
	c->live[key] = n;
	return true;
}

static void conc_del(struct conc *c, int key)
{
	struct cn *n = c->live[key];

	rcu_txn_list_del_rcu(&n->node);
	c->live[key] = NULL;
	kfree_rcu(n, rcu);
}

/* Replace the node of @key by a new one of the same key: order is kept. */
static bool conc_replace(struct conc *c, int key)
{
	struct cn *old = c->live[key];
	struct cn *n = kmalloc(sizeof(*n), GFP_KERNEL);

	if (!n)
		return false;
	n->key = key;
	rcu_txn_list_replace_rcu(&old->node, &n->node);
	c->live[key] = n;
	kfree_rcu(old, rcu);
	return true;
}

/*
 * Stop the readers.  A failed assertion in the writer ends the test and frees
 * the data the readers walk.  This runs as a KUnit action, so it stops them
 * before that.
 */
static void conc_stop_readers(void *arg)
{
	struct conc_reader *readers = arg;
	int i;

	for (i = 0; i < CONC_READERS; i++)
		if (readers[i].task)
			kthread_stop(readers[i].task);
}

/*
 * Start a phase of @kind.  Return once every reader has acknowledged it: see
 * the comment above.
 */
static void conc_start_phase(struct conc *c, struct conc_reader *readers,
			     enum conc_kind kind)
{
	unsigned long phase;
	int i;

	phase = ((c->phase >> CONC_KIND_BITS) + 1) << CONC_KIND_BITS | kind;
	/* Pairs with the readers' load-acquire of the phase. */
	smp_store_release(&c->phase, phase);
	for (i = 0; i < CONC_READERS; i++) {
		if (!readers[i].task)
			continue;
		/* Pairs with the reader's store-release of its ack. */
		while (smp_load_acquire(&readers[i].ack) != phase) {
			if (num_online_cpus() > 1)
				cpu_relax();
			else
				schedule_timeout_uninterruptible(1);
		}
	}
}

/* Put the keys in @order, at random. */
static void conc_shuffle(int *order, int keys, u32 *rng)
{
	int i, other;

	for (i = 0; i < keys; i++)
		order[i] = i + 1;
	for (i = keys - 1; i > 0; i--) {
		*rng ^= *rng << 13; *rng ^= *rng >> 17; *rng ^= *rng << 5;
		other = *rng % (i + 1);
		swap(order[i], order[other]);
	}
}

/*
 * Let the readers walk in the middle of a phase.  On one CPU they only run in
 * this phase if the writer sleeps in it.
 */
static void conc_let_readers_run(int i, int keys)
{
	if (i == keys / 2 && num_online_cpus() == 1)
		schedule_timeout_uninterruptible(1);
	else
		cond_resched();
}

/*
 * Run @rounds rounds on keys 1..@keys.  Each round has an insert-only phase,
 * then a delete-only phase.  The first one fills the list one key at a time.
 * The second one empties it.  Both run in a random order of the keys.  The
 * readers cross-check against these concurrent operations.  Return false if
 * an insert cannot allocate.
 */
static bool conc_rounds(struct conc *c, struct conc_reader *readers, int keys,
			int rounds, u32 *rng)
{
	int order[CONC_KEY_MAX];
	int i, round;

	for (round = 0; round < rounds; round++) {
		conc_shuffle(order, keys, rng);
		conc_start_phase(c, readers, CONC_INSERT);
		for (i = 0; i < keys; i++) {
			if (!conc_insert(c, order[i]))
				return false;
			conc_let_readers_run(i, keys);
		}

		conc_shuffle(order, keys, rng);
		conc_start_phase(c, readers, CONC_DELETE);
		for (i = 0; i < keys; i++) {
			conc_del(c, order[i]);
			conc_let_readers_run(i, keys);
		}
	}
	return true;
}

static void rcu_txn_test_list_concurrent(struct kunit *test)
{
	static const char * const kind_name[] = {
		[CONC_INSERT] = "insert-only",
		[CONC_DELETE] = "delete-only",
	};
	struct conc_reader *readers;
	long walks = 0, proxies = 0, violations = 0;
	long cross_checks[CONC_NR_KINDS][2] = { };
	long cross_violations[CONC_NR_KINDS][2] = { };
	unsigned long steals = __rcu_txn_local_steals();
	u32 rng = 2463534242u;
	bool ok = true;
	struct conc *c;
	int i, key, kind, dir, nr_readers;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	readers = kunit_kcalloc(test, CONC_READERS, sizeof(*readers),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_NOT_NULL(test, readers);
	rcu_txn_list_init(&c->head);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, conc_stop_readers,
							readers), 0);

	nr_readers = clamp_t(int, num_online_cpus() - 1, 1, CONC_READERS);
	for (i = 0; i < nr_readers; i++) {
		readers[i].conc = c;
		readers[i].task = kthread_run(conc_reader_fn, &readers[i],
					      "rcu_txn_reader/%d", i);
		if (IS_ERR(readers[i].task)) {
			readers[i].task = NULL;
			ok = false;
		}
	}

	/*
	 * A pass on 100 keys, then a pass on 8 keys.  On 8 keys, a walk crosses
	 * the links that the writer changes at almost every step.  So a reader
	 * meets more edits in flight.
	 */
	if (ok)
		ok = conc_rounds(c, readers, CONC_KEY_MAX, CONC_ROUNDS, &rng);
	if (ok)
		ok = conc_rounds(c, readers, CONC_SHORT_KEYS, CONC_SHORT_ROUNDS,
				 &rng);

	/* Then inserts, deletes and replaces, at random. */
	conc_start_phase(c, readers, CONC_MIXED);
	for (i = 0; ok && i < CONC_MIXED_OPS; i++) {
		rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
		key = 1 + rng % CONC_KEY_MAX;

		if (!c->live[key])
			ok = conc_insert(c, key);
		else if (!(rng & 0x300))
			ok = conc_replace(c, key);
		else
			conc_del(c, key);
		cond_resched();
	}

	kunit_release_action(test, conc_stop_readers, readers);
	for (i = 0; i < CONC_READERS; i++) {
		walks += readers[i].walks;
		proxies += readers[i].proxies;
		violations += readers[i].violations;
		for (kind = CONC_INSERT; kind <= CONC_DELETE; kind++) {
			for (dir = 0; dir < 2; dir++) {
				cross_checks[kind][dir] +=
					readers[i].cross_checks[kind][dir];
				cross_violations[kind][dir] +=
					readers[i].cross_violations[kind][dir];
			}
		}
	}
	/*
	 * The readers are stopped, and nothing walks the list again.  So free
	 * the leftover nodes without unlinking them and without a grace period.
	 */
	for (key = 1; key <= CONC_KEY_MAX; key++) {
		kfree(c->live[key]);
		c->live[key] = NULL;
	}

	/*
	 * The writer may run more operations within a grace period than its
	 * pool holds.  It then steals: it waits only for the resolve sections
	 * in flight, and reuses descriptors before their grace period ends.
	 * The readers may then resolve proxies in reused descriptors.  The test
	 * prints the number of steals on all CPUs.  It does not require one.
	 */
	kunit_info(test, "%ld walks, %ld loads through a proxy, %lu steals\n",
		   walks, proxies, __rcu_txn_local_steals() - steals);
	KUNIT_EXPECT_TRUE(test, ok);
	KUNIT_EXPECT_GT(test, walks, 0);
	/*
	 * Some reader met a commit in flight.  On one CPU, none can.  A local
	 * transaction keeps preemption disabled until its commit returns.
	 */
	if (num_online_cpus() > 1)
		KUNIT_EXPECT_GT(test, proxies, 0);
	/* Forward and reverse walks stayed sorted. */
	KUNIT_EXPECT_EQ(test, violations, 0);
	/*
	 * No cross-check failed.  The cross-checks cover the inserts of the
	 * insert-only phases and the deletes of the delete-only phases, in
	 * both orders of their two edges.  "What a run shows" above says how
	 * reliably each check caught a writer that tears on purpose.
	 */
	for (kind = CONC_INSERT; kind <= CONC_DELETE; kind++) {
		kunit_info(test,
			   "%s: %ld forward and %ld reverse cross-direction checks, %ld and %ld violations\n",
			   kind_name[kind], cross_checks[kind][CONC_FORWARD],
			   cross_checks[kind][CONC_REVERSE],
			   cross_violations[kind][CONC_FORWARD],
			   cross_violations[kind][CONC_REVERSE]);
		for (dir = 0; dir < 2; dir++) {
			KUNIT_EXPECT_GT(test, cross_checks[kind][dir], 0);
			KUNIT_EXPECT_EQ(test, cross_violations[kind][dir], 0);
		}
	}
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

/* Sleep until kthread_stop(), once a test's kthread is done. */
static void park_until_stopped(void)
{
	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);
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

	park_until_stopped();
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

struct local_conc;

struct reuse_reader {
	struct reuse *reuse;
	struct local_conc *conc;	/* rcu_txn_test_local_concurrent()'s */
	struct task_struct *task;
	long reads;
	long proxies;		/* loads that found a proxy */
	long violations;
};

/* Resolve slot @i of @ru as a reader does, and check the target. */
static void reuse_read(struct reuse_reader *r, struct reuse *ru, int i,
		       unsigned long *last)
{
	unsigned long n;
	void *v, *t;

	rcu_read_lock();
	v = rcu_dereference(ru->slot[i]);
	if (rcu_txn_is_proxy(v, TAG))
		r->proxies++;
	t = rcu_txn_resolve(&ru->slot[i], v, TAG);
	rcu_read_unlock();

	n = ((unsigned long)t >> 8) - 1;	/* T(n) */
	if (t == REUSE_POISON || (n & 1) != i || n / 2 < *last)
		r->violations++;
	else
		*last = n / 2;
	r->reads++;
}

static int reuse_reader_fn(void *arg)
{
	struct reuse_reader *r = arg;
	unsigned long last[2] = { 0, 0 };
	int i;

	while (!kthread_should_stop()) {
		for (i = 0; i < 2; i++)
			reuse_read(r, r->reuse, i, &last[i]);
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
	unsigned int count;
	void __rcu *s[2];

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	steals = __rcu_txn_local_steals();
	for (k = 1; k <= 8 * RCU_TXN_LOCAL_POOL; k++)
		local_commit(s, k);
	steals = __rcu_txn_local_steals() - steals;
	count = __rcu_txn_local_count();
	migrate_enable();

	kunit_info(test, "%lu steals\n", steals);
	KUNIT_EXPECT_GT(test, steals, 0);
	/* Every descriptor is back, in one place. */
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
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

	park_until_stopped();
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
	unsigned int count[2];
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
	count[0] = __rcu_txn_local_count();
	raw_spin_unlock_irqrestore(&raw_lock, flags);
	expect_no_report(test, tainted, locks);

	hlist_bl_lock(&bucket);
	for (i = 0; i < 4 * RCU_TXN_LOCAL_POOL; i++)
		local_commit(s, ++k);
	count[1] = __rcu_txn_local_count();
	hlist_bl_unlock(&bucket);
	expect_no_report(test, tainted, locks);

	KUNIT_EXPECT_GT(test, __rcu_txn_local_steals() - steals, 0);
	/* Every descriptor is back, in one place, after each burst. */
	KUNIT_EXPECT_EQ(test, count[0], RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_EQ(test, count[1], RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, k));
}

/*
 * Concurrent steals
 * -----------------
 *
 * The steals of several writers overlap.  Each one must wait for the one
 * resolve section of a reader R.  Each proxy must then resolve to the round 1
 * target of its writer.
 *
 * It runs as rcu_txn_test_local_steal_waits(), but with a writer W bound to
 * every CPU but one.  R runs on the remaining CPU.  The diagram below is the
 * one of that test, with two changes:
 *
 * - The column W shows one writer.  All the writers run it at the same time,
 *   each on its own pool and its own slots.
 * - R loads s[0] of every writer, then resolves every proxy, within one
 *   section.
 *
 *   W (each writer)                               R
 *   rcu_txn_init_local()
 *   __rcu_txn_record_install()
 *     s[0] = the proxy of round 1
 *                                                 __rcu_txn_resolve_enter()
 *                                                 load s[0] of each W: a proxy
 *   __rcu_txn_group_commit()
 *   __rcu_txn_record_settle()
 *   __rcu_txn_local_retire()
 *   local_commit(), 2 * RCU_TXN_LOCAL_POOL times
 *     rcu_txn_local_steal()
 *       __rcu_txn_synchronize_resolve()
 *         spins
 *                                                 __rcu_txn_proxy_resolve()
 *                                                   of each proxy
 *                                                 __rcu_txn_resolve_exit()
 *         returns
 */
struct stealer {
	struct steal_all *all;
	struct task_struct *task;
	void __rcu *s[2];
	void *proxy;		/* round 1's, in s[0] */
	void *loaded;		/* what the reader loaded from s[0] */
	void *resolved;		/* and resolved it to */
	unsigned int count;	/* of its pool, once done */
	int drained;
	int installed;		/* round 1's proxies are */
	int done;
};

struct steal_all {
	struct stealer *w;
	int nr;
	int go;			/* every pool is drained */
	int holding;		/* the reader holds every proxy */
};

static int stealer_fn(void *arg)
{
	struct stealer *w = arg;
	struct rcu_txn txn;
	unsigned long k;
	int i;

	/*
	 * Drain before any writer disables preemption.  local_drain() waits
	 * for grace periods in rcu_barrier(), and those wait for every CPU.
	 */
	local_drain();
	/* Pairs with the test's load-acquire. */
	smp_store_release(&w->drained, 1);
	/* Pairs with the test's store-release. */
	while (!smp_load_acquire(&w->all->go))
		cond_resched();

	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &w->s[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &w->s[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);
	w->proxy = rcu_access_pointer(w->s[0]);
	/* Pairs with the load-acquire of steal_all_park_fn(). */
	smp_store_release(&w->installed, 1);
	/* Pairs with the store-release of steal_all_park_fn(). */
	while (!smp_load_acquire(&w->all->holding))
		cpu_relax();
	__rcu_txn_group_commit(&txn.desc->group);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_local_retire(txn.desc);
	__rcu_txn_done(&txn);

	for (k = 2; k < 2 + 2 * RCU_TXN_LOCAL_POOL; k++)
		local_commit(w->s, k);
	w->count = __rcu_txn_local_count();
	/* Pairs with the test's load-acquire. */
	smp_store_release(&w->done, 1);
	park_until_stopped();
	return 0;
}

static int steal_all_park_fn(void *arg)
{
	struct steal_all *all = arg;
	unsigned long flags;
	int idx;
	u64 start;
	int i;

	for (i = 0; i < all->nr; i++) {
		/* Pairs with the store-release of stealer_fn(). */
		while (!smp_load_acquire(&all->w[i].installed))
			cpu_relax();
	}

	local_irq_save(flags);
	idx = __rcu_txn_resolve_enter();
	for (i = 0; i < all->nr; i++) {
		void __rcu *v;

		/* A load-acquire, as in __rcu_txn_resolve_slow(). */
		v = smp_load_acquire(&all->w[i].s[0]);
		all->w[i].loaded = unrcu_pointer(v);
	}
	/* Pairs with the load-acquire of stealer_fn(). */
	smp_store_release(&all->holding, 1);
	start = local_clock();
	while (local_clock() - start < PARK_HOLD_NS)
		cpu_relax();
	for (i = 0; i < all->nr; i++) {
		void *v = all->w[i].loaded;

		if (rcu_txn_is_proxy(v, TAG))
			v = __rcu_txn_proxy_resolve(__rcu_txn_untag(v, TAG));
		all->w[i].resolved = v;
	}
	__rcu_txn_resolve_exit(idx);
	local_irq_restore(flags);

	park_until_stopped();
	return 0;
}

static void rcu_txn_test_local_steal_waits_all(struct kunit *test)
{
	struct steal_all all = { };
	struct task_struct *parker;
	unsigned int cpu, park_cpu;
	unsigned long steals;
	int i;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs online");
	all.w = kunit_kcalloc(test, nr_cpu_ids, sizeof(*all.w), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, all.w);

	park_cpu = cpumask_first(cpu_online_mask);
	parker = kthread_create(steal_all_park_fn, &all, "rcu_txn_park");
	KUNIT_ASSERT_FALSE(test, IS_ERR(parker));
	kthread_bind(parker, park_cpu);
	for_each_online_cpu(cpu) {
		struct stealer *w;

		if (cpu == park_cpu)
			continue;
		w = &all.w[all.nr];
		w->all = &all;
		RCU_INIT_POINTER(w->s[0], REUSE_V(0, 0));
		RCU_INIT_POINTER(w->s[1], REUSE_V(1, 0));
		w->task = kthread_create(stealer_fn, w, "rcu_txn_steal/%u", cpu);
		if (IS_ERR(w->task))
			break;
		kthread_bind(w->task, cpu);
		all.nr++;
	}

	steals = __rcu_txn_local_steals();
	for (i = 0; i < all.nr; i++)
		wake_up_process(all.w[i].task);
	for (i = 0; i < all.nr; i++) {
		/* Pairs with the store-release of stealer_fn(). */
		while (!smp_load_acquire(&all.w[i].drained))
			schedule_timeout_uninterruptible(1);
	}
	/* Pairs with the load-acquire of stealer_fn(). */
	smp_store_release(&all.go, 1);
	wake_up_process(parker);
	for (i = 0; i < all.nr; i++) {
		/* Pairs with the store-release of stealer_fn(). */
		while (!smp_load_acquire(&all.w[i].done))
			schedule_timeout_uninterruptible(1);
	}
	kthread_stop(parker);
	for (i = 0; i < all.nr; i++)
		kthread_stop(all.w[i].task);
	steals = __rcu_txn_local_steals() - steals;

	kunit_info(test, "%d writers, %lu steals\n", all.nr, steals);
	KUNIT_EXPECT_GT(test, all.nr, 0);
	/* The grace periods wait for the section too: each writer stole. */
	KUNIT_EXPECT_GE(test, steals, all.nr);
	for (i = 0; i < all.nr; i++) {
		struct stealer *w = &all.w[i];

		KUNIT_EXPECT_PTR_EQ(test, w->loaded, w->proxy);
		/* Round 1's new target, not a later round's. */
		KUNIT_EXPECT_PTR_EQ_MSG(test, w->resolved, REUSE_V(0, 1),
					"writer %d", i);
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(w->s[0]),
				    REUSE_V(0, 1 + 2 * RCU_TXN_LOCAL_POOL));
		KUNIT_EXPECT_EQ(test, w->count, RCU_TXN_LOCAL_POOL);
	}
}

/*
 * Bursts on every CPU at once, against concurrent readers.  This is
 * rcu_txn_test_local_reuse() with a writer bound to each CPU, up to
 * LOCAL_CONC_WRITERS.  Steals run concurrently, their waits included.
 * Meanwhile, the readers resolve the proxies of every writer.
 */
#define LOCAL_CONC_WRITERS	8

struct local_writer {
	struct reuse *ru;
	struct task_struct *task;
	unsigned int count;	/* of its pool, once done */
	int done;
};

struct local_conc {
	struct local_writer w[LOCAL_CONC_WRITERS];
	int nr;
};

static int local_writer_fn(void *arg)
{
	struct local_writer *w = arg;
	unsigned long k;

	for (k = 1; k <= REUSE_ROUNDS; k++) {
		local_round(w->ru, k);
		if (!(k & 255))
			cond_resched();
	}
	w->count = __rcu_txn_local_count();
	/* Pairs with the test's load-acquire. */
	smp_store_release(&w->done, 1);
	park_until_stopped();
	return 0;
}

/*
 * Each reader reads the slots of every writer.  A writer keeps preemption
 * disabled for a whole round.  So a reader runs on a writer's CPU only
 * between two rounds of that writer, when it has no proxy installed.  If it
 * read only that writer's slots, it would never see a proxy.
 */
static int local_conc_reader_fn(void *arg)
{
	unsigned long last[LOCAL_CONC_WRITERS][2] = { };
	struct reuse_reader *r = arg;
	struct local_conc *c = r->conc;
	int i, j;

	while (!kthread_should_stop()) {
		for (j = 0; j < c->nr; j++)
			for (i = 0; i < 2; i++)
				reuse_read(r, c->w[j].ru, i, &last[j][i]);
		if (!(r->reads & 1023))
			cond_resched();
	}
	return 0;
}

static void rcu_txn_test_local_concurrent(struct kunit *test)
{
	long reads = 0, proxies = 0, violations = 0;
	struct reuse_reader *readers;
	struct local_conc *c;
	unsigned long steals;
	unsigned int cpu;
	int i;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs online");
	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	readers = kunit_kcalloc(test, REUSE_READERS, sizeof(*readers),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_NOT_NULL(test, readers);

	for_each_online_cpu(cpu) {
		struct local_writer *w = &c->w[c->nr];

		if (c->nr == LOCAL_CONC_WRITERS)
			break;
		/* kmalloc() aligns the records as a descriptor's. */
		w->ru = kunit_kzalloc(test, sizeof(*w->ru), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, w->ru);
		RCU_INIT_POINTER(w->ru->slot[0], REUSE_V(0, 0));
		RCU_INIT_POINTER(w->ru->slot[1], REUSE_V(1, 0));
		w->task = kthread_create(local_writer_fn, w,
					 "rcu_txn_writer/%u", cpu);
		if (IS_ERR(w->task))
			break;
		kthread_bind(w->task, cpu);
		c->nr++;
	}
	KUNIT_ASSERT_GT(test, c->nr, 1);

	for (i = 0; i < REUSE_READERS; i++) {
		readers[i].conc = c;
		readers[i].task = kthread_run(local_conc_reader_fn, &readers[i],
					      "rcu_txn_reuse/%d", i);
		if (IS_ERR(readers[i].task))
			readers[i].task = NULL;
	}
	steals = __rcu_txn_local_steals();
	for (i = 0; i < c->nr; i++)
		wake_up_process(c->w[i].task);
	for (i = 0; i < c->nr; i++) {
		/* Pairs with the store-release of local_writer_fn(). */
		while (!smp_load_acquire(&c->w[i].done))
			schedule_timeout_uninterruptible(1);
	}
	steals = __rcu_txn_local_steals() - steals;

	for (i = 0; i < REUSE_READERS; i++) {
		if (readers[i].task)
			kthread_stop(readers[i].task);
		reads += readers[i].reads;
		proxies += readers[i].proxies;
		violations += readers[i].violations;
	}
	for (i = 0; i < c->nr; i++)
		kthread_stop(c->w[i].task);

	kunit_info(test, "%d writers, %ld reads, %ld through a proxy, %lu steals\n",
		   c->nr, reads, proxies, steals);
	for (i = 0; i < c->nr; i++) {
		struct reuse *ru = c->w[i].ru;

		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(ru->slot[0]),
				    REUSE_V(0, REUSE_ROUNDS));
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(ru->slot[1]),
				    REUSE_V(1, REUSE_ROUNDS));
		KUNIT_EXPECT_EQ(test, c->w[i].count, RCU_TXN_LOCAL_POOL);
	}
	KUNIT_EXPECT_GT(test, proxies, 0);
	KUNIT_EXPECT_GE(test, steals, c->nr);
	KUNIT_EXPECT_EQ(test, violations, 0);
}

/*
 * Nested contexts
 * ---------------
 *
 * A pool stays whole however its contexts interleave: a held descriptor is in
 * no list.  A task holds a local handle, so its descriptor is out of the
 * pool.  An hrtimer then fires in hardirq context on the same CPU.  It
 * commits twice what the pool holds, so it steals the rest of the pool back.
 * The task's commit then completes.
 */
struct local_irq {
	struct hrtimer timer;
	void __rcu *u[2];
	int cpu;		/* where the hrtimer ran */
	bool in_hardirq;
	int fired;
};

static enum hrtimer_restart local_irq_fn(struct hrtimer *timer)
{
	struct local_irq *li = container_of(timer, struct local_irq, timer);
	unsigned long k;

	li->cpu = smp_processor_id();
	li->in_hardirq = in_hardirq();
	for (k = 1; k <= 2 * RCU_TXN_LOCAL_POOL; k++)
		local_commit(li->u, k);
	/* Pairs with the load-acquires of rcu_txn_test_local_irq(). */
	smp_store_release(&li->fired, 1);
	return HRTIMER_NORESTART;
}

static void rcu_txn_test_local_irq(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	struct local_irq li = { };
	unsigned long steals;
	struct rcu_txn txn;
	unsigned int count;
	void __rcu *s[2];
	int cpu, err, fired;
	u64 start;

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));
	RCU_INIT_POINTER(li.u[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(li.u[1], REUSE_V(1, 0));
	/* _HARD: in hardirq context, PREEMPT_RT included. */
	hrtimer_setup_on_stack(&li.timer, local_irq_fn, CLOCK_MONOTONIC,
			       HRTIMER_MODE_REL_PINNED_HARD);

	migrate_disable();
	steals = __rcu_txn_local_steals();
	cpu = smp_processor_id();
	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &s[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &s[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	hrtimer_start(&li.timer, ns_to_ktime(100 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	start = local_clock();
	/* Pairs with the store-release of local_irq_fn(). */
	while (!smp_load_acquire(&li.fired) &&
	       local_clock() - start < NSEC_PER_SEC)
		cpu_relax();
	err = rcu_txn_commit(&txn);
	/* Pairs with the store-release of local_irq_fn(). */
	fired = smp_load_acquire(&li.fired);
	hrtimer_cancel(&li.timer);
	steals = __rcu_txn_local_steals() - steals;
	count = __rcu_txn_local_count();
	migrate_enable();
	destroy_hrtimer_on_stack(&li.timer);

	KUNIT_ASSERT_EQ_MSG(test, fired, 1, "the hrtimer did not fire");
	KUNIT_EXPECT_EQ(test, li.cpu, cpu);
	KUNIT_EXPECT_TRUE(test, li.in_hardirq);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_GT(test, steals, 0);
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, 1));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, 1));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(li.u[0]),
			    REUSE_V(0, 2 * RCU_TXN_LOCAL_POOL));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(li.u[1]),
			    REUSE_V(1, 2 * RCU_TXN_LOCAL_POOL));
	expect_no_report(test, tainted, locks);
}

/*
 * A hardirq may commit at any point of a commit of the task.  It must not get
 * the descriptor of the task before the task has settled its slots.  That
 * descriptor is in no list until __rcu_txn_local_retire().  A commit that
 * gave its descriptor back before the settle would fail this test and
 * rcu_txn_test_local_window_retire(), and no other.  The hardirq would reuse
 * the descriptor.  The task would then settle the slots of the hardirq, not
 * its own.
 *
 * This is the only test in which a hardirq commits at an arbitrary point of
 * a commit of the task.  The other tests run their hardirq at one fixed
 * point:
 *
 * - rcu_txn_test_local_irq(): before the commit of the task;
 * - rcu_txn_test_local_nest(): between the install and the flip;
 * - rcu_txn_test_local_window_retire(): before call_rcu_hurry(), in the
 *   commit;
 * - rcu_txn_test_local_window_take(): before call_rcu_hurry(), in
 *   rcu_txn_init_local().
 *
 * A task commits in a burst.  Meanwhile, a kthread on another CPU sends it
 * IPIs back to back.  Each IPI commits a transaction of its own, in hardirq
 * context.  The IPI takes a descriptor, and steals when the pool has none
 * free.  The pool must be whole at the end, and each slot at its last round.
 * The burst lasts at least IPI_ROUNDS commits.  It then goes on until
 * IPI_RUNS IPIs ran, or for IPI_TIMEOUT_NS at most.  The test fails if the
 * IPIs did not all run.
 *
 * Many IPIs land where the task enables interrupts again, in
 * rcu_txn_init_local() and in __rcu_txn_local_retire().  An IPI that arrives
 * while interrupts are disabled waits until then.  In testing, about one IPI
 * in three landed between the settle and the end of __rcu_txn_local_retire().
 *
 * The test seldom reaches the window between rcu_txn_local_queue() and
 * rcu_txn_local_call_rcu().  A pool queues a batch a few tens of times per
 * run, and an IPI must arrive at that time.  The two window tests below reach
 * it each time.
 *
 * The storm uses IPIs, not hrtimers.  When KUnit runs at boot, high
 * resolution timers may not be active yet.  An hrtimer storm would then fire
 * only once per tick.
 */
#define IPI_ROUNDS		20000
#define IPI_RUNS		50000
#define IPI_TIMEOUT_NS		(5 * NSEC_PER_SEC)

struct local_ipi {
	call_single_data_t csd;
	struct task_struct *task;
	void __rcu *u[2];
	unsigned long k;	/* rounds the IPIs committed */
	unsigned long sent;
	unsigned long runs;
	unsigned long waits;	/* waits the task completed */
	bool paced;		/* send one IPI per completed wait */
	int target;		/* the task's CPU */
	int cpu;		/* where the IPIs ran, -1 if elsewhere */
	bool in_hardirq;
	int stop;
};

static void local_ipi_fn(void *arg)
{
	struct local_ipi *li = arg;

	if (smp_processor_id() != li->target)
		li->cpu = -1;
	if (!in_hardirq())
		li->in_hardirq = false;
	local_commit(li->u, ++li->k);
	/* Pairs with the load-acquire of local_ipi_sender_fn(). */
	smp_store_release(&li->runs, li->runs + 1);
}

static int local_ipi_sender_fn(void *arg)
{
	struct local_ipi *li = arg;
	unsigned long waits = 0;

	while (!READ_ONCE(li->stop)) {
		/*
		 * Paced: send the next IPI only after the task completed one
		 * more wait.  The IPIs then cannot starve the task.
		 */
		if (li->paced) {
			if (READ_ONCE(li->waits) == waits) {
				cpu_relax();
				continue;
			}
			waits = READ_ONCE(li->waits);
		}
		/* -EBUSY while the previous one is in flight. */
		if (!smp_call_function_single_async(li->target, &li->csd))
			li->sent++;
		cpu_relax();
	}
	/* Pairs with the store-release of local_ipi_fn(). */
	while (smp_load_acquire(&li->runs) != li->sent)
		cpu_relax();
	park_until_stopped();
	return 0;
}

static void rcu_txn_test_local_irq_storm(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	struct local_ipi li = { .in_hardirq = true };
	unsigned long k = 0, steals;
	unsigned int cpu, count;
	void __rcu *s[2];
	u64 start;

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));
	RCU_INIT_POINTER(li.u[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(li.u[1], REUSE_V(1, 0));
	INIT_CSD(&li.csd, local_ipi_fn, &li);

	/* The task commits on its CPU, the kthread sends from another. */
	migrate_disable();
	li.target = smp_processor_id();
	li.cpu = li.target;
	cpu = cpumask_any_but(cpu_online_mask, li.target);
	if (cpu >= nr_cpu_ids) {
		migrate_enable();
		kunit_skip(test, "needs two CPUs online");
	}
	li.task = kthread_create(local_ipi_sender_fn, &li, "rcu_txn_ipi");
	if (IS_ERR(li.task)) {
		migrate_enable();
		KUNIT_FAIL(test, "cannot create the kthread");
		return;
	}
	kthread_bind(li.task, cpu);

	steals = __rcu_txn_local_steals();
	wake_up_process(li.task);
	start = local_clock();
	while (k < IPI_ROUNDS ||
	       (READ_ONCE(li.runs) < IPI_RUNS &&
		local_clock() - start < IPI_TIMEOUT_NS))
		local_commit(s, ++k);
	WRITE_ONCE(li.stop, 1);
	kthread_stop(li.task);		/* once the last IPI ran */
	steals = __rcu_txn_local_steals() - steals;
	count = __rcu_txn_local_count();
	migrate_enable();

	kunit_info(test, "%lu commits, %lu IPIs, %lu steals\n", k, li.runs,
		   steals);
	KUNIT_EXPECT_GE(test, li.runs, IPI_RUNS);
	KUNIT_EXPECT_NE(test, li.cpu, -1);
	KUNIT_EXPECT_TRUE(test, li.in_hardirq);
	KUNIT_EXPECT_GT(test, steals, 0);
	/* Every descriptor is back, in one place. */
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(li.u[0]), REUSE_V(0, li.k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(li.u[1]), REUSE_V(1, li.k));
	expect_no_report(test, tainted, locks);
}

/*
 * The window of a queued batch
 * ----------------------------
 *
 * A pool marks a batch queued with interrupts disabled.  It calls
 * call_rcu_hurry() on that batch after it restored the interrupt state: see
 * rcu_txn_local_call_rcu().  The tests below run a hardirq between these two
 * steps, each time.  The hardirq commits local transactions of its own.  It
 * must queue one batch, and not the batch of the task again.  After each
 * round, the pool holds RCU_TXN_LOCAL_POOL descriptors again.
 *
 * Each test has two rounds:
 *
 * - Steal.  The hardirq commits until its pool steals.  The steal takes back
 *   the descriptors of the batch that the task marked queued.  The hardirq
 *   then commits once per free descriptor, so it uses each of them again.  It
 *   must not steal a second time.  The task then calls call_rcu_hurry() on an
 *   empty batch.
 * - Retire.  The hardirq commits twice.  Its first descriptor goes in the
 *   other batch.  Its second one stays settled, because both batches are
 *   queued.  So the hardirq queues one batch, and it is not the batch of the
 *   task.
 *
 * The retire round comes last, because it needs both batches.  It fails if
 * the steal round left the emptied batch queued for ever.
 *
 * __rcu_txn_local_set_window_hook() makes the pool call local_window_hook()
 * in the window.  The hook starts an hrtimer, and spins until it has fired.
 * The hook also runs when the hardirq queues a batch.  It counts these calls.
 * Each round expects one.  A hardirq that queued the batch of the task again
 * would count two.
 */
struct local_window {
	struct hrtimer timer;
	struct task_struct *task;
	int cpu;		/* the task's CPU */
	void __rcu *u[2];	/* the slots of the hardirq */
	unsigned long k;	/* rounds the hardirq committed */
	bool steal;		/* the hardirq commits until it steals */
	bool armed;		/* the next call of the hook starts it */
	unsigned int entered;	/* times the hook started the hardirq */
	unsigned int nested;	/* batches the hardirq queued */
	unsigned long steals;	/* steals of the hardirq */
	bool irqs_off;		/* in the hook */
	bool in_hardirq;
	int fired;
};

static enum hrtimer_restart local_window_irq_fn(struct hrtimer *timer)
{
	struct local_window *w =
			container_of(timer, struct local_window, timer);
	unsigned long steals = __rcu_txn_local_steals();
	unsigned int i, more;

	w->in_hardirq = in_hardirq();
	if (w->steal) {
		for (i = 0; i <= RCU_TXN_LOCAL_POOL &&
		     __rcu_txn_local_steals() == steals; i++)
			local_commit(w->u, ++w->k);
		/* The last commit left its descriptor settled. */
		more = __rcu_txn_local_count() - 1;
		for (i = 0; i < more; i++)
			local_commit(w->u, ++w->k);
	} else {
		local_commit(w->u, ++w->k);
		local_commit(w->u, ++w->k);
	}
	w->steals = __rcu_txn_local_steals() - steals;
	/* Pairs with the load-acquire of local_window_hook(). */
	smp_store_release(&w->fired, 1);
	return HRTIMER_NORESTART;
}

/* A pool calls this before call_rcu_hurry(), with preemption disabled. */
static void local_window_hook(void *arg)
{
	struct local_window *w = arg;
	u64 start;

	if (current != w->task || smp_processor_id() != w->cpu)
		return;
	if (!w->armed) {
		/* The hardirq queued a batch of its own. */
		if (in_hardirq())
			w->nested++;
		return;
	}
	w->armed = false;
	w->entered++;
	w->irqs_off = irqs_disabled();
	hrtimer_start(&w->timer, ns_to_ktime(100 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	start = local_clock();
	/* Pairs with the store-release of local_window_irq_fn(). */
	while (!smp_load_acquire(&w->fired) &&
	       local_clock() - start < NSEC_PER_SEC)
		cpu_relax();
}

/* Set the hook.  The caller keeps to its CPU until local_window_exit(). */
static void local_window_init(struct local_window *w)
{
	RCU_INIT_POINTER(w->u[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(w->u[1], REUSE_V(1, 0));
	/* _HARD: in hardirq context, PREEMPT_RT included. */
	hrtimer_setup_on_stack(&w->timer, local_window_irq_fn, CLOCK_MONOTONIC,
			       HRTIMER_MODE_REL_PINNED_HARD);
	w->task = current;
	w->cpu = smp_processor_id();
	__rcu_txn_local_set_window_hook(local_window_hook, w);
}

static void local_window_exit(struct local_window *w)
{
	__rcu_txn_local_set_window_hook(NULL, NULL);
	hrtimer_cancel(&w->timer);
	destroy_hrtimer_on_stack(&w->timer);
}

/* Start a round: the next batch that the task queues starts the hardirq. */
static void local_window_arm(struct local_window *w, bool steal)
{
	w->steal = steal;
	w->entered = 0;
	w->nested = 0;
	w->steals = 0;
	w->in_hardirq = false;
	WRITE_ONCE(w->fired, 0);
	w->armed = true;
}

/* Check a round, once the task is past the window. */
static void local_window_check(struct kunit *test, struct local_window *w)
{
	/* Pairs with the store-release of local_window_irq_fn(). */
	int fired = smp_load_acquire(&w->fired);

	w->armed = false;
	KUNIT_EXPECT_EQ_MSG(test, w->entered, 1, "the task queued no batch");
	KUNIT_EXPECT_EQ_MSG(test, fired, 1, "the hrtimer did not fire");
	KUNIT_EXPECT_TRUE(test, w->in_hardirq);
	KUNIT_EXPECT_FALSE(test, w->irqs_off);
	KUNIT_EXPECT_EQ(test, w->steals, w->steal ? 1 : 0);
	KUNIT_EXPECT_EQ(test, w->nested, 1);
}

/*
 * The window of __rcu_txn_local_retire().  The commit of the task queues its
 * own descriptor in a batch.  The hardirq runs before call_rcu_hurry().
 */
static void rcu_txn_test_local_window_retire(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	struct local_window w = { };
	unsigned int count[2];
	unsigned long k = 0;
	void __rcu *s[2];
	int round;

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	local_window_init(&w);
	for (round = 0; round < 2; round++) {
		local_drain();
		local_window_arm(&w, !round);
		local_commit(s, ++k);
		count[0] = __rcu_txn_local_count();
		rcu_barrier();
		count[1] = __rcu_txn_local_count();

		local_window_check(test, &w);
		KUNIT_EXPECT_EQ(test, count[0], RCU_TXN_LOCAL_POOL);
		KUNIT_EXPECT_EQ(test, count[1], RCU_TXN_LOCAL_POOL);
		/* The task settled its own slots. */
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]),
				    REUSE_V(0, k));
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]),
				    REUSE_V(1, k));
	}
	local_window_exit(&w);
	migrate_enable();

	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(w.u[0]), REUSE_V(0, w.k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(w.u[1]), REUSE_V(1, w.k));
	expect_no_report(test, tainted, locks);
}

/*
 * The window of rcu_txn_init_local().  The next handle of the task queues the
 * settled descriptors in a batch.  The hardirq runs before call_rcu_hurry(),
 * while the task holds its handle.
 *
 * To leave descriptors settled, the task first commits with interrupts
 * disabled, so that no grace period ends.  Its first two descriptors go in a
 * batch each, and the others stay settled.  rcu_barrier() then runs both
 * callbacks.
 *
 * In the steal round, the batch of the handle holds all the pool but three
 * descriptors.  A steal that left this batch alone would take back one
 * descriptor.  Each later commit of the hardirq would then steal again.
 */
static void rcu_txn_test_local_window_take(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	struct local_window w = { };
	unsigned long flags, k = 0;
	unsigned int count[3];
	struct rcu_txn txn;
	void __rcu *s[2];
	int round, i, n;

	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	local_window_init(&w);
	for (round = 0; round < 2; round++) {
		n = round ? 3 : RCU_TXN_LOCAL_POOL - 1;
		local_drain();
		local_irq_save(flags);
		for (i = 0; i < n; i++)
			local_commit(s, ++k);
		local_irq_restore(flags);
		rcu_barrier();

		local_window_arm(&w, !round);
		rcu_txn_init_local(&txn);
		count[0] = __rcu_txn_local_count();
		local_commit_open(&txn, s, ++k);
		count[1] = __rcu_txn_local_count();
		rcu_barrier();
		count[2] = __rcu_txn_local_count();

		local_window_check(test, &w);
		/* The task held one descriptor. */
		KUNIT_EXPECT_EQ(test, count[0], RCU_TXN_LOCAL_POOL - 1);
		KUNIT_EXPECT_EQ(test, count[1], RCU_TXN_LOCAL_POOL);
		KUNIT_EXPECT_EQ(test, count[2], RCU_TXN_LOCAL_POOL);
		/* The task settled its own slots. */
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]),
				    REUSE_V(0, k));
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]),
				    REUSE_V(1, k));
	}
	local_window_exit(&w);
	migrate_enable();

	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(w.u[0]), REUSE_V(0, w.k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(w.u[1]), REUSE_V(1, w.k));
	expect_no_report(test, tainted, locks);
}

static long local_count_fn(void *unused)
{
	return __rcu_txn_local_count();
}

/*
 * The pool of every online CPU holds RCU_TXN_LOCAL_POOL descriptors.  No
 * handle is open, so each descriptor is free, settled or in a batch.
 */
static void rcu_txn_test_local_pool_size(struct kunit *test)
{
	int cpu;

	cpus_read_lock();
	for_each_online_cpu(cpu)
		KUNIT_EXPECT_EQ_MSG(test,
				    work_on_cpu(cpu, local_count_fn, NULL),
				    RCU_TXN_LOCAL_POOL, "on CPU %d", cpu);
	cpus_read_unlock();
}

/*
 * Open one more local handle than the pool holds.  The last one warns, and
 * its commit fails.  The others commit, and the pool gets every descriptor
 * back.
 *
 * All these handles are open in the task context.  So with
 * CONFIG_DEBUG_RCU_TXN, each handle that takes a descriptor warns too, except
 * the first one.  That is RCU_TXN_LOCAL_POOL - 1 more warnings.
 */
static void rcu_txn_test_local_exhaust(struct kunit *test)
{
	static struct rcu_txn txns[RCU_TXN_LOCAL_POOL + 1];
	static void __rcu *s[RCU_TXN_LOCAL_POOL + 1][2];
	int count = preempt_count(), within, err[RCU_TXN_LOCAL_POOL + 1];
	unsigned int in_flight, after, second = 0;
	int i;

	if (IS_ENABLED(CONFIG_DEBUG_RCU_TXN))
		second = RCU_TXN_LOCAL_POOL - 1;
	for (i = 0; i <= RCU_TXN_LOCAL_POOL; i++) {
		RCU_INIT_POINTER(s[i][0], T(0));
		RCU_INIT_POINTER(s[i][1], T(1));
	}
	migrate_disable();
	kunit_warning_suppress(test) {
		for (i = 0; i <= RCU_TXN_LOCAL_POOL; i++) {
			rcu_txn_init_local(&txns[i]);
			rcu_txn_record(&txns[i], &s[i][0], T(0), T(10), TAG);
			rcu_txn_record(&txns[i], &s[i][1], T(1), T(11), TAG);
		}
		within = preempt_count();
		in_flight = __rcu_txn_local_count();
		for (i = RCU_TXN_LOCAL_POOL; i >= 0; i--)
			err[i] = rcu_txn_commit(&txns[i]);
		EXPECT_ONE_WARNING_AND(test, second);
	}
	after = __rcu_txn_local_count();
	migrate_enable();

	KUNIT_EXPECT_EQ(test, preempt_count(), count);
	if (IS_ENABLED(CONFIG_PREEMPT_COUNT))
		KUNIT_EXPECT_EQ(test, within, count + RCU_TXN_LOCAL_POOL + 1);
	KUNIT_EXPECT_EQ(test, in_flight, 0);
	KUNIT_EXPECT_EQ(test, after, RCU_TXN_LOCAL_POOL);
	for (i = 0; i < RCU_TXN_LOCAL_POOL; i++) {
		KUNIT_EXPECT_EQ(test, err[i], 0);
		KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[i][0]), T(10));
	}
	KUNIT_EXPECT_EQ(test, err[RCU_TXN_LOCAL_POOL], -ENOMEM);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[RCU_TXN_LOCAL_POOL][0]),
			    T(0));
}

/*
 * A steal takes back the settled descriptors and those of every batch.
 *
 * The task commits one local handle per descriptor of the pool, with
 * interrupts disabled.  No grace period ends meanwhile.  So the first two
 * descriptors go in a batch each, and the others stay settled.  The task then
 * opens as many handles again.  The first one steals.  Every handle gets a
 * descriptor only if that steal took the whole pool back.
 *
 * All these handles are open in the task context.  So with
 * CONFIG_DEBUG_RCU_TXN, each round of handles gives RCU_TXN_LOCAL_POOL - 1
 * warnings, as in rcu_txn_test_local_exhaust().  The two rounds give twice
 * that.
 */
static void rcu_txn_test_local_steal_all(struct kunit *test)
{
	static struct rcu_txn txns[RCU_TXN_LOCAL_POOL];
	unsigned int count, opened = 0, second = 0;
	unsigned long flags, steals, k = 0;
	void __rcu *s[2];
	int i;

	if (IS_ENABLED(CONFIG_DEBUG_RCU_TXN))
		second = RCU_TXN_LOCAL_POOL - 1;
	RCU_INIT_POINTER(s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(s[1], REUSE_V(1, 0));

	migrate_disable();
	local_drain();
	kunit_warning_suppress(test) {
		local_irq_save(flags);
		for (i = 0; i < RCU_TXN_LOCAL_POOL; i++)
			rcu_txn_init_local(&txns[i]);
		for (i = 0; i < RCU_TXN_LOCAL_POOL; i++)
			local_commit_open(&txns[i], s, ++k);
		steals = __rcu_txn_local_steals();
		for (i = 0; i < RCU_TXN_LOCAL_POOL; i++) {
			rcu_txn_init_local(&txns[i]);
			if (txns[i].desc)
				opened++;
		}
		steals = __rcu_txn_local_steals() - steals;
		for (i = 0; i < RCU_TXN_LOCAL_POOL; i++)
			rcu_txn_cancel(&txns[i]);
		local_irq_restore(flags);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 2 * second);
	}
	count = __rcu_txn_local_count();
	migrate_enable();

	KUNIT_EXPECT_EQ(test, opened, RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_EQ(test, steals, 1);
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[0]), REUSE_V(0, k));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(s[1]), REUSE_V(1, k));
}

/*
 * Task, softirq and hardirq each hold a local handle on one CPU.  The task
 * installs its proxies, starts a softirq hrtimer and spins.  The softirq
 * handler takes a handle, starts a hardirq hrtimer and spins too.  The
 * hardirq handler commits twice what the pool holds, so it steals.  It reads
 * the slots of the task before and after.  Both reads must resolve to the old
 * targets: a steal takes no descriptor that a handle holds.  The softirq
 * handler commits next, then the task.
 */
struct local_nest {
	struct hrtimer soft, hard;
	void __rcu *s[2];	/* the task's, proxies installed */
	void __rcu *u[2];	/* the softirq's */
	void __rcu *h[2];	/* the hardirq's */
	void *read[4];
	bool proxy_seen;
	bool soft_ctx, hard_ctx;
	unsigned int hard_count;	/* pool count seen in hardirq */
	int soft_fired, hard_fired;
};

static enum hrtimer_restart local_nest_hard_fn(struct hrtimer *timer)
{
	struct local_nest *n = container_of(timer, struct local_nest, hard);
	unsigned long k;

	n->hard_ctx = in_hardirq();
	n->proxy_seen = rcu_txn_is_proxy(rcu_access_pointer(n->s[0]), TAG);
	n->read[0] = read_slot(&n->s[0]);
	n->read[1] = read_slot(&n->s[1]);
	for (k = 1; k <= 2 * RCU_TXN_LOCAL_POOL; k++)
		local_commit(n->h, k);
	n->hard_count = __rcu_txn_local_count();
	n->read[2] = read_slot(&n->s[0]);
	n->read[3] = read_slot(&n->s[1]);
	/* Pairs with the load-acquire of local_nest_soft_fn(). */
	smp_store_release(&n->hard_fired, 1);
	return HRTIMER_NORESTART;
}

static enum hrtimer_restart local_nest_soft_fn(struct hrtimer *timer)
{
	struct local_nest *n = container_of(timer, struct local_nest, soft);
	struct rcu_txn txn;
	u64 start;

	n->soft_ctx = in_serving_softirq() && !in_hardirq();
	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &n->u[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &n->u[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	hrtimer_start(&n->hard, ns_to_ktime(100 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	start = local_clock();
	/* Pairs with the store-release of local_nest_hard_fn(). */
	while (!smp_load_acquire(&n->hard_fired) &&
	       local_clock() - start < NSEC_PER_SEC)
		cpu_relax();
	rcu_txn_commit(&txn);
	/* Pairs with the load-acquire of rcu_txn_test_local_nest(). */
	smp_store_release(&n->soft_fired, 1);
	return HRTIMER_NORESTART;
}

static void rcu_txn_test_local_nest(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	static struct local_nest n;
	struct rcu_txn txn;
	unsigned int count;
	u64 start;
	int i;

	if (IS_ENABLED(CONFIG_PREEMPT_RT))
		kunit_skip(test, "softirq hrtimers run in a thread on PREEMPT_RT");
	memset(&n, 0, sizeof(n));
	RCU_INIT_POINTER(n.s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(n.s[1], REUSE_V(1, 0));
	RCU_INIT_POINTER(n.u[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(n.u[1], REUSE_V(1, 0));
	RCU_INIT_POINTER(n.h[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(n.h[1], REUSE_V(1, 0));
	hrtimer_setup(&n.soft, local_nest_soft_fn, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_PINNED_SOFT);
	hrtimer_setup(&n.hard, local_nest_hard_fn, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_PINNED_HARD);

	migrate_disable();
	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &n.s[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &n.s[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);
	hrtimer_start(&n.soft, ns_to_ktime(100 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_SOFT);
	start = local_clock();
	/* Pairs with the store-release of local_nest_soft_fn(). */
	while (!smp_load_acquire(&n.soft_fired) &&
	       local_clock() - start < 2 * NSEC_PER_SEC)
		cpu_relax();
	__rcu_txn_group_commit(&txn.desc->group);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_local_retire(txn.desc);
	__rcu_txn_done(&txn);
	hrtimer_cancel(&n.soft);
	hrtimer_cancel(&n.hard);
	count = __rcu_txn_local_count();
	migrate_enable();

	KUNIT_ASSERT_EQ(test, n.soft_fired, 1);
	KUNIT_ASSERT_EQ(test, n.hard_fired, 1);
	KUNIT_EXPECT_TRUE(test, n.soft_ctx);
	KUNIT_EXPECT_TRUE(test, n.hard_ctx);
	KUNIT_EXPECT_TRUE(test, n.proxy_seen);
	/* Task and softirq each hold one: the hardirq saw the others. */
	KUNIT_EXPECT_EQ(test, n.hard_count, RCU_TXN_LOCAL_POOL - 2);
	KUNIT_EXPECT_PTR_EQ(test, n.read[0], REUSE_V(0, 0));
	KUNIT_EXPECT_PTR_EQ(test, n.read[1], REUSE_V(1, 0));
	KUNIT_EXPECT_PTR_EQ(test, n.read[2], REUSE_V(0, 0));
	KUNIT_EXPECT_PTR_EQ(test, n.read[3], REUSE_V(1, 0));
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(n.s[0]), REUSE_V(0, 1));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(n.u[1]), REUSE_V(1, 1));
	KUNIT_EXPECT_PTR_EQ(test, rcu_access_pointer(n.h[0]),
			    REUSE_V(0, 2 * RCU_TXN_LOCAL_POOL));
	expect_no_report(test, tainted, locks);
}

/*
 * A steal in hardirq context must not land within a wait of the task for the
 * resolve sections, on the same CPU.  It would spin for ever: the wait that
 * it interrupted cannot end.  Both waits disable interrupts, so a steal lands
 * between two waits of the task, never within one.
 *
 * The task waits for the resolve sections, again and again.  Meanwhile, a
 * kthread on another CPU sends it IPIs, as in rcu_txn_test_local_irq_storm().
 * Each IPI commits more than a pool's worth, so that it steals.  The steal
 * waits for the resolve sections too.
 *
 * The sender is paced: it sends one IPI for each wait that the task
 * completed.  Without pacing, the IPIs can take all the time of the CPU in a
 * slow build, such as one with KASAN.  The task then makes no progress.
 */
static void local_steal_ipi_fn(void *arg)
{
	struct local_ipi *li = arg;
	int i;

	for (i = 0; i < RCU_TXN_LOCAL_POOL + 1; i++)
		local_commit(li->u, ++li->k);
	/* Pairs with the load-acquire of local_ipi_sender_fn(). */
	smp_store_release(&li->runs, li->runs + 1);
}

static void rcu_txn_test_local_wait_irq(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	static struct local_ipi li;
	unsigned long steals, syncs = 0;
	unsigned int cpu, count;
	u64 start;

	memset(&li, 0, sizeof(li));
	RCU_INIT_POINTER(li.u[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(li.u[1], REUSE_V(1, 0));
	INIT_CSD(&li.csd, local_steal_ipi_fn, &li);
	li.paced = true;

	migrate_disable();
	li.target = smp_processor_id();
	cpu = cpumask_any_but(cpu_online_mask, li.target);
	if (cpu >= nr_cpu_ids) {
		migrate_enable();
		kunit_skip(test, "needs two CPUs online");
	}
	li.task = kthread_create(local_ipi_sender_fn, &li, "rcu_txn_ipi");
	if (IS_ERR(li.task)) {
		migrate_enable();
		KUNIT_FAIL(test, "cannot create the kthread");
		return;
	}
	kthread_bind(li.task, cpu);
	steals = __rcu_txn_local_steals();
	wake_up_process(li.task);
	start = local_clock();
	while (READ_ONCE(li.runs) < 20000 &&
	       local_clock() - start < IPI_TIMEOUT_NS) {
		__rcu_txn_synchronize_resolve();
		WRITE_ONCE(li.waits, ++syncs);
		cond_resched();
	}
	WRITE_ONCE(li.stop, 1);
	kthread_stop(li.task);
	steals = __rcu_txn_local_steals() - steals;
	count = __rcu_txn_local_count();
	migrate_enable();

	kunit_info(test, "%lu waits, %lu IPIs, %lu steals\n",
		   syncs, li.runs, steals);
	KUNIT_EXPECT_GT(test, syncs, 0);
	KUNIT_EXPECT_GT(test, steals, 0);
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
	expect_no_report(test, tainted, locks);
}

#ifdef CONFIG_X86_LOCAL_APIC
/*
 * Readers in NMI, in four phases:
 *
 * - Phase 1: every CPU reads from NMI two slots that hold installed proxies,
 *   before the flip.  They resolve to the old values.
 * - Phase 2: still before the flip, an NMI reader nests in a resolve section
 *   of its CPU.  It resolves to the old values too.
 * - Phase 3: as phase 1, after the flip.  They resolve to the new values.
 * - Phase 4: NMIs read the slots that their own CPU commits, in a burst of
 *   local transactions.  They land in commits and in the busy-wait of steals.
 *   Each slot's values must never go backwards.
 */
struct nmi_read {
	void __rcu *s[2];
	void __rcu *u[2];
	int armed;		/* 1: read s[] once per NMI; 2: read u[] */
	atomic_t hits;
	void *seen[NR_CPUS][2];
	bool not_nmi;
	unsigned long last[2];	/* phase 4: last round seen per slot */
	unsigned long reads, proxies, violations;
	int target, stop;
};

static struct nmi_read pn;

static int nmi_read_handler(unsigned int cmd, struct pt_regs *regs)
{
	int armed = READ_ONCE(pn.armed);
	int cpu = smp_processor_id();
	int i;

	if (!armed)
		return NMI_DONE;
	if (!in_nmi())
		pn.not_nmi = true;
	if (armed == 1) {
		for (i = 0; i < 2; i++)
			pn.seen[cpu][i] = read_slot(&pn.s[i]);
		atomic_inc(&pn.hits);
		return NMI_HANDLED;
	}
	if (cpu != pn.target)
		return NMI_HANDLED;
	for (i = 0; i < 2; i++) {
		unsigned long n;
		void *v, *t;

		rcu_read_lock();
		v = rcu_dereference(pn.u[i]);
		if (rcu_txn_is_proxy(v, TAG))
			pn.proxies++;
		t = rcu_txn_resolve(&pn.u[i], v, TAG);
		rcu_read_unlock();
		n = ((unsigned long)t >> 8) - 1;
		if ((n & 1) != i || n / 2 < pn.last[i])
			pn.violations++;
		else
			pn.last[i] = n / 2;
		pn.reads++;
	}
	atomic_inc(&pn.hits);
	return NMI_HANDLED;
}

static bool nmi_read_all(int want)
{
	u64 start = local_clock();

	atomic_set(&pn.hits, 0);
	__apic_send_IPI_mask(cpu_online_mask, NMI_VECTOR);
	while (atomic_read(&pn.hits) < want &&
	       local_clock() - start < NSEC_PER_SEC)
		cpu_relax();
	return atomic_read(&pn.hits) >= want;
}

static int nmi_read_sender_fn(void *arg)
{
	while (!READ_ONCE(pn.stop)) {
		__apic_send_IPI_mask(cpumask_of(pn.target), NMI_VECTOR);
		udelay(2);
	}
	park_until_stopped();
	return 0;
}

static void rcu_txn_test_nmi_reader(struct kunit *test)
{
	bool tainted = test_taint(TAINT_WARN);
	int locks = debug_locks;
	struct task_struct *task;
	unsigned long flags, k = 0, steals;
	bool ok[3], old_ok = true, new_ok = true;
	void *nested[2];
	struct rcu_txn txn;
	unsigned int cpu, other, count;
	int i, idx, online;

	/* Phase 4 sends its NMIs from another CPU. */
	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs online");
	memset(&pn, 0, sizeof(pn));
	RCU_INIT_POINTER(pn.s[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(pn.s[1], REUSE_V(1, 0));
	RCU_INIT_POINTER(pn.u[0], REUSE_V(0, 0));
	RCU_INIT_POINTER(pn.u[1], REUSE_V(1, 0));
	KUNIT_ASSERT_EQ(test, 0, register_nmi_handler(NMI_LOCAL,
			nmi_read_handler, NMI_FLAG_FIRST, "rcu_txn_kunit"));

	cpus_read_lock();
	migrate_disable();
	online = num_online_cpus();
	pn.target = smp_processor_id();
	other = cpumask_any_but(cpu_online_mask, pn.target);

	rcu_txn_init_local(&txn);
	rcu_txn_record(&txn, &pn.s[0], REUSE_V(0, 0), REUSE_V(0, 1), TAG);
	rcu_txn_record(&txn, &pn.s[1], REUSE_V(1, 0), REUSE_V(1, 1), TAG);
	for (i = 0; i < 2; i++)
		__rcu_txn_record_install(&txn.desc->group, &txn.records[i]);
	WRITE_ONCE(pn.armed, 1);
	/* Phase 1: old everywhere. */
	ok[0] = nmi_read_all(online);
	for_each_online_cpu(cpu)
		if (pn.seen[cpu][0] != REUSE_V(0, 0) ||
		    pn.seen[cpu][1] != REUSE_V(1, 0))
			old_ok = false;
	/* Phase 2: nest an NMI reader in a section of this CPU. */
	local_irq_save(flags);
	idx = __rcu_txn_resolve_enter();
	atomic_set(&pn.hits, 0);
	__apic_send_IPI_mask(cpumask_of(pn.target), NMI_VECTOR);
	for (i = 0; i < 1000000 && !atomic_read(&pn.hits); i++)
		cpu_relax();
	ok[2] = atomic_read(&pn.hits) > 0;
	nested[0] = pn.seen[pn.target][0];
	nested[1] = pn.seen[pn.target][1];
	__rcu_txn_resolve_exit(idx);
	local_irq_restore(flags);
	/* Phase 3: new everywhere. */
	__rcu_txn_group_commit(&txn.desc->group);
	ok[1] = nmi_read_all(online);
	for_each_online_cpu(cpu)
		if (pn.seen[cpu][0] != REUSE_V(0, 1) ||
		    pn.seen[cpu][1] != REUSE_V(1, 1))
			new_ok = false;
	for (i = 0; i < 2; i++)
		__rcu_txn_record_settle(&txn.records[i]);
	__rcu_txn_local_retire(txn.desc);
	__rcu_txn_done(&txn);

	/* Phase 4: NMIs against a burst of local commits on this CPU. */
	steals = __rcu_txn_local_steals();
	if (other < nr_cpu_ids) {
		task = kthread_create(nmi_read_sender_fn, NULL, "rcu_txn_nmi");
		if (!IS_ERR(task)) {
			kthread_bind(task, other);
			WRITE_ONCE(pn.armed, 2);
			wake_up_process(task);
			while (k < 200000) {
				struct rcu_txn t2;

				/* Commit round k of both slots. */
				k++;
				rcu_txn_init_local(&t2);
				for (i = 0; i < 2; i++)
					rcu_txn_record(&t2, &pn.u[i],
						       REUSE_V(i, k - 1),
						       REUSE_V(i, k), TAG);
				rcu_txn_commit(&t2);
			}
			WRITE_ONCE(pn.stop, 1);
			kthread_stop(task);
		}
	}
	steals = __rcu_txn_local_steals() - steals;
	count = __rcu_txn_local_count();
	WRITE_ONCE(pn.armed, 0);
	migrate_enable();
	cpus_read_unlock();
	unregister_nmi_handler(NMI_LOCAL, "rcu_txn_kunit");

	kunit_info(test, "phase 4: %lu commits, %lu NMI reads, %lu through a proxy, %lu steals\n",
		   k, pn.reads, pn.proxies, steals);
	KUNIT_EXPECT_TRUE(test, ok[0]);
	KUNIT_EXPECT_TRUE(test, ok[1]);
	KUNIT_EXPECT_TRUE(test, ok[2]);
	KUNIT_EXPECT_FALSE(test, pn.not_nmi);
	KUNIT_EXPECT_TRUE(test, old_ok);
	KUNIT_EXPECT_TRUE(test, new_ok);
	KUNIT_EXPECT_PTR_EQ(test, nested[0], REUSE_V(0, 0));
	KUNIT_EXPECT_PTR_EQ(test, nested[1], REUSE_V(1, 0));
	KUNIT_EXPECT_EQ(test, pn.violations, 0);
	KUNIT_EXPECT_GT(test, pn.reads, 0);
	KUNIT_EXPECT_GT(test, steals, 0);
	KUNIT_EXPECT_EQ(test, count, RCU_TXN_LOCAL_POOL);
	expect_no_report(test, tainted, locks);
}
#else
static void rcu_txn_test_nmi_reader(struct kunit *test)
{
	kunit_skip(test, "needs x86 local APIC");
}
#endif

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
	KUNIT_CASE(rcu_txn_test_hlist_add),
	KUNIT_CASE(rcu_txn_test_hlist_del),
	KUNIT_CASE(rcu_txn_test_hlist_replace),
	KUNIT_CASE(rcu_txn_test_hlist_compose_adjacent_del),
	KUNIT_CASE(rcu_txn_test_hlist_compose_del_and_add),
	KUNIT_CASE(rcu_txn_test_hlist_compose_triple_del),
	KUNIT_CASE(rcu_txn_test_hlist_compose_add_then_del_host),
	KUNIT_CASE(rcu_txn_test_hlist_compose_del_then_add_before),
	KUNIT_CASE(rcu_txn_test_hlist_move),
	KUNIT_CASE(rcu_txn_test_hlist_prepare_alone),
	KUNIT_CASE(rcu_txn_test_hlist_compose_mixed),
	KUNIT_CASE(rcu_txn_test_hlist_cancel),
	KUNIT_CASE(rcu_txn_test_hlist_oom),
	KUNIT_CASE(rcu_txn_test_hlist_oom_anchor),
	KUNIT_CASE(rcu_txn_test_hlist_rcu_unhashed),
	KUNIT_CASE(rcu_txn_test_hlist_ghost_anchor),
	KUNIT_CASE(rcu_txn_test_list_add),
	KUNIT_CASE(rcu_txn_test_list_del),
	KUNIT_CASE(rcu_txn_test_list_replace),
	KUNIT_CASE(rcu_txn_test_list_proxy_phases),
	KUNIT_CASE(rcu_txn_test_list_del_phases),
	KUNIT_CASE(rcu_txn_test_list_compose_adjacent_del),
	KUNIT_CASE(rcu_txn_test_list_compose_adjacent_del_reverse),
	KUNIT_CASE(rcu_txn_test_list_compose_del_and_add),
	KUNIT_CASE(rcu_txn_test_list_compose_add_then_del),
	KUNIT_CASE(rcu_txn_test_list_compose_add_then_move),
	KUNIT_CASE(rcu_txn_test_list_compose_move_then_del),
	KUNIT_CASE(rcu_txn_test_list_compose_triple_del),
	KUNIT_CASE(rcu_txn_test_list_move),
	KUNIT_CASE(rcu_txn_test_list_move_phases),
	KUNIT_CASE(rcu_txn_test_list_compose_moves),
	KUNIT_CASE(rcu_txn_test_list_debug_disjoint_compose),
	KUNIT_CASE(rcu_txn_test_list_debug_del_then_add),
	KUNIT_CASE(rcu_txn_test_list_debug_unlinked),
	KUNIT_CASE(rcu_txn_test_list_unlinked),
	KUNIT_CASE(rcu_txn_test_list_unlinked_skipped),
	KUNIT_CASE(rcu_txn_test_list_zeroed_skipped),
	KUNIT_CASE(rcu_txn_test_list_ghost_anchor),
	KUNIT_CASE(rcu_txn_test_list_rcu_skipped),
	KUNIT_CASE(rcu_txn_test_list_oom),
	KUNIT_CASE_SLOW(rcu_txn_test_list_concurrent),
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
	KUNIT_CASE(rcu_txn_test_local_steal_waits_all),
	KUNIT_CASE_SLOW(rcu_txn_test_local_concurrent),
	KUNIT_CASE(rcu_txn_test_local_irq),
	KUNIT_CASE_SLOW(rcu_txn_test_local_irq_storm),
	KUNIT_CASE(rcu_txn_test_local_window_retire),
	KUNIT_CASE(rcu_txn_test_local_window_take),
	KUNIT_CASE(rcu_txn_test_local_pool_size),
	KUNIT_CASE(rcu_txn_test_local_exhaust),
	KUNIT_CASE(rcu_txn_test_local_steal_all),
	KUNIT_CASE(rcu_txn_test_local_nest),
	KUNIT_CASE(rcu_txn_test_local_wait_irq),
	KUNIT_CASE(rcu_txn_test_nmi_reader),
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
