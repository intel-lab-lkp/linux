// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/transaction.c (single-thread coverage).
 */

#include <kunit/test.h>
#include <linux/buffer_head.h>
#include <linux/completion.h>
#include <linux/jbd2.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>

#include "jbd2-test-lib.h"

/*
 * Helper to create, format, open, and load a default 1 KiB CSUM_V3 single-disk
 * journal fixture with an explicit initial s_sequence.
 */
static struct jbd2_test_fx *tx_fx_open_load(struct kunit *test, u32 s_sequence)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = s_sequence;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	return fx;
}

/* -------------------------------------------------------------------------
 * 1. Handle start, nesting, credits, reserved handles & stop
 */

static void test_tx_start_null_journal(struct kunit *test)
{
	handle_t *h;

	h = jbd2_journal_start(NULL, 1);
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -EROFS);
	KUNIT_EXPECT_NULL(test, current->journal_info);

	h = jbd2__journal_start(NULL, 1, 0, 0, GFP_NOFS, 0, 0);
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -EROFS);
	KUNIT_EXPECT_NULL(test, current->journal_info);
}

static void test_tx_start_fresh_handle_and_tid_wrap(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn;
	handle_t *h;
	unsigned int saved_nofs;
	int overhead;

	/*
	 * Clean load sets j_transaction_sequence = s_sequence + 1, so
	 * s_sequence = 0xfffffffe gives a first transaction with
	 * t_tid == 0xffffffff and wraps j_transaction_sequence to 0.
	 */
	fx = tx_fx_open_load(test, 0xfffffffeU);
	j = fx->journal;
	overhead = j->j_transaction_overhead_buffers;

	KUNIT_ASSERT_NULL(test, j->j_running_transaction);
	KUNIT_ASSERT_FALSE(test, timer_pending(&j->j_commit_timer));
	KUNIT_ASSERT_NULL(test, current->journal_info);
	KUNIT_ASSERT_EQ(test, current->flags & PF_MEMALLOC_NOFS, 0U);
	KUNIT_EXPECT_EQ(test, j->j_transaction_sequence, 0xffffffffU);

	h = jbd2__journal_start(j, 4, 0, 0, GFP_NOFS, 7, 42);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));

	txn = j->j_running_transaction;
	KUNIT_EXPECT_NOT_NULL(test, txn);
	KUNIT_EXPECT_PTR_EQ(test, h->h_transaction, txn);
	if (txn) {
		KUNIT_EXPECT_PTR_EQ(test, txn->t_journal, j);
		KUNIT_EXPECT_EQ(test, (int)txn->t_state, (int)T_RUNNING);
		KUNIT_EXPECT_EQ(test, txn->t_tid, 0xffffffffU);
		KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_updates), 1);
		KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_handle_count), 1);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&txn->t_outstanding_credits),
				overhead + 4);
	}
	KUNIT_EXPECT_EQ(test, j->j_transaction_sequence, 0U);
	KUNIT_EXPECT_TRUE(test, timer_pending(&j->j_commit_timer));
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 4);
	KUNIT_EXPECT_EQ(test, h->h_requested_credits, 4U);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits, 0);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits_requested, 0);
	KUNIT_EXPECT_EQ(test, h->h_ref, 1);
	KUNIT_EXPECT_EQ(test, (unsigned int)h->h_type, 7U);
	KUNIT_EXPECT_EQ(test, (unsigned int)h->h_line_no, 42U);
	KUNIT_EXPECT_PTR_EQ(test, current->journal_info, h);
	KUNIT_EXPECT_NE(test, current->flags & PF_MEMALLOC_NOFS, 0U);
	KUNIT_EXPECT_EQ(test, h->saved_alloc_context,
			(unsigned int)PF_MEMALLOC_NOFS);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_NULL(test, current->journal_info);
	KUNIT_EXPECT_EQ(test, current->flags & PF_MEMALLOC_NOFS, 0U);
	if (txn) {
		KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_updates), 0);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&txn->t_outstanding_credits),
				overhead);
	}

	/* Pre-existing PF_MEMALLOC_NOFS must be preserved across start/stop. */
	saved_nofs = memalloc_nofs_save();
	h = jbd2_journal_start(j, 2);
	if (!IS_ERR(h)) {
		KUNIT_EXPECT_EQ(test, h->saved_alloc_context, 0U);
		KUNIT_EXPECT_NE(test, current->flags & PF_MEMALLOC_NOFS, 0U);
		if (txn)
			KUNIT_EXPECT_EQ(test,
					atomic_read(&txn->t_handle_count), 2);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
		KUNIT_EXPECT_NE(test, current->flags & PF_MEMALLOC_NOFS, 0U);
	} else {
		KUNIT_FAIL(test, "jbd2_journal_start failed: %ld", PTR_ERR(h));
	}
	memalloc_nofs_restore(saved_nofs);
	KUNIT_EXPECT_EQ(test, current->flags & PF_MEMALLOC_NOFS, 0U);

	/* Commit 0xffffffff and verify the next transaction wraps to TID 0. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(j), 0);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);

	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, h->h_transaction->t_tid, 0U);
	KUNIT_EXPECT_EQ(test, j->j_transaction_sequence, 1U);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
}

static void test_tx_start_revoke_credit_boundaries(struct kunit *test)
{
	/*
	 * On a 1024-byte CSUM_V3 32-bit journal:
	 * (1024 - 16 header - 4 tail) / 4 = 251 revoke records per block.
	 */
	static const struct {
		int revokes;
		int expected_total;
	} cases[] = {
		{ .revokes = 0,   .expected_total = 2 },
		{ .revokes = 1,   .expected_total = 3 },
		{ .revokes = 251, .expected_total = 3 },
		{ .revokes = 252, .expected_total = 4 },
	};
	struct jbd2_test_fx *fx;
	journal_t *j;
	int overhead;
	size_t i;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	overhead = j->j_transaction_overhead_buffers;
	KUNIT_ASSERT_EQ(test, j->j_revoke_records_per_block, 251);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		handle_t *h;

		h = jbd2__journal_start(j, 2, 0, cases[i].revokes,
					GFP_NOFS, 0, 0);
		KUNIT_ASSERT_FALSE(test, IS_ERR(h));
		KUNIT_EXPECT_EQ(test, h->h_total_credits,
				cases[i].expected_total);
		KUNIT_EXPECT_EQ(test, h->h_requested_credits,
				(unsigned int)cases[i].expected_total);
		KUNIT_EXPECT_EQ(test, h->h_revoke_credits, cases[i].revokes);
		KUNIT_EXPECT_EQ(test, h->h_revoke_credits_requested,
				cases[i].revokes);
		KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 2);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&h->h_transaction->t_outstanding_credits),
				overhead + cases[i].expected_total);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&j->j_running_transaction->t_outstanding_credits),
				overhead);
	}
}

static void test_tx_start_nested_and_cross_journal(struct kunit *test)
{
	struct jbd2_test_fx *fx1, *fx2;
	journal_t *j1, *j2;
	handle_t *h1, *h2, *h_other;

	fx1 = tx_fx_open_load(test, 1);
	fx2 = tx_fx_open_load(test, 1);
	j1 = fx1->journal;
	j2 = fx2->journal;

	h1 = jbd2_journal_start(j1, 3);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h1));

	/* Nested start on the same journal returns the same handle. */
	h2 = jbd2_journal_start(j1, 5);
	KUNIT_EXPECT_PTR_EQ(test, h2, h1);
	KUNIT_EXPECT_EQ(test, h1->h_ref, 2);
	KUNIT_EXPECT_EQ(test, h1->h_total_credits, 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&j1->j_running_transaction->t_updates),
			1);

	/* Nested start on a different journal warns once and fails -EINVAL. */
	kunit_warning_suppress(test) {
		h_other = jbd2_journal_start(j2, 1);
	}
	KUNIT_EXPECT_TRUE(test, IS_ERR(h_other));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h_other), -EINVAL);
	KUNIT_EXPECT_EQ(test, h1->h_ref, 2);
	KUNIT_EXPECT_NULL(test, j2->j_running_transaction);

	/* First stop only decrements h_ref; final stop releases handle. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h2), 0);
	KUNIT_EXPECT_EQ(test, h1->h_ref, 1);
	KUNIT_EXPECT_PTR_EQ(test, current->journal_info, h1);
	KUNIT_EXPECT_EQ(test, atomic_read(&j1->j_running_transaction->t_updates),
			1);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h1), 0);
	KUNIT_EXPECT_NULL(test, current->journal_info);
	KUNIT_EXPECT_EQ(test, atomic_read(&j1->j_running_transaction->t_updates),
			0);

	/* Nested stop on an aborted handle returns -EIO on every level. */
	h1 = jbd2_journal_start(j1, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h1));
	h2 = jbd2_journal_start(j1, 1);
	KUNIT_EXPECT_PTR_EQ(test, h2, h1);
	jbd2_journal_abort_handle(h1);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h2), -EIO);
	KUNIT_EXPECT_EQ(test, h1->h_ref, 1);
	KUNIT_EXPECT_PTR_EQ(test, current->journal_info, h1);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h1), -EIO);
	KUNIT_EXPECT_NULL(test, current->journal_info);
}

static void test_tx_start_credit_limits(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;
	int max_user, max_rsv, overhead;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	overhead = j->j_transaction_overhead_buffers;
	max_user = j->j_max_transaction_buffers - overhead;
	max_rsv = max_user / 2;
	KUNIT_ASSERT_GT(test, max_user, 16);

	/* 1. nblocks > max_user hits WARN_ON(1) and returns -ENOSPC. */
	kunit_warning_suppress(test) {
		h = jbd2_journal_start(j, max_user + 1);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -ENOSPC);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
	KUNIT_EXPECT_NULL(test, current->journal_info);

	/* 2. rsv_blocks > max_user / 2 hits WARN_ON(1) and returns -ENOSPC. */
	kunit_warning_suppress(test) {
		h = jbd2__journal_start(j, 1, max_rsv + 1, 0, GFP_NOFS, 0, 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -ENOSPC);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);

	/* 3. blocks + rsv_blocks > max_user hits WARN_ON(1) and -ENOSPC. */
	kunit_warning_suppress(test) {
		h = jbd2__journal_start(j, max_user - max_rsv + 1, max_rsv, 0,
					GFP_NOFS, 0, 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -ENOSPC);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);

	/* 4. Exact nblocks == max_user succeeds. */
	h = jbd2_journal_start(j, max_user);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, h->h_total_credits, max_user);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&h->h_transaction->t_outstanding_credits),
			j->j_max_transaction_buffers);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/* 5. Exact rsv_blocks == max_user / 2 and sum == max_user succeeds. */
	h = jbd2__journal_start(j, max_user - max_rsv, max_rsv, 0,
				GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_NOT_NULL(test, h->h_rsv_handle);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), max_rsv);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&h->h_transaction->t_outstanding_credits),
			j->j_max_transaction_buffers);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&j->j_running_transaction->t_outstanding_credits),
			overhead);
}

static void test_tx_start_aborted_and_errno_ack(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_t *j;
	handle_t *h;

	/* Load a clean journal that carries a recorded s_errno = -EIO. */
	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_errno = (u32)-EIO;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	j = fx->journal;

	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, j->j_flags & JBD2_ACK_ERR, 0UL);

	/* Unacknowledged j_errno rejects handle start with -EROFS. */
	h = jbd2_journal_start(j, 1);
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -EROFS);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);

	/* Acknowledging j_errno allows handle start while not aborted. */
	jbd2_journal_ack_err(j);
	KUNIT_EXPECT_NE(test, j->j_flags & JBD2_ACK_ERR, 0UL);

	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/* Aborting the journal rejects handle start even with JBD2_ACK_ERR. */
	jbd2_journal_abort(j, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));

	h = jbd2_journal_start(j, 1);
	KUNIT_EXPECT_TRUE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, PTR_ERR(h), -EROFS);
}

static void test_tx_reserved_handle_lifecycle(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h, *rsv;
	int overhead, err;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	overhead = j->j_transaction_overhead_buffers;

	/* 1. Leaving h_rsv_handle attached auto-unreserves and frees on stop. */
	h = jbd2__journal_start(j, 4, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	KUNIT_EXPECT_NOT_NULL(test, rsv);
	if (rsv) {
		KUNIT_EXPECT_TRUE(test, rsv->h_reserved);
		KUNIT_EXPECT_EQ(test, rsv->h_total_credits, 3);
		KUNIT_EXPECT_PTR_EQ(test, rsv->h_journal, j);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 3);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&j->j_running_transaction->t_outstanding_credits),
			overhead + 7);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&j->j_running_transaction->t_outstanding_credits),
			overhead);

	/* 2. Detaching retains reserved credits; start_reserved activates it. */
	h = jbd2__journal_start(j, 4, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_ASSERT_NOT_NULL(test, rsv);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 3);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&j->j_running_transaction->t_outstanding_credits),
			overhead + 3);

	err = jbd2_journal_start_reserved(rsv, 9, 77);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		KUNIT_EXPECT_FALSE(test, rsv->h_reserved);
		KUNIT_EXPECT_PTR_EQ(test, rsv->h_transaction,
				    j->j_running_transaction);
		KUNIT_EXPECT_PTR_EQ(test, current->journal_info, rsv);
		KUNIT_EXPECT_EQ(test, (unsigned int)rsv->h_type, 9U);
		KUNIT_EXPECT_EQ(test, (unsigned int)rsv->h_line_no, 77U);
		KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&j->j_running_transaction->t_outstanding_credits),
				overhead + 3);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(rsv), 0);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&j->j_running_transaction->t_outstanding_credits),
				overhead);
	}

	/*
	 * 3. Reserved handle succeeds against T_LOCKED and j_barrier_count > 0
	 *    while kjournald2 is idle.
	 */
	h = jbd2__journal_start(j, 2, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_ASSERT_NOT_NULL(test, rsv);

	write_lock(&j->j_state_lock);
	j->j_running_transaction->t_state = T_LOCKED;
	j->j_barrier_count = 1;
	write_unlock(&j->j_state_lock);

	err = jbd2_journal_start_reserved(rsv, 0, 0);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		KUNIT_EXPECT_PTR_EQ(test, rsv->h_transaction,
				    j->j_running_transaction);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(rsv), 0);
	}

	write_lock(&j->j_state_lock);
	j->j_running_transaction->t_state = T_RUNNING;
	j->j_barrier_count = 0;
	write_unlock(&j->j_state_lock);

	/* 4. jbd2_journal_free_reserved() with an active running txn. */
	h = jbd2__journal_start(j, 2, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_ASSERT_NOT_NULL(test, rsv);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 3);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&j->j_running_transaction->t_outstanding_credits),
			overhead + 3);

	jbd2_journal_free_reserved(rsv);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&j->j_running_transaction->t_outstanding_credits),
			overhead);

	/* 5. jbd2_journal_free_reserved() with no running transaction. */
	h = jbd2__journal_start(j, 2, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_ASSERT_NOT_NULL(test, rsv);

	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 3);

	jbd2_journal_free_reserved(rsv);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);

	/*
	 * 6. start_reserved with no running txn and j_barrier_count > 0
	 *    creates a fresh transaction and succeeds.
	 */
	h = jbd2__journal_start(j, 2, 2, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_ASSERT_NOT_NULL(test, rsv);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);

	write_lock(&j->j_state_lock);
	j->j_barrier_count = 1;
	write_unlock(&j->j_state_lock);

	err = jbd2_journal_start_reserved(rsv, 0, 0);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_NOT_NULL(test, j->j_running_transaction);
	if (!err)
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(rsv), 0);

	write_lock(&j->j_state_lock);
	j->j_barrier_count = 0;
	write_unlock(&j->j_state_lock);
}

static void test_tx_start_reserved_errors(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h, *rsv;
	int err;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/* 1. Passing a normal (non-reserved) handle warns, stops it, -> -EIO. */
	h = jbd2_journal_start(j, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	kunit_warning_suppress(test) {
		err = jbd2_journal_start_reserved(h, 0, 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_NULL(test, current->journal_info);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_running_transaction->t_updates),
			0);

	/* 2. Starting reserved handle while current->journal_info is active. */
	h = jbd2__journal_start(j, 2, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_NOT_NULL(test, rsv);
	if (rsv) {
		kunit_warning_suppress(test) {
			err = jbd2_journal_start_reserved(rsv, 0, 0);
			KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
		}
		KUNIT_EXPECT_EQ(test, err, -EIO);
		KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
		KUNIT_EXPECT_PTR_EQ(test, current->journal_info, h);
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/* 3. Starting reserved handle on an aborted journal -> -EROFS. */
	h = jbd2__journal_start(j, 2, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	rsv = h->h_rsv_handle;
	h->h_rsv_handle = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_ASSERT_NOT_NULL(test, rsv);

	jbd2_journal_abort(j, -EIO);
	err = jbd2_journal_start_reserved(rsv, 0, 0);
	KUNIT_EXPECT_EQ(test, err, -EROFS);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
	KUNIT_EXPECT_NULL(test, current->journal_info);
}

static void test_tx_stop_incremental_revoke_accounting(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_t *j;
	transaction_t *txn;
	handle_t *h;
	int overhead, i;

	/* Separate disks give a clean 2048-block fs_disk for revoke records. */
	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	j = fx->journal;
	overhead = j->j_transaction_overhead_buffers;
	KUNIT_ASSERT_EQ(test, j->j_revoke_records_per_block, 251);

	/* Handle 1: 1 revoke consumes 1 revoke descriptor block (0 -> 1). */
	h = jbd2__journal_start(j, 1, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	txn = h->h_transaction;
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h, 10, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_revokes), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 1);

	/* Handle 2: +250 revokes -> 251 total, still 1 descriptor block. */
	h = jbd2__journal_start(j, 0, 0, 250, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	for (i = 0; i < 250; i++)
		KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h, 11 + i, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_revokes), 251);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 1);

	/* Handle 3: +1 revoke -> 252 total, crosses into 2nd descriptor blk. */
	h = jbd2__journal_start(j, 0, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h, 261, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_revokes), 252);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 2);

	/* Handle 4: 0 revokes used returns all credits. */
	h = jbd2__journal_start(j, 1, 0, 5, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_revokes), 252);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 2);

	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
}

struct tx_sync_cb_state {
	struct completion done;
	tid_t tid;
	bool sync_commit;
};

static void tx_sync_commit_cb(journal_t *journal, transaction_t *txn)
{
	struct tx_sync_cb_state *st = journal->j_private;

	st->tid = txn->t_tid;
	st->sync_commit = txn->t_synchronous_commit;
	complete(&st->done);
}

static void test_tx_stop_sync_pf_memalloc_and_expired(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct tx_sync_cb_state *st;
	void *old_priv;
	void (*old_cb)(journal_t *journal, transaction_t *txn);
	journal_t *j;
	handle_t *h;
	tid_t tid;
	unsigned int pflags;
	bool hit;
	int sync_flag;

	fx = tx_fx_open_load(test, 10);
	j = fx->journal;
	j->j_max_batch_time = 0;

	/* 1. Normal h_sync = 1 sets t_synchronous_commit and waits. */
	st = jbd2_test_fx_zalloc(fx, sizeof(*st));
	init_completion(&st->done);
	old_priv = j->j_private;
	old_cb = j->j_commit_callback;
	j->j_private = st;
	j->j_commit_callback = tx_sync_commit_cb;

	h = jbd2_journal_start(j, 1);
	if (IS_ERR(h)) {
		j->j_commit_callback = old_cb;
		j->j_private = old_priv;
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	tid = h->h_transaction->t_tid;
	h->h_sync = 1;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&st->done, 2 * HZ),
			0UL);
	KUNIT_ASSERT_TRUE(test, jbd2_test_wait_commit_idle(j, 2 * HZ));
	j->j_commit_callback = old_cb;
	j->j_private = old_priv;

	KUNIT_EXPECT_EQ(test, st->tid, tid);
	KUNIT_EXPECT_TRUE(test, st->sync_commit);
	KUNIT_EXPECT_NE(test, jbd2_transaction_committed(j, tid), 0);

	/*
	 * 2. h_sync = 1 under PF_MEMALLOC sets t_synchronous_commit and starts
	 *    the commit without waiting for completion.
	 */
	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	tid = h->h_transaction->t_tid;
	h->h_sync = 1;
	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);

	pflags = memalloc_noreclaim_save();
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	memalloc_noreclaim_restore(pflags);

	hit = jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ);
	KUNIT_EXPECT_TRUE(test, hit);
	sync_flag = -1;
	if (hit) {
		read_lock(&j->j_state_lock);
		if (j->j_committing_transaction)
			sync_flag = j->j_committing_transaction->t_synchronous_commit;
		read_unlock(&j->j_state_lock);
		KUNIT_EXPECT_EQ(test, sync_flag, 1);
		KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(j, tid), 0);
	}
	jbd2_test_gate_release(fx->j_disk);
	if (hit)
		KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(j, tid), 0);

	/*
	 * 3. Non-sync handle with expired t_expires <= jiffies starts commit
	 *    without waiting and leaves t_synchronous_commit == 0.
	 */
	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	tid = h->h_transaction->t_tid;
	h->h_transaction->t_expires = jiffies - 1;
	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	hit = jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ);
	KUNIT_EXPECT_TRUE(test, hit);
	sync_flag = -1;
	if (hit) {
		read_lock(&j->j_state_lock);
		if (j->j_committing_transaction)
			sync_flag = j->j_committing_transaction->t_synchronous_commit;
		read_unlock(&j->j_state_lock);
		KUNIT_EXPECT_EQ(test, sync_flag, 0);
		KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(j, tid), 0);
	}
	jbd2_test_gate_release(fx->j_disk);
	if (hit)
		KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(j, tid), 0);
}

static void test_tx_stop_aborted_handle(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/* Handle-only abort returns -EIO on stop without aborting journal. */
	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	jbd2_journal_abort_handle(h);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
	KUNIT_EXPECT_NULL(test, current->journal_info);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));

	/* Journal-level abort while handle is open also returns -EIO. */
	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	jbd2_journal_abort(j, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
	KUNIT_EXPECT_NULL(test, current->journal_info);
}

static void test_tx_stop_aborted_sync_handle(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;

	jbd2_test_known_bug(test,
			    "jbd2_journal_stop() overwrites aborted-handle -EIO for h_sync handles");

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	j->j_max_batch_time = 0;

	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	h->h_sync = 1;
	jbd2_journal_abort_handle(h);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));
}

static void test_tx_stop_batching_disabled_and_same_pid(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;
	ktime_t t0;
	s64 elapsed_ns;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/* 1. j_max_batch_time == 0 disables batching completely. */
	j->j_last_sync_writer = 0;
	j->j_min_batch_time = 1000000;
	j->j_max_batch_time = 0;

	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	h->h_sync = 1;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, j->j_last_sync_writer, (pid_t)0);

	/*
	 * 2. With j_max_batch_time > 0, j_min_batch_time == 0, and
	 *    j_average_commit_time == 0, the batching block runs with
	 *    commit_time == 0 (no sleep) and records j_last_sync_writer = pid.
	 */
	write_lock(&j->j_state_lock);
	j->j_average_commit_time = 0;
	write_unlock(&j->j_state_lock);
	j->j_min_batch_time = 0;
	j->j_max_batch_time = 500000;

	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	h->h_sync = 1;
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, j->j_last_sync_writer, current->pid);

	/*
	 * 3. A second sync handle from the same pid skips batching entirely
	 *    even with a 2-second minimum batch time configured.
	 */
	j->j_min_batch_time = 2000000;
	j->j_max_batch_time = 2000000;

	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	h->h_sync = 1;
	t0 = ktime_get();
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	elapsed_ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	KUNIT_EXPECT_LT(test, elapsed_ns, 500000000LL);
	KUNIT_EXPECT_EQ(test, j->j_last_sync_writer, current->pid);
}

/* -------------------------------------------------------------------------
 * 2. Extend, restart & transaction barrier (single-thread)
 */

static void test_tx_extend_credits_and_revoke_rounding(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn;
	handle_t *h;
	int overhead, rem;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	overhead = j->j_transaction_overhead_buffers;
	KUNIT_ASSERT_EQ(test, j->j_revoke_records_per_block, 251);

	/* Start with 2 buffer credits + 1 revoke -> 3 total credits. */
	h = jbd2__journal_start(j, 2, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	txn = h->h_transaction;
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 3);

	/* Extend revokes 1 -> 251 (stays in 1st revoke block, +0 revoke blk). */
	KUNIT_EXPECT_EQ(test, jbd2_journal_extend(h, 2, 250), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 5);
	KUNIT_EXPECT_EQ(test, h->h_requested_credits, 5U);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits, 251);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits_requested, 251);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 5);

	/* Extend revokes 251 -> 252 (crosses into 2nd block, +1 revoke blk). */
	KUNIT_EXPECT_EQ(test, jbd2_journal_extend(h, 1, 1), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 7);
	KUNIT_EXPECT_EQ(test, h->h_requested_credits, 7U);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits, 252);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits_requested, 252);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 7);

	/* Exceeding j_max_transaction_buffers returns 1 and rolls back. */
	rem = j->j_max_transaction_buffers -
	      atomic_read(&txn->t_outstanding_credits);
	KUNIT_EXPECT_EQ(test, jbd2_journal_extend(h, rem + 1, 0), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			overhead + 7);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 7);
	KUNIT_EXPECT_EQ(test, h->h_requested_credits, 7U);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits, 252);
	KUNIT_EXPECT_EQ(test, h->h_revoke_credits_requested, 252);

	/* Exact boundary succeeds. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_extend(h, rem, 0), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			j->j_max_transaction_buffers);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
}

static void test_tx_extend_not_running_and_aborted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn;
	handle_t *h;
	int before, ret;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	h = jbd2_journal_start(j, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	txn = h->h_transaction;
	before = atomic_read(&txn->t_outstanding_credits);

	/* Non-T_RUNNING transaction rejects extend with 1. */
	write_lock(&j->j_state_lock);
	txn->t_state = T_LOCKED;
	write_unlock(&j->j_state_lock);

	ret = jbd2_journal_extend(h, 1, 0);

	write_lock(&j->j_state_lock);
	txn->t_state = T_RUNNING;
	write_unlock(&j->j_state_lock);

	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits), before);

	/* Aborted handle rejects extend with -EROFS. */
	jbd2_journal_abort_handle(h);
	KUNIT_EXPECT_EQ(test, jbd2_journal_extend(h, 1, 0), -EROFS);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 2);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
}

static void test_tx_restart_basic_and_aborted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh;
	handle_t *h, *rsv;
	int max_user, err;

	fx = tx_fx_open_load(test, 10);
	j = fx->journal;
	max_user = j->j_max_transaction_buffers -
		   j->j_transaction_overhead_buffers;
	KUNIT_ASSERT_EQ(test, j->j_revoke_records_per_block, 251);
	KUNIT_ASSERT_GT(test, max_user, 16);

	/*
	 * Start on TID 11 with a reserved handle and dirty one block so TID 11
	 * retains 1 used credit after stop_this_handle().
	 */
	h = jbd2__journal_start(j, 4, 3, 0, GFP_NOFS, 5, 99);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, h->h_transaction->t_tid, 11U);
	rsv = h->h_rsv_handle;
	KUNIT_EXPECT_NOT_NULL(test, rsv);

	bh = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	if (!bh) {
		KUNIT_FAIL(test, "__getblk failed");
		jbd2_journal_stop(h);
		return;
	}
	set_buffer_uptodate(bh);
	err = jbd2_journal_get_write_access(h, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err)
		KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh), 0);
	brelse(bh);

	/*
	 * Requesting (max_user - 5) blocks + 252 revokes (+2 revoke blocks) +
	 * 3 preserved reserved blocks == max_user cannot fit alongside the
	 * 1 dirty block still on TID 11, guaranteeing a join on TID 12 even on
	 * uniprocessor UML.
	 */
	err = jbd2__journal_restart(h, max_user - 5, 252, GFP_NOFS);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		KUNIT_EXPECT_EQ(test, h->h_transaction->t_tid, 12U);
		KUNIT_EXPECT_NE(test, tid_geq(j->j_commit_request, 11U), 0);
		KUNIT_EXPECT_PTR_EQ(test, h->h_rsv_handle, rsv);
		KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 3);
		KUNIT_EXPECT_EQ(test, h->h_total_credits, max_user - 3);
		KUNIT_EXPECT_EQ(test, h->h_requested_credits,
				(unsigned int)(max_user - 3));
		KUNIT_EXPECT_EQ(test, h->h_revoke_credits, 252);
		KUNIT_EXPECT_EQ(test, h->h_revoke_credits_requested, 252);
		KUNIT_EXPECT_PTR_EQ(test, current->journal_info, h);

		/* Aborted handle restart returns 0 without taking action. */
		jbd2_journal_abort_handle(h);
		KUNIT_EXPECT_EQ(test, jbd2_journal_restart(h, 2), 0);
		KUNIT_EXPECT_EQ(test, h->h_transaction->t_tid, 12U);
		KUNIT_EXPECT_EQ(test, h->h_total_credits, max_user - 3);
	}

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), err ? 0 : -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(j, 11U), 0);
}

static void test_tx_restart_failed_detached_stop(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;
	int max_user, err;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	max_user = j->j_max_transaction_buffers -
		   j->j_transaction_overhead_buffers;

	h = jbd2__journal_start(j, 2, 3, 0, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));

	/*
	 * Failing start_this_handle() inside jbd2__journal_restart() leaves a
	 * detached handle (h_transaction == NULL) that jbd2_journal_stop()
	 * must free cleanly along with h_rsv_handle.
	 */
	kunit_warning_suppress(test) {
		err = jbd2__journal_restart(h, max_user + 1, 0, GFP_NOFS);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_EQ(test, err, -ENOSPC);
	KUNIT_EXPECT_NULL(test, h->h_transaction);
	KUNIT_EXPECT_NULL(test, current->journal_info);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_reserved_credits), 0);
}

static void test_tx_restart_failed_stop_preserves_nofs(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;
	unsigned int saved_nofs;
	int max_user, err;

	jbd2_test_known_bug(test,
			    "jbd2_journal_stop() double-restores memalloc_nofs on detached handle after failed restart");

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;
	max_user = j->j_max_transaction_buffers -
		   j->j_transaction_overhead_buffers;
	KUNIT_ASSERT_EQ(test, current->flags & PF_MEMALLOC_NOFS, 0U);

	h = jbd2_journal_start(j, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));

	kunit_warning_suppress(test) {
		err = jbd2__journal_restart(h, max_user + 1, 0, GFP_NOFS);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_EQ(test, err, -ENOSPC);
	KUNIT_EXPECT_NULL(test, h->h_transaction);
	KUNIT_EXPECT_EQ(test, current->flags & PF_MEMALLOC_NOFS, 0U);

	/*
	 * Enter a fresh NOFS scope before freeing the detached handle; stop
	 * must not restore handle->saved_alloc_context a second time.
	 */
	saved_nofs = memalloc_nofs_save();
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_NE(test, current->flags & PF_MEMALLOC_NOFS, 0U);
	memalloc_nofs_restore(saved_nofs);
	KUNIT_EXPECT_EQ(test, current->flags & PF_MEMALLOC_NOFS, 0U);
}

static void test_tx_barrier_lock_unlock_and_wait_updates(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;

	/* jbd2_journal_free_transaction() safely ignores NULL/ZERO_SIZE_PTR. */
	jbd2_journal_free_transaction(NULL);
	jbd2_journal_free_transaction(ZERO_SIZE_PTR);

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/* jbd2_journal_wait_updates() returns immediately with no running txn. */
	KUNIT_EXPECT_NULL(test, j->j_running_transaction);
	write_lock(&j->j_state_lock);
	jbd2_journal_wait_updates(j);
	write_unlock(&j->j_state_lock);

	/* Create an idle running transaction (t_updates == 0) and test again. */
	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_NOT_NULL(test, j->j_running_transaction);
	KUNIT_EXPECT_EQ(test, atomic_read(&j->j_running_transaction->t_updates),
			0);

	write_lock(&j->j_state_lock);
	jbd2_journal_wait_updates(j);
	write_unlock(&j->j_state_lock);

	/* Lock and unlock updates on the same thread (lockdep-safe). */
	KUNIT_EXPECT_EQ(test, j->j_barrier_count, 0);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&j->j_barrier));

	jbd2_journal_lock_updates(j);
	KUNIT_EXPECT_EQ(test, j->j_barrier_count, 1);
	KUNIT_EXPECT_TRUE(test, mutex_is_locked(&j->j_barrier));
	jbd2_journal_unlock_updates(j);

	KUNIT_EXPECT_EQ(test, j->j_barrier_count, 0);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&j->j_barrier));

	/* Normal handle start succeeds again once the barrier is released. */
	h = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
}

/* -------------------------------------------------------------------------
 * 3. Write, create, undo access, triggers & dirty metadata (single-thread)
 */

static void test_tx_get_write_access_basic_and_fastpath(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	handle_t *h;
	struct buffer_head *bh1, *bh2, *bh3;
	struct journal_head *jh;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	bh1 = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	bh2 = __getblk(fx->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	bh3 = __getblk(fx->fs_disk->bdev, 12, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh1);
	KUNIT_ASSERT_NOT_NULL(test, bh2);
	KUNIT_ASSERT_NOT_NULL(test, bh3);

	set_buffer_uptodate(bh1);
	clear_buffer_dirty(bh1);
	set_buffer_uptodate(bh2);
	mark_buffer_dirty(bh2);
	set_buffer_uptodate(bh3);
	clear_buffer_dirty(bh3);

	h = jbd2__journal_start(j, 4, 0, 2, GFP_NOFS, 0, 0);
	if (IS_ERR(h)) {
		brelse(bh1);
		brelse(bh2);
		brelse(bh3);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(h));
	}

	/* 1. Unjournaled clean buffer moves to BJ_Reserved. */
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh1));
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh1), 0);
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh1));
	if (buffer_jbd(bh1)) {
		jh = bh2jh(bh1);
		KUNIT_EXPECT_PTR_EQ(test, jh->b_transaction, h->h_transaction);
		KUNIT_EXPECT_EQ(test, jh->b_jlist, (unsigned int)BJ_Reserved);
		KUNIT_EXPECT_EQ(test, jh->b_modified, 0U);
	}
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh1));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh1));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh1));
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh1));

	/* 2. Second call hits lockless fastpath jbd2_write_access_granted(). */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh1), 0);
	if (buffer_jbd(bh1))
		KUNIT_EXPECT_EQ(test, bh2jh(bh1)->b_jlist,
				(unsigned int)BJ_Reserved);

	/*
	 * Setting BH_Dirty on an already-journaled buffer bypasses fastpath
	 * and exercises do_get_write_access()'s BH_Dirty -> BH_JBDDirty path.
	 */
	mark_buffer_dirty(bh1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh1), 0);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh1));
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh1));

	/* 3. Unjournaled dirty buffer converts BH_Dirty -> BH_JBDDirty. */
	KUNIT_EXPECT_TRUE(test, buffer_dirty(bh2));
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh2), 0);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh2));
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh2));
	if (buffer_jbd(bh2)) {
		KUNIT_EXPECT_PTR_EQ(test, bh2jh(bh2)->b_transaction,
				    h->h_transaction);
		KUNIT_EXPECT_EQ(test, bh2jh(bh2)->b_jlist,
				(unsigned int)BJ_Reserved);
	}

	/* 4. Pending revoke on bh3 is cancelled by get_write_access(). */
	get_bh(bh3);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h, 12, bh3), 0);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh3));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh3));

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh3), 0);
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh3));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh3));

	/* Re-revoking succeeds only because the prior revoke was cancelled. */
	get_bh(bh3);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h, 12, bh3), 0);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh3));

	brelse(bh1);
	brelse(bh2);
	brelse(bh3);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
}

static void test_tx_get_write_access_errors_and_corrupt_states(struct kunit *test)
{
	struct jbd2_test_fx *fx1, *fx2, *fx3;
	transaction_t *dummy;
	struct buffer_head *bh;
	struct journal_head *jh;
	handle_t *h;
	int err;

	dummy = kunit_kzalloc(test, sizeof(*dummy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy);

	/* 1. Aborted handle -> -EROFS; j_fs_dev writeback error -> -EIO + abort. */
	fx1 = tx_fx_open_load(test, 1);
	bh = __getblk(fx1->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	h = jbd2_journal_start(fx1->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jbd2_journal_abort_handle(h);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh), -EROFS);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	h = jbd2_journal_start(fx1->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	mapping_set_error(fx1->journal->j_fs_dev->bd_mapping, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh), -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx1->journal));
	KUNIT_EXPECT_EQ(test, fx1->journal->j_errno, -EIO);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 2. Corrupt state: b_transaction == NULL && b_next_transaction != NULL. */
	fx2 = tx_fx_open_load(test, 1);
	bh = __getblk(fx2->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	clear_buffer_dirty(bh);

	h = jbd2_journal_start(fx2->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jh = jbd2_journal_add_journal_head(bh);
	spin_lock(&jh->b_state_lock);
	jh->b_next_transaction = dummy;
	spin_unlock(&jh->b_state_lock);

	kunit_warning_suppress(test) {
		err = jbd2_journal_get_write_access(h, bh);
	}

	spin_lock(&jh->b_state_lock);
	jh->b_next_transaction = NULL;
	spin_unlock(&jh->b_state_lock);
	jbd2_journal_put_journal_head(jh);
	brelse(bh);

	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx2->journal));
	KUNIT_EXPECT_EQ(test, fx2->journal->j_errno, -EINVAL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 3. Corrupt state: stale non-committing b_transaction. */
	fx3 = tx_fx_open_load(test, 1);
	bh = __getblk(fx3->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	clear_buffer_dirty(bh);

	h = jbd2_journal_start(fx3->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jh = jbd2_journal_add_journal_head(bh);
	spin_lock(&jh->b_state_lock);
	jh->b_transaction = dummy;
	spin_unlock(&jh->b_state_lock);

	kunit_warning_suppress(test) {
		err = jbd2_journal_get_write_access(h, bh);
	}

	spin_lock(&jh->b_state_lock);
	jh->b_transaction = NULL;
	spin_unlock(&jh->b_state_lock);
	jbd2_journal_put_journal_head(jh);
	brelse(bh);

	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx3->journal));
	KUNIT_EXPECT_EQ(test, fx3->journal->j_errno, -EINVAL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
}

static void test_tx_get_create_access(struct kunit *test)
{
	struct jbd2_test_fx *fx1, *fx2, *fx3;
	transaction_t *dummy;
	struct buffer_head *bh;
	struct journal_head *jh;
	handle_t *h;
	int err;

	dummy = kunit_kzalloc(test, sizeof(*dummy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy);

	/* 1. Locked unjournaled dirty buffer with pending revoke. */
	fx1 = tx_fx_open_load(test, 1);
	bh = __getblk(fx1->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	set_buffer_uptodate(bh);

	h = jbd2__journal_start(fx1->journal, 2, 0, 2, GFP_NOFS, 0, 0);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(h));
	}

	get_bh(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h, 10, bh), 0);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh));

	mark_buffer_dirty(bh);
	lock_buffer(bh);
	err = jbd2_journal_get_create_access(h, bh);
	unlock_buffer(bh);

	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh));
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh));
	if (buffer_jbd(bh)) {
		KUNIT_EXPECT_PTR_EQ(test, bh2jh(bh)->b_transaction,
				    h->h_transaction);
		KUNIT_EXPECT_EQ(test, bh2jh(bh)->b_jlist,
				(unsigned int)BJ_Reserved);
		KUNIT_EXPECT_EQ(test, bh2jh(bh)->b_modified, 0U);
	}

	/* Re-calling get_create_access on same transaction succeeds. */
	lock_buffer(bh);
	err = jbd2_journal_get_create_access(h, bh);
	unlock_buffer(bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/* 2. Aborted handle returns -EROFS and detaches temporary jh. */
	bh = __getblk(fx1->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	h = jbd2_journal_start(fx1->journal, 1);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jbd2_journal_abort_handle(h);
	lock_buffer(bh);
	err = jbd2_journal_get_create_access(h, bh);
	unlock_buffer(bh);
	KUNIT_EXPECT_EQ(test, err, -EROFS);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 3. Unlocked buffer hits WARN_ON_ONCE and aborts with -EINVAL. */
	fx2 = tx_fx_open_load(test, 1);
	bh = __getblk(fx2->fs_disk->bdev, 12, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	KUNIT_EXPECT_FALSE(test, buffer_locked(bh));

	h = jbd2_journal_start(fx2->journal, 1);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	kunit_warning_suppress(test) {
		err = jbd2_journal_get_create_access(h, bh);
	}
	brelse(bh);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx2->journal));
	KUNIT_EXPECT_EQ(test, fx2->journal->j_errno, -EINVAL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 4. Foreign b_transaction aborts journal with -EROFS. */
	fx3 = tx_fx_open_load(test, 1);
	bh = __getblk(fx3->fs_disk->bdev, 13, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	h = jbd2_journal_start(fx3->journal, 1);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jh = jbd2_journal_add_journal_head(bh);
	spin_lock(&jh->b_state_lock);
	jh->b_transaction = dummy;
	jh->b_jlist = BJ_Metadata;
	spin_unlock(&jh->b_state_lock);

	lock_buffer(bh);
	err = jbd2_journal_get_create_access(h, bh);
	unlock_buffer(bh);

	spin_lock(&jh->b_state_lock);
	jh->b_transaction = NULL;
	jh->b_jlist = BJ_None;
	spin_unlock(&jh->b_state_lock);
	jbd2_journal_put_journal_head(jh);
	brelse(bh);

	KUNIT_EXPECT_EQ(test, err, -EROFS);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx3->journal));
	KUNIT_EXPECT_EQ(test, fx3->journal->j_errno, -EROFS);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
}

static void test_tx_get_undo_access(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh1, *bh2;
	handle_t *h;
	char *snap_ptr;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	bh1 = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	bh2 = __getblk(fx->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh1);
	KUNIT_ASSERT_NOT_NULL(test, bh2);

	/* 1. Aborted handle -> -EROFS. */
	h = jbd2_journal_start(j, 2);
	if (IS_ERR(h)) {
		brelse(bh1);
		brelse(bh2);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jbd2_journal_abort_handle(h);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_undo_access(h, bh1), -EROFS);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 2. Undo snapshots b_committed_data and preserves it across writes. */
	memset(bh1->b_data, 0x3a, JBD2_TEST_DEFAULT_BLKSIZE);
	set_buffer_uptodate(bh1);
	memset(bh2->b_data, 0x55, JBD2_TEST_DEFAULT_BLKSIZE);
	set_buffer_uptodate(bh2);

	h = jbd2_journal_start(j, 2);
	if (IS_ERR(h)) {
		brelse(bh1);
		brelse(bh2);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_undo_access(h, bh1), 0);
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh1));
	snap_ptr = buffer_jbd(bh1) ? bh2jh(bh1)->b_committed_data : NULL;
	KUNIT_EXPECT_NOT_NULL(test, snap_ptr);
	if (snap_ptr) {
		KUNIT_EXPECT_EQ(test, (u8)snap_ptr[0], (u8)0x3a);
		KUNIT_EXPECT_EQ(test, (u8)snap_ptr[1023], (u8)0x3a);
	}

	/* Mutating bh->b_data must not alter b_committed_data. */
	memset(bh1->b_data, 0x9f, JBD2_TEST_DEFAULT_BLKSIZE);
	if (snap_ptr) {
		KUNIT_EXPECT_EQ(test, (u8)snap_ptr[0], (u8)0x3a);
		KUNIT_EXPECT_EQ(test, (u8)snap_ptr[1023], (u8)0x3a);
	}

	/* Second undo access hits lockless fastpath and keeps same snapshot. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_undo_access(h, bh1), 0);
	if (buffer_jbd(bh1)) {
		KUNIT_EXPECT_PTR_EQ(test, bh2jh(bh1)->b_committed_data,
				    snap_ptr);
		if (bh2jh(bh1)->b_committed_data)
			KUNIT_EXPECT_EQ(test,
					(u8)bh2jh(bh1)->b_committed_data[0],
					(u8)0x3a);
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh1), 0);

	/*
	 * 3. Calling get_write_access() first leaves b_committed_data NULL;
	 *    get_undo_access() misses fastpath and creates the snapshot.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh2), 0);
	if (buffer_jbd(bh2))
		KUNIT_EXPECT_NULL(test, bh2jh(bh2)->b_committed_data);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_undo_access(h, bh2), 0);
	if (buffer_jbd(bh2)) {
		KUNIT_EXPECT_NOT_NULL(test, bh2jh(bh2)->b_committed_data);
		if (bh2jh(bh2)->b_committed_data)
			KUNIT_EXPECT_EQ(test,
					(u8)bh2jh(bh2)->b_committed_data[0],
					(u8)0x55);
	}

	brelse(bh1);
	brelse(bh2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
}

struct tx_test_trigger {
	struct jbd2_buffer_trigger_type base;
	unsigned int frozen_calls;
	unsigned int abort_calls;
	struct buffer_head *last_bh;
	void *last_data;
	size_t last_size;
};

static void tx_test_frozen_cb(struct jbd2_buffer_trigger_type *type,
			      struct buffer_head *bh, void *mapped_data,
			      size_t size)
{
	struct tx_test_trigger *t = container_of(type, struct tx_test_trigger,
						 base);

	t->frozen_calls++;
	t->last_bh = bh;
	t->last_data = mapped_data;
	t->last_size = size;
}

static void tx_test_abort_cb(struct jbd2_buffer_trigger_type *type,
			     struct buffer_head *bh)
{
	struct tx_test_trigger *t = container_of(type, struct tx_test_trigger,
						 base);

	t->abort_calls++;
	t->last_bh = bh;
}

static void test_tx_triggers_set_clear_and_invoke(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	struct journal_head *jh;
	handle_t *h;
	struct tx_test_trigger trig = {
		.base = {
			.t_frozen = tx_test_frozen_cb,
			.t_abort = tx_test_abort_cb,
		},
	};
	struct jbd2_buffer_trigger_type empty_trig = { 0 };

	fx = tx_fx_open_load(test, 1);
	bh = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	/* WARN_ON_ONCE when called on an unjournaled buffer. */
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));
	kunit_warning_suppress(test) {
		jbd2_journal_set_triggers(bh, &trig.base);
	}
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));

	h = jbd2_journal_start(fx->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh), 0);
	jh = buffer_jbd(bh) ? bh2jh(bh) : NULL;
	KUNIT_EXPECT_NOT_NULL(test, jh);

	if (jh) {
		jbd2_journal_set_triggers(bh, &trig.base);
		KUNIT_EXPECT_PTR_EQ(test, jh->b_triggers, &trig.base);

		jbd2_buffer_frozen_trigger(jh, bh->b_data, jh->b_triggers);
		KUNIT_EXPECT_EQ(test, trig.frozen_calls, 1U);
		KUNIT_EXPECT_PTR_EQ(test, trig.last_bh, bh);
		KUNIT_EXPECT_PTR_EQ(test, trig.last_data, bh->b_data);
		KUNIT_EXPECT_EQ(test, trig.last_size,
				(size_t)JBD2_TEST_DEFAULT_BLKSIZE);

		jbd2_buffer_abort_trigger(jh, jh->b_triggers);
		KUNIT_EXPECT_EQ(test, trig.abort_calls, 1U);
		KUNIT_EXPECT_PTR_EQ(test, trig.last_bh, bh);

		/* NULL trigger struct and NULL callbacks are safe no-ops. */
		jbd2_buffer_frozen_trigger(jh, bh->b_data, NULL);
		jbd2_buffer_abort_trigger(jh, NULL);
		jbd2_buffer_frozen_trigger(jh, bh->b_data, &empty_trig);
		jbd2_buffer_abort_trigger(jh, &empty_trig);
		KUNIT_EXPECT_EQ(test, trig.frozen_calls, 1U);
		KUNIT_EXPECT_EQ(test, trig.abort_calls, 1U);

		/* Clear triggers with NULL. */
		jbd2_journal_set_triggers(bh, NULL);
		KUNIT_EXPECT_NULL(test, jh->b_triggers);
	}

	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
}

static void test_tx_dirty_metadata_basic_idempotent_and_enospc(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn;
	struct buffer_head *bh_nojbd, *bh1, *bh2, *bh3;
	handle_t *h;
	int err;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	bh_nojbd = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	bh1 = __getblk(fx->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	bh2 = __getblk(fx->fs_disk->bdev, 12, JBD2_TEST_DEFAULT_BLKSIZE);
	bh3 = __getblk(fx->fs_disk->bdev, 13, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh_nojbd);
	KUNIT_ASSERT_NOT_NULL(test, bh1);
	KUNIT_ASSERT_NOT_NULL(test, bh2);
	KUNIT_ASSERT_NOT_NULL(test, bh3);
	set_buffer_uptodate(bh1);
	set_buffer_uptodate(bh2);
	set_buffer_uptodate(bh3);

	/* 1. Aborted handle -> -EROFS. */
	h = jbd2_journal_start(j, 1);
	if (IS_ERR(h)) {
		brelse(bh_nojbd);
		brelse(bh1);
		brelse(bh2);
		brelse(bh3);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jbd2_journal_abort_handle(h);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh1), -EROFS);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 2. Without BH_JBD -> -EUCLEAN; first dirty, idempotent 2nd, -ENOSPC. */
	h = jbd2_journal_start(j, 1);
	if (IS_ERR(h)) {
		brelse(bh_nojbd);
		brelse(bh1);
		brelse(bh2);
		brelse(bh3);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	txn = h->h_transaction;

	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_nojbd),
			-EUCLEAN);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 1);

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh1), 0);
	KUNIT_EXPECT_EQ(test, txn->t_nr_buffers, 0);

	/* First dirty_metadata consumes 1 credit and files on BJ_Metadata. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh1), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 0);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh1));
	KUNIT_EXPECT_EQ(test, txn->t_nr_buffers, 1);
	if (buffer_jbd(bh1)) {
		KUNIT_EXPECT_EQ(test, bh2jh(bh1)->b_modified, 1U);
		KUNIT_EXPECT_EQ(test, bh2jh(bh1)->b_jlist,
				(unsigned int)BJ_Metadata);
	}

	/* Second dirty_metadata on the same buffer is idempotent. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh1), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 0);
	KUNIT_EXPECT_EQ(test, txn->t_nr_buffers, 1);

	/* Exhausted credits -> WARN_ON_ONCE + -ENOSPC without aborting. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh2), 0);
	kunit_warning_suppress(test) {
		err = jbd2_journal_dirty_metadata(h, bh2);
	}
	KUNIT_EXPECT_EQ(test, err, -ENOSPC);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 0);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));
	if (buffer_jbd(bh2)) {
		KUNIT_EXPECT_EQ(test, bh2jh(bh2)->b_modified, 0U);
		KUNIT_EXPECT_EQ(test, bh2jh(bh2)->b_jlist,
				(unsigned int)BJ_Reserved);
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/*
	 * 3. Handle with 0 buffer credits and 1 revoke credit still returns
	 *    -ENOSPC (checks jbd2_handle_buffer_credits(), not h_total_credits).
	 */
	h = jbd2__journal_start(j, 0, 0, 1, GFP_NOFS, 0, 0);
	if (!IS_ERR(h)) {
		KUNIT_EXPECT_EQ(test, h->h_total_credits, 1);
		KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 0);
		KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh3), 0);
		kunit_warning_suppress(test) {
			err = jbd2_journal_dirty_metadata(h, bh3);
		}
		KUNIT_EXPECT_EQ(test, err, -ENOSPC);
		KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	} else {
		KUNIT_FAIL(test, "jbd2__journal_start failed: %ld", PTR_ERR(h));
	}

	brelse(bh_nojbd);
	brelse(bh1);
	brelse(bh2);
	brelse(bh3);
}

static void test_tx_dirty_metadata_five_einval_cases(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn, *dummy, *saved_running;
	struct buffer_head *bh1, *bh2, *bh3, *bh4, *bh5;
	struct journal_head *jh;
	char *fake_frozen;
	handle_t *h;
	int err;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	dummy = kunit_kzalloc(test, sizeof(*dummy), GFP_KERNEL);
	fake_frozen = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE,
				    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy);
	KUNIT_ASSERT_NOT_NULL(test, fake_frozen);

	bh1 = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	bh2 = __getblk(fx->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	bh3 = __getblk(fx->fs_disk->bdev, 12, JBD2_TEST_DEFAULT_BLKSIZE);
	bh4 = __getblk(fx->fs_disk->bdev, 13, JBD2_TEST_DEFAULT_BLKSIZE);
	bh5 = __getblk(fx->fs_disk->bdev, 14, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh1);
	KUNIT_ASSERT_NOT_NULL(test, bh2);
	KUNIT_ASSERT_NOT_NULL(test, bh3);
	KUNIT_ASSERT_NOT_NULL(test, bh4);
	KUNIT_ASSERT_NOT_NULL(test, bh5);
	set_buffer_uptodate(bh2);
	set_buffer_uptodate(bh3);
	set_buffer_uptodate(bh5);

	h = jbd2_journal_start(j, 10);
	if (IS_ERR(h)) {
		brelse(bh1);
		brelse(bh2);
		brelse(bh3);
		brelse(bh4);
		brelse(bh5);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	txn = h->h_transaction;

	/*
	 * Case 1 (transaction.c:1549): buffer has BH_JBD but belongs to
	 * neither b_transaction nor b_next_transaction of handle.
	 */
	jh = jbd2_journal_add_journal_head(bh1);
	kunit_warning_suppress(test) {
		err = jbd2_journal_dirty_metadata(h, bh1);
	}
	jbd2_journal_put_journal_head(jh);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));

	/*
	 * Case 2 (transaction.c:1564): b_modified == 1 while buffer is on
	 * our transaction but not on BJ_Metadata.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh2), 0);
	jh = bh2jh(bh2);
	spin_lock(&jh->b_state_lock);
	jh->b_modified = 1;
	spin_unlock(&jh->b_state_lock);

	kunit_warning_suppress(test) {
		err = jbd2_journal_dirty_metadata(h, bh2);
	}

	spin_lock(&jh->b_state_lock);
	jh->b_modified = 0;
	spin_unlock(&jh->b_state_lock);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));

	/*
	 * Case 3 (transaction.c:1615): already on txn BJ_Metadata, entering
	 * slowpath (b_modified == 0), with jh->b_transaction !=
	 * journal->j_running_transaction.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh3), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh3), 0);
	jh = bh2jh(bh3);
	spin_lock(&jh->b_state_lock);
	jh->b_modified = 0;
	spin_unlock(&jh->b_state_lock);

	write_lock(&j->j_state_lock);
	saved_running = j->j_running_transaction;
	j->j_running_transaction = NULL;
	write_unlock(&j->j_state_lock);

	err = jbd2_journal_dirty_metadata(h, bh3);

	write_lock(&j->j_state_lock);
	j->j_running_transaction = saved_running;
	write_unlock(&j->j_state_lock);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));

	/*
	 * Case 4 (transaction.c:1642): b_next_transaction == txn while
	 * b_transaction != txn and b_transaction != j_committing_transaction.
	 * Triggers unconditional WARN_ON(1).
	 */
	jh = jbd2_journal_add_journal_head(bh4);
	spin_lock(&jh->b_state_lock);
	jh->b_transaction = dummy;
	jh->b_next_transaction = txn;
	jh->b_modified = 0;
	spin_unlock(&jh->b_state_lock);

	kunit_warning_suppress(test) {
		err = jbd2_journal_dirty_metadata(h, bh4);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}

	spin_lock(&jh->b_state_lock);
	jh->b_transaction = NULL;
	jh->b_next_transaction = NULL;
	jh->b_modified = 0;
	clear_buffer_jbddirty(bh4);
	spin_unlock(&jh->b_state_lock);
	jbd2_journal_put_journal_head(jh);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));

	/*
	 * Case 5 (transaction.c:1669): b_transaction == txn on BJ_Reserved
	 * with unexpected non-NULL b_frozen_data.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh5), 0);
	jh = bh2jh(bh5);
	spin_lock(&jh->b_state_lock);
	jh->b_frozen_data = fake_frozen;
	spin_unlock(&jh->b_state_lock);

	kunit_warning_suppress(test) {
		err = jbd2_journal_dirty_metadata(h, bh5);
	}

	spin_lock(&jh->b_state_lock);
	jh->b_frozen_data = NULL;
	jh->b_modified = 0;
	clear_buffer_jbddirty(bh5);
	spin_unlock(&jh->b_state_lock);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_EQ(test, jh->b_jlist, (unsigned int)BJ_Reserved);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(j));

	brelse(bh1);
	brelse(bh2);
	brelse(bh3);
	brelse(bh4);
	brelse(bh5);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
}

/* -------------------------------------------------------------------------
 * 4. Forget & buffer filing primitives (single-thread)
 */

static void test_tx_forget_unjournaled_and_running(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn;
	struct buffer_head *bh_un, *bh_unmod, *bh_mod, *bh_cp, *bh_det;
	struct journal_head *jh_det;
	handle_t *h;
	int count_before;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/* Seed block 13 onto a checkpoint list before starting our handle. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 13, 0x13), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(j), 0);

	bh_un = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	bh_unmod = __getblk(fx->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	bh_mod = __getblk(fx->fs_disk->bdev, 12, JBD2_TEST_DEFAULT_BLKSIZE);
	bh_cp = __getblk(fx->fs_disk->bdev, 13, JBD2_TEST_DEFAULT_BLKSIZE);
	bh_det = __getblk(fx->fs_disk->bdev, 14, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh_un);
	KUNIT_ASSERT_NOT_NULL(test, bh_unmod);
	KUNIT_ASSERT_NOT_NULL(test, bh_mod);
	KUNIT_ASSERT_NOT_NULL(test, bh_cp);
	KUNIT_ASSERT_NOT_NULL(test, bh_det);

	set_buffer_uptodate(bh_un);
	mark_buffer_dirty(bh_un);
	set_buffer_uptodate(bh_unmod);
	set_buffer_uptodate(bh_mod);

	h = jbd2_journal_start(j, 4);
	if (IS_ERR(h)) {
		brelse(bh_un);
		brelse(bh_unmod);
		brelse(bh_mod);
		brelse(bh_cp);
		brelse(bh_det);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	txn = h->h_transaction;

	/* 1. Unjournaled buffer calls __bforget(): clears dirty, drops 1 ref. */
	get_bh(bh_un);
	count_before = atomic_read(&bh_un->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_un), 0);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_un));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_un->b_count), count_before - 1);

	/*
	 * 2. Running txn without checkpoint, b_modified == 0: unfiles, detaches
	 *    jh (-1 BH_JBD ref, -1 caller ref), does NOT refund credit.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_unmod), 0);
	get_bh(bh_unmod);
	count_before = atomic_read(&bh_unmod->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_unmod), 0);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_unmod));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_unmod));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh_unmod));
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 4);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_unmod->b_count),
			count_before - 2);

	/*
	 * 3. Running txn without checkpoint, b_modified == 1: unfiles, clears
	 *    dirty, detaches jh, and refunds 1 credit.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_mod), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_mod), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 3);
	KUNIT_EXPECT_EQ(test, txn->t_nr_buffers, 1);

	get_bh(bh_mod);
	count_before = atomic_read(&bh_mod->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_mod), 0);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_mod));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_mod));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh_mod));
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 4);
	KUNIT_EXPECT_EQ(test, txn->t_nr_buffers, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_mod->b_count), count_before - 2);

	/*
	 * 4. Running txn WITH checkpoint: refiles to BJ_Forget, refunds credit,
	 *    keeps BH_JBD and b_cp_transaction, drops caller's 1 ref.
	 */
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh_cp));
	if (buffer_jbd(bh_cp))
		KUNIT_EXPECT_NOT_NULL(test, bh2jh(bh_cp)->b_cp_transaction);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_cp), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_cp), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 3);

	get_bh(bh_cp);
	count_before = atomic_read(&bh_cp->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_cp), 0);
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 4);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_cp));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh_cp));
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh_cp));
	if (buffer_jbd(bh_cp)) {
		KUNIT_EXPECT_PTR_EQ(test, bh2jh(bh_cp)->b_transaction, txn);
		KUNIT_EXPECT_EQ(test, bh2jh(bh_cp)->b_jlist,
				(unsigned int)BJ_Forget);
		KUNIT_EXPECT_NOT_NULL(test, bh2jh(bh_cp)->b_cp_transaction);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_cp->b_count), count_before - 1);

	/* 5. Detached jh with !b_transaction && !b_cp_transaction drops 1 ref. */
	jh_det = jbd2_journal_add_journal_head(bh_det);
	get_bh(bh_det);
	count_before = atomic_read(&bh_det->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_det), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_det->b_count), count_before - 1);
	jbd2_journal_put_journal_head(jh_det);

	brelse(bh_un);
	brelse(bh_unmod);
	brelse(bh_mod);
	brelse(bh_cp);
	brelse(bh_det);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
}

static void test_tx_forget_checkpoint_only(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh_clean, *bh_dirty;
	handle_t *h;
	int count_before;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/* Commit blocks 14 and 15 so both sit on a checkpoint list. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 14, 0x14), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 15, 0x15), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(j), 0);

	bh_clean = __getblk(fx->fs_disk->bdev, 14, JBD2_TEST_DEFAULT_BLKSIZE);
	bh_dirty = __getblk(fx->fs_disk->bdev, 15, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh_clean);
	KUNIT_ASSERT_NOT_NULL(test, bh_dirty);

	/* Flush bh_clean to disk so it is checkpoint-only and clean. */
	KUNIT_EXPECT_EQ(test, sync_dirty_buffer(bh_clean), 0);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_clean));
	KUNIT_EXPECT_TRUE(test, buffer_dirty(bh_dirty));

	h = jbd2_journal_start(j, 2);
	if (IS_ERR(h)) {
		brelse(bh_clean);
		brelse(bh_dirty);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}

	/*
	 * 1. Clean checkpoint-only buffer: removed via try_remove_checkpoint(),
	 *    BH_JBD cleared (-1 caller ref, -1 BH_JBD ref).
	 */
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh_clean));
	if (buffer_jbd(bh_clean)) {
		KUNIT_EXPECT_NULL(test, bh2jh(bh_clean)->b_transaction);
		KUNIT_EXPECT_NOT_NULL(test, bh2jh(bh_clean)->b_cp_transaction);
	}
	get_bh(bh_clean);
	count_before = atomic_read(&bh_clean->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_clean), 0);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_clean));
	KUNIT_EXPECT_EQ(test, h->h_total_credits, 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_clean->b_count),
			count_before - 2);

	/*
	 * 2. Dirty checkpoint-only buffer: clears BH_Dirty, files on BJ_Forget
	 *    of the running txn, drops caller's 1 ref.
	 */
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh_dirty));
	if (buffer_jbd(bh_dirty)) {
		KUNIT_EXPECT_NULL(test, bh2jh(bh_dirty)->b_transaction);
		KUNIT_EXPECT_NOT_NULL(test, bh2jh(bh_dirty)->b_cp_transaction);
	}
	get_bh(bh_dirty);
	count_before = atomic_read(&bh_dirty->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh_dirty), 0);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_dirty));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh_dirty));
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh_dirty));
	if (buffer_jbd(bh_dirty)) {
		KUNIT_EXPECT_PTR_EQ(test, bh2jh(bh_dirty)->b_transaction,
				    h->h_transaction);
		KUNIT_EXPECT_EQ(test, bh2jh(bh_dirty)->b_jlist,
				(unsigned int)BJ_Forget);
		KUNIT_EXPECT_NOT_NULL(test, bh2jh(bh_dirty)->b_cp_transaction);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_dirty->b_count),
			count_before - 1);

	brelse(bh_clean);
	brelse(bh_dirty);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(j), 0);
}

static void test_tx_forget_errors(struct kunit *test)
{
	struct jbd2_test_fx *fx1, *fx2, *fx3;
	transaction_t *dummy;
	char *fake_frozen;
	struct buffer_head *bh;
	struct journal_head *jh;
	handle_t *h;
	int count_before, err;

	dummy = kunit_kzalloc(test, sizeof(*dummy), GFP_KERNEL);
	fake_frozen = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE,
				    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy);
	KUNIT_ASSERT_NOT_NULL(test, fake_frozen);

	/* 1. Buffer with b_committed_data -> -EIO (no abort), drops 1 ref. */
	fx1 = tx_fx_open_load(test, 1);
	bh = __getblk(fx1->fs_disk->bdev, 16, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	set_buffer_uptodate(bh);

	h = jbd2_journal_start(fx1->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_undo_access(h, bh), 0);
	get_bh(bh);
	count_before = atomic_read(&bh->b_count);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bh), -EIO);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx1->journal));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), count_before - 1);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/* 2. Mismatched b_transaction -> WARN_ON_ONCE, -EINVAL, abort, -1 ref. */
	fx2 = tx_fx_open_load(test, 1);
	bh = __getblk(fx2->fs_disk->bdev, 17, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	h = jbd2_journal_start(fx2->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jh = jbd2_journal_add_journal_head(bh);
	spin_lock(&jh->b_state_lock);
	jh->b_transaction = dummy;
	spin_unlock(&jh->b_state_lock);

	get_bh(bh);
	count_before = atomic_read(&bh->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_forget(h, bh);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), count_before - 1);

	spin_lock(&jh->b_state_lock);
	jh->b_transaction = NULL;
	spin_unlock(&jh->b_state_lock);
	jbd2_journal_put_journal_head(jh);

	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx2->journal));
	KUNIT_EXPECT_EQ(test, fx2->journal->j_errno, -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), count_before - 2);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);

	/* 3. Running txn buffer with b_frozen_data -> WARN_ON_ONCE, -EINVAL. */
	fx3 = tx_fx_open_load(test, 1);
	bh = __getblk(fx3->fs_disk->bdev, 18, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	set_buffer_uptodate(bh);

	h = jbd2_journal_start(fx3->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh), 0);
	jh = bh2jh(bh);
	spin_lock(&jh->b_state_lock);
	jh->b_frozen_data = fake_frozen;
	spin_unlock(&jh->b_state_lock);

	get_bh(bh);
	count_before = atomic_read(&bh->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_forget(h, bh);
	}

	spin_lock(&jh->b_state_lock);
	jh->b_frozen_data = NULL;
	spin_unlock(&jh->b_state_lock);

	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx3->journal));
	KUNIT_EXPECT_EQ(test, fx3->journal->j_errno, -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), count_before - 1);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
}

static void test_tx_forget_aborted_handle_drops_ref(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *h;
	int count_before, err;

	jbd2_test_known_bug(test,
			    "jbd2_journal_forget() on an aborted handle leaks bh->b_count");

	fx = tx_fx_open_load(test, 1);
	bh = __getblk(fx->fs_disk->bdev, 19, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	h = jbd2_journal_start(fx->journal, 2);
	if (IS_ERR(h)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	jbd2_journal_abort_handle(h);

	get_bh(bh);
	count_before = atomic_read(&bh->b_count);
	err = jbd2_journal_forget(h, bh);
	KUNIT_EXPECT_EQ(test, err, -EROFS);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), count_before - 1);

	/* Avoid leaking the extra ref when run pre-fix via run_known_bugs=1. */
	if (atomic_read(&bh->b_count) == count_before)
		brelse(bh);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), -EIO);
}

static void test_tx_file_buffer_transitions_and_dirty_flags(struct kunit *test)
{
	struct jbd2_test_fx *fx1, *fx2;
	journal_t *j1, *j2;
	transaction_t *txn1, *txn2;
	struct buffer_head *bh1, *bh2, *bh_ab;
	struct journal_head *jh1, *jh2, *jh_ab;
	handle_t *h1, *h2;

	fx1 = tx_fx_open_load(test, 1);
	j1 = fx1->journal;
	bh1 = __getblk(fx1->fs_disk->bdev, 20, JBD2_TEST_DEFAULT_BLKSIZE);
	bh2 = __getblk(fx1->fs_disk->bdev, 21, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh1);
	KUNIT_ASSERT_NOT_NULL(test, bh2);
	set_buffer_uptodate(bh1);
	clear_buffer_dirty(bh1);
	set_buffer_uptodate(bh2);
	clear_buffer_dirty(bh2);

	h1 = jbd2_journal_start(j1, 4);
	if (IS_ERR(h1)) {
		brelse(bh1);
		brelse(bh2);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h1));
	}
	txn1 = h1->h_transaction;

	jh1 = jbd2_journal_add_journal_head(bh1);
	jh2 = jbd2_journal_add_journal_head(bh2);
	KUNIT_EXPECT_EQ(test, jh1->b_jcount, 1);

	/* 1. Unattached + BH_Dirty -> BJ_Reserved converts to BH_JBDDirty. */
	mark_buffer_dirty(bh1);
	jbd2_journal_file_buffer(jh1, txn1, BJ_Reserved);
	KUNIT_EXPECT_PTR_EQ(test, jh1->b_transaction, txn1);
	KUNIT_EXPECT_EQ(test, jh1->b_jlist, (unsigned int)BJ_Reserved);
	KUNIT_EXPECT_PTR_EQ(test, txn1->t_reserved_list, jh1);
	KUNIT_EXPECT_EQ(test, jh1->b_jcount, 2);
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh1));
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh1));

	/* 2. Re-filing to the same list is a no-op with unchanged b_jcount. */
	jbd2_journal_file_buffer(jh1, txn1, BJ_Reserved);
	KUNIT_EXPECT_EQ(test, jh1->b_jcount, 2);
	KUNIT_EXPECT_EQ(test, jh1->b_jlist, (unsigned int)BJ_Reserved);

	/* 3. Direct __jbd2_journal_file_buffer: BJ_Reserved -> BJ_Metadata. */
	spin_lock(&jh1->b_state_lock);
	spin_lock(&j1->j_list_lock);
	__jbd2_journal_file_buffer(jh1, txn1, BJ_Metadata);
	spin_unlock(&j1->j_list_lock);
	spin_unlock(&jh1->b_state_lock);

	KUNIT_EXPECT_EQ(test, jh1->b_jlist, (unsigned int)BJ_Metadata);
	KUNIT_EXPECT_NULL(test, txn1->t_reserved_list);
	KUNIT_EXPECT_PTR_EQ(test, txn1->t_buffers, jh1);
	KUNIT_EXPECT_EQ(test, txn1->t_nr_buffers, 1);
	KUNIT_EXPECT_EQ(test, jh1->b_jcount, 2);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh1));

	/* Multi-buffer circular list append/remove on BJ_Metadata. */
	jbd2_journal_file_buffer(jh2, txn1, BJ_Metadata);
	KUNIT_EXPECT_EQ(test, txn1->t_nr_buffers, 2);
	KUNIT_EXPECT_PTR_EQ(test, txn1->t_buffers, jh1);
	KUNIT_EXPECT_PTR_EQ(test, jh1->b_tnext, jh2);
	KUNIT_EXPECT_PTR_EQ(test, jh2->b_tnext, jh1);
	KUNIT_EXPECT_PTR_EQ(test, jh1->b_tprev, jh2);

	/* 4. BJ_Metadata -> BJ_Shadow updates t_nr_buffers and list head. */
	jbd2_journal_file_buffer(jh1, txn1, BJ_Shadow);
	KUNIT_EXPECT_EQ(test, jh1->b_jlist, (unsigned int)BJ_Shadow);
	KUNIT_EXPECT_PTR_EQ(test, txn1->t_shadow_list, jh1);
	KUNIT_EXPECT_PTR_EQ(test, txn1->t_buffers, jh2);
	KUNIT_EXPECT_EQ(test, txn1->t_nr_buffers, 1);
	KUNIT_EXPECT_EQ(test, jh1->b_jcount, 2);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh1));

	/* 5. BJ_Shadow -> BJ_Forget. */
	jbd2_journal_file_buffer(jh1, txn1, BJ_Forget);
	KUNIT_EXPECT_EQ(test, jh1->b_jlist, (unsigned int)BJ_Forget);
	KUNIT_EXPECT_NULL(test, txn1->t_shadow_list);
	KUNIT_EXPECT_PTR_EQ(test, txn1->t_forget, jh1);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh1));

	/* 6. BJ_Forget -> BJ_None exposes BH_JBDDirty back to BH_Dirty. */
	jbd2_journal_file_buffer(jh1, txn1, BJ_None);
	KUNIT_EXPECT_EQ(test, jh1->b_jlist, (unsigned int)BJ_None);
	KUNIT_EXPECT_NULL(test, txn1->t_forget);
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh1));
	KUNIT_EXPECT_TRUE(test, buffer_dirty(bh1));
	clear_buffer_dirty(bh1);

	jbd2_journal_refile_buffer(j1, jh1);
	jbd2_journal_refile_buffer(j1, jh2);
	KUNIT_EXPECT_EQ(test, txn1->t_nr_buffers, 0);
	KUNIT_EXPECT_NULL(test, txn1->t_buffers);
	jbd2_journal_put_journal_head(jh1);
	jbd2_journal_put_journal_head(jh2);
	brelse(bh1);
	brelse(bh2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h1), 0);

	/* 7. On an aborted journal, unlinking clears BH_JBDDirty, not dirty. */
	fx2 = tx_fx_open_load(test, 1);
	j2 = fx2->journal;
	bh_ab = __getblk(fx2->fs_disk->bdev, 22, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh_ab);
	set_buffer_uptodate(bh_ab);
	clear_buffer_dirty(bh_ab);

	h2 = jbd2_journal_start(j2, 2);
	if (IS_ERR(h2)) {
		brelse(bh_ab);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h2));
	}
	txn2 = h2->h_transaction;
	jh_ab = jbd2_journal_add_journal_head(bh_ab);
	set_buffer_jbddirty(bh_ab);
	jbd2_journal_file_buffer(jh_ab, txn2, BJ_Metadata);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh_ab));

	jbd2_journal_abort(j2, -EIO);
	jbd2_journal_file_buffer(jh_ab, txn2, BJ_None);
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh_ab));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_ab));

	jbd2_journal_refile_buffer(j2, jh_ab);
	jbd2_journal_put_journal_head(jh_ab);
	brelse(bh_ab);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h2), -EIO);
}

static void test_tx_refile_buffer_unfile_and_promote(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *old_txn, *next_txn;
	struct buffer_head *bh_pin, *bh;
	struct journal_head *jh;
	handle_t *h;
	bool dropped;

	fx = tx_fx_open_load(test, 1);
	j = fx->journal;

	/*
	 * Commit block 5 to keep a real slab transaction_t alive on the
	 * checkpoint list as old_txn while next_txn is our T_RUNNING txn.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 5, 0x05), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(j), 0);

	bh_pin = __getblk(fx->fs_disk->bdev, 5, JBD2_TEST_DEFAULT_BLKSIZE);
	bh = __getblk(fx->fs_disk->bdev, 25, JBD2_TEST_DEFAULT_BLKSIZE);
	if (!bh_pin || !bh || !buffer_jbd(bh_pin) ||
	    !bh2jh(bh_pin)->b_cp_transaction) {
		brelse(bh_pin);
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "failed to obtain checkpointed txn");
	}
	old_txn = bh2jh(bh_pin)->b_cp_transaction;
	set_buffer_uptodate(bh);
	clear_buffer_dirty(bh);

	h = jbd2_journal_start(j, 4);
	if (IS_ERR(h)) {
		brelse(bh_pin);
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	next_txn = h->h_transaction;
	jh = jbd2_journal_add_journal_head(bh);

	/* 1. b_next_transaction == NULL: returns true and unfiles buffer. */
	set_buffer_jbddirty(bh);
	jbd2_journal_file_buffer(jh, old_txn, BJ_Metadata);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 2);

	spin_lock(&jh->b_state_lock);
	spin_lock(&j->j_list_lock);
	dropped = __jbd2_journal_refile_buffer(jh);
	spin_unlock(&j->j_list_lock);
	spin_unlock(&jh->b_state_lock);

	KUNIT_EXPECT_TRUE(test, dropped);
	KUNIT_EXPECT_NULL(test, jh->b_transaction);
	KUNIT_EXPECT_EQ(test, jh->b_jlist, (unsigned int)BJ_None);
	KUNIT_EXPECT_EQ(test, old_txn->t_nr_buffers, 0);
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_TRUE(test, buffer_dirty(bh));
	clear_buffer_dirty(bh);
	jbd2_journal_put_journal_head(jh);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 1);

	/*
	 * 2. b_next_transaction != NULL + BH_Freed (even with b_modified == 1):
	 *    returns false, promotes to BJ_Forget, preserves BH_JBDDirty.
	 */
	set_buffer_jbddirty(bh);
	jbd2_journal_file_buffer(jh, old_txn, BJ_Metadata);
	set_buffer_freed(bh);

	spin_lock(&jh->b_state_lock);
	spin_lock(&j->j_list_lock);
	jh->b_modified = 1;
	jh->b_next_transaction = next_txn;
	dropped = __jbd2_journal_refile_buffer(jh);
	spin_unlock(&j->j_list_lock);
	spin_unlock(&jh->b_state_lock);

	KUNIT_EXPECT_FALSE(test, dropped);
	KUNIT_EXPECT_PTR_EQ(test, jh->b_transaction, next_txn);
	KUNIT_EXPECT_NULL(test, jh->b_next_transaction);
	KUNIT_EXPECT_EQ(test, jh->b_jlist, (unsigned int)BJ_Forget);
	KUNIT_EXPECT_PTR_EQ(test, next_txn->t_forget, jh);
	KUNIT_EXPECT_EQ(test, old_txn->t_nr_buffers, 0);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 2);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh));

	clear_buffer_freed(bh);
	clear_buffer_jbddirty(bh);
	jbd2_journal_refile_buffer(j, jh);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 1);

	/*
	 * 3. b_next_transaction != NULL + !BH_Freed + b_modified == 1:
	 *    jbd2_journal_refile_buffer() promotes to BJ_Metadata, preserving
	 *    BH_JBDDirty.
	 */
	set_buffer_jbddirty(bh);
	jbd2_journal_file_buffer(jh, old_txn, BJ_Shadow);
	spin_lock(&jh->b_state_lock);
	jh->b_modified = 1;
	jh->b_next_transaction = next_txn;
	spin_unlock(&jh->b_state_lock);

	jbd2_journal_refile_buffer(j, jh);
	KUNIT_EXPECT_PTR_EQ(test, jh->b_transaction, next_txn);
	KUNIT_EXPECT_NULL(test, jh->b_next_transaction);
	KUNIT_EXPECT_EQ(test, jh->b_jlist, (unsigned int)BJ_Metadata);
	KUNIT_EXPECT_PTR_EQ(test, next_txn->t_buffers, jh);
	KUNIT_EXPECT_EQ(test, next_txn->t_nr_buffers, 1);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 2);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh));

	clear_buffer_jbddirty(bh);
	jbd2_journal_refile_buffer(j, jh);
	KUNIT_EXPECT_EQ(test, next_txn->t_nr_buffers, 0);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 1);

	/*
	 * 4. b_next_transaction != NULL + !BH_Freed + b_modified == 0:
	 *    promotes to BJ_Reserved, preserving BH_JBDDirty.
	 */
	set_buffer_jbddirty(bh);
	jbd2_journal_file_buffer(jh, old_txn, BJ_Metadata);

	spin_lock(&jh->b_state_lock);
	spin_lock(&j->j_list_lock);
	jh->b_modified = 0;
	jh->b_next_transaction = next_txn;
	dropped = __jbd2_journal_refile_buffer(jh);
	spin_unlock(&j->j_list_lock);
	spin_unlock(&jh->b_state_lock);

	KUNIT_EXPECT_FALSE(test, dropped);
	KUNIT_EXPECT_PTR_EQ(test, jh->b_transaction, next_txn);
	KUNIT_EXPECT_NULL(test, jh->b_next_transaction);
	KUNIT_EXPECT_EQ(test, jh->b_jlist, (unsigned int)BJ_Reserved);
	KUNIT_EXPECT_PTR_EQ(test, next_txn->t_reserved_list, jh);
	KUNIT_EXPECT_EQ(test, jh->b_jcount, 2);
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh));

	clear_buffer_jbddirty(bh);
	jbd2_journal_refile_buffer(j, jh);
	jbd2_journal_put_journal_head(jh);
	brelse(bh);
	brelse(bh_pin);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
}

static struct kunit_case jbd2_transaction_test_cases[] = {
	/* 1. Handle start, nesting, credits, reserved handles & stop */
	KUNIT_CASE(test_tx_start_null_journal),
	KUNIT_CASE(test_tx_start_fresh_handle_and_tid_wrap),
	KUNIT_CASE(test_tx_start_revoke_credit_boundaries),
	KUNIT_CASE(test_tx_start_nested_and_cross_journal),
	KUNIT_CASE(test_tx_start_credit_limits),
	KUNIT_CASE(test_tx_start_aborted_and_errno_ack),
	KUNIT_CASE(test_tx_reserved_handle_lifecycle),
	KUNIT_CASE(test_tx_start_reserved_errors),
	KUNIT_CASE(test_tx_stop_incremental_revoke_accounting),
	KUNIT_CASE(test_tx_stop_sync_pf_memalloc_and_expired),
	KUNIT_CASE(test_tx_stop_aborted_handle),
	KUNIT_CASE(test_tx_stop_aborted_sync_handle),
	KUNIT_CASE(test_tx_stop_batching_disabled_and_same_pid),
	/* 2. Extend, restart & transaction barrier (single-thread) */
	KUNIT_CASE(test_tx_extend_credits_and_revoke_rounding),
	KUNIT_CASE(test_tx_extend_not_running_and_aborted),
	KUNIT_CASE(test_tx_restart_basic_and_aborted),
	KUNIT_CASE(test_tx_restart_failed_detached_stop),
	KUNIT_CASE(test_tx_restart_failed_stop_preserves_nofs),
	KUNIT_CASE(test_tx_barrier_lock_unlock_and_wait_updates),
	/* 3. Write, create, undo access, triggers & dirty metadata */
	KUNIT_CASE(test_tx_get_write_access_basic_and_fastpath),
	KUNIT_CASE(test_tx_get_write_access_errors_and_corrupt_states),
	KUNIT_CASE(test_tx_get_create_access),
	KUNIT_CASE(test_tx_get_undo_access),
	KUNIT_CASE(test_tx_triggers_set_clear_and_invoke),
	KUNIT_CASE(test_tx_dirty_metadata_basic_idempotent_and_enospc),
	KUNIT_CASE(test_tx_dirty_metadata_five_einval_cases),
	/* 4. Forget & buffer filing primitives */
	KUNIT_CASE(test_tx_forget_unjournaled_and_running),
	KUNIT_CASE(test_tx_forget_checkpoint_only),
	KUNIT_CASE(test_tx_forget_errors),
	KUNIT_CASE(test_tx_forget_aborted_handle_drops_ref),
	KUNIT_CASE(test_tx_file_buffer_transitions_and_dirty_flags),
	KUNIT_CASE(test_tx_refile_buffer_unfile_and_promote),
	{}
};

static struct kunit_suite jbd2_transaction_test_suite = {
	.name = "jbd2_transaction_test",
	.test_cases = jbd2_transaction_test_cases,
};

kunit_test_suites(&jbd2_transaction_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/transaction.c");
MODULE_LICENSE("GPL");
