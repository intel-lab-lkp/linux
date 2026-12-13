// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/checkpoint.c.
 */

#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/jbd2.h>
#include <linux/lockdep.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/percpu_counter.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <linux/wait_bit.h>

#include "jbd2-test-lib.h"

/* -------------------------------------------------------------------------
 * Shared helpers
 */

static struct jbd2_test_fx *checkpoint_setup(struct kunit *test,
					     bool separate_disk,
					     bool barrier,
					     u32 start_seq)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE,
				 separate_disk, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE,
				    separate_disk);
	p.s_sequence = start_seq;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	if (barrier)
		fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	return fx;
}

static int checkpoint_dirty_range(struct jbd2_test_fx *fx, u64 start_blk,
				  unsigned int nr_blocks, u8 fill_base)
{
	handle_t *handle;
	unsigned int i;
	int err = 0, stop_err;

	handle = jbd2_journal_start(fx->journal, nr_blocks);
	if (IS_ERR(handle))
		return PTR_ERR(handle);

	for (i = 0; i < nr_blocks; i++) {
		struct buffer_head *bh;

		bh = __getblk(fx->fs_disk->bdev, start_blk + i, fx->blocksize);
		if (!bh) {
			err = -ENOMEM;
			break;
		}
		err = jbd2_journal_get_write_access(handle, bh);
		if (err) {
			brelse(bh);
			break;
		}
		memset(bh->b_data, (u8)(fill_base + (i & 0x7f)), fx->blocksize);
		set_buffer_uptodate(bh);
		err = jbd2_journal_dirty_metadata(handle, bh);
		brelse(bh);
		if (err)
			break;
	}

	stop_err = jbd2_journal_stop(handle);
	return err ? err : stop_err;
}

static void checkpoint_commit_range(struct kunit *test,
				    struct jbd2_test_fx *fx,
				    u64 start_blk, unsigned int nr_blocks,
				    u8 fill_base)
{
	KUNIT_ASSERT_EQ(test,
			checkpoint_dirty_range(fx, start_blk, nr_blocks,
					       fill_base),
			0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
}

static void checkpoint_sync_block(struct kunit *test, struct jbd2_test_fx *fx,
				  u64 blk)
{
	struct buffer_head *bh;
	int err;

	bh = __getblk(fx->fs_disk->bdev, blk, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	err = sync_dirty_buffer(bh);
	brelse(bh);
	KUNIT_ASSERT_EQ(test, err, 0);
}

static int checkpoint_sync_and_remove_block(struct kunit *test,
					    struct jbd2_test_fx *fx, u64 blk)
{
	journal_t *j = fx->journal;
	struct buffer_head *bh;
	int err, ret = -EINVAL;

	bh = __getblk(fx->fs_disk->bdev, blk, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	err = sync_dirty_buffer(bh);
	if (!err) {
		spin_lock(&j->j_list_lock);
		if (buffer_jbd(bh))
			ret = jbd2_journal_try_remove_checkpoint(bh2jh(bh));
		spin_unlock(&j->j_list_lock);
	}
	brelse(bh);
	KUNIT_ASSERT_EQ(test, err, 0);
	return ret;
}

static int find_io_event_index(struct jbd2_test_disk *d, enum jbd2_io_op op,
			       bool match_blk, u64 blk,
			       blk_opf_t req_flags_mask)
{
	unsigned long flags;
	unsigned int i;
	int found = -1;

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < d->io_log_count; i++) {
		const struct jbd2_io_event *ev = &d->io_log[i];
		u64 last_blk;

		if (ev->op != op || ev->task != current)
			continue;
		last_blk = ev->nr_blocks ? (ev->blocknr + ev->nr_blocks - 1) :
			   ev->blocknr;
		if (match_blk && (blk < ev->blocknr || blk > last_blk))
			continue;
		if (req_flags_mask &&
		    (ev->opf & req_flags_mask) != req_flags_mask)
			continue;
		found = (int)i;
		break;
	}
	spin_unlock_irqrestore(&d->io_lock, flags);
	return found;
}

static void restore_bh_jwrite(struct buffer_head *bh)
{
	clear_buffer_jwrite(bh);
	brelse(bh);
}

KUNIT_DEFINE_ACTION_WRAPPER(restore_bh_jwrite_action, restore_bh_jwrite,
			    struct buffer_head *);

static void restore_sb_mapped(struct buffer_head *bh)
{
	set_buffer_mapped(bh);
	brelse(bh);
}

KUNIT_DEFINE_ACTION_WRAPPER(restore_sb_mapped_action, restore_sb_mapped,
			    struct buffer_head *);

/* -------------------------------------------------------------------------
 * 1. List maintenance
 */

static void test_checkpoint_list_order_after_commit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh_a, *bh_b, *bh_c;
	struct journal_head *jh_a = NULL, *jh_b = NULL, *jh_c = NULL;
	struct journal_head *head = NULL;
	struct journal_head *a_next = NULL, *b_next = NULL, *c_next = NULL;
	struct journal_head *a_prev = NULL, *b_prev = NULL, *c_prev = NULL;
	transaction_t *txn = NULL, *a_cp = NULL, *b_cp = NULL, *c_cp = NULL;
	transaction_t *a_tx = NULL, *b_tx = NULL, *c_tx = NULL;
	transaction_t *txn_next = NULL, *txn_prev = NULL;
	int a_jcount = -1, b_jcount = -1, c_jcount = -1;
	int t_state = -1;
	bool a_jbd, b_jbd, c_jbd, a_dirty, b_dirty, c_dirty;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 1, 3, 0x10);

	bh_a = __getblk(fx->fs_disk->bdev, 1, fx->blocksize);
	bh_b = __getblk(fx->fs_disk->bdev, 2, fx->blocksize);
	bh_c = __getblk(fx->fs_disk->bdev, 3, fx->blocksize);
	if (!bh_a || !bh_b || !bh_c) {
		brelse(bh_a);
		brelse(bh_b);
		brelse(bh_c);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}

	spin_lock(&j->j_list_lock);
	txn = j->j_checkpoint_transactions;
	a_jbd = buffer_jbd(bh_a);
	b_jbd = buffer_jbd(bh_b);
	c_jbd = buffer_jbd(bh_c);
	a_dirty = buffer_dirty(bh_a);
	b_dirty = buffer_dirty(bh_b);
	c_dirty = buffer_dirty(bh_c);

	if (txn && a_jbd && b_jbd && c_jbd) {
		t_state = txn->t_state;
		txn_next = txn->t_cpnext;
		txn_prev = txn->t_cpprev;
		head = txn->t_checkpoint_list;

		jh_a = bh2jh(bh_a);
		jh_b = bh2jh(bh_b);
		jh_c = bh2jh(bh_c);

		a_next = jh_a->b_cpnext;
		b_next = jh_b->b_cpnext;
		c_next = jh_c->b_cpnext;
		a_prev = jh_a->b_cpprev;
		b_prev = jh_b->b_cpprev;
		c_prev = jh_c->b_cpprev;

		a_cp = jh_a->b_cp_transaction;
		b_cp = jh_b->b_cp_transaction;
		c_cp = jh_c->b_cp_transaction;
		a_tx = jh_a->b_transaction;
		b_tx = jh_b->b_transaction;
		c_tx = jh_c->b_transaction;

		jbd_lock_bh_journal_head(bh_a);
		a_jcount = jh_a->b_jcount;
		jbd_unlock_bh_journal_head(bh_a);

		jbd_lock_bh_journal_head(bh_b);
		b_jcount = jh_b->b_jcount;
		jbd_unlock_bh_journal_head(bh_b);

		jbd_lock_bh_journal_head(bh_c);
		c_jcount = jh_c->b_jcount;
		jbd_unlock_bh_journal_head(bh_c);
	}
	spin_unlock(&j->j_list_lock);

	brelse(bh_a);
	brelse(bh_b);
	brelse(bh_c);

	KUNIT_EXPECT_NOT_NULL(test, txn);
	KUNIT_EXPECT_EQ(test, t_state, T_FINISHED);
	KUNIT_EXPECT_PTR_EQ(test, txn_next, txn);
	KUNIT_EXPECT_PTR_EQ(test, txn_prev, txn);
	KUNIT_EXPECT_TRUE(test, a_jbd);
	KUNIT_EXPECT_TRUE(test, b_jbd);
	KUNIT_EXPECT_TRUE(test, c_jbd);
	KUNIT_EXPECT_TRUE(test, a_dirty);
	KUNIT_EXPECT_TRUE(test, b_dirty);
	KUNIT_EXPECT_TRUE(test, c_dirty);

	/*
	 * Commit phase 3 pops t_shadow_list in reverse into t_forget and phase
	 * 6 inserts at the head of t_checkpoint_list, preserving [A, B, C].
	 */
	KUNIT_EXPECT_PTR_EQ(test, head, jh_a);
	KUNIT_EXPECT_PTR_EQ(test, a_next, jh_b);
	KUNIT_EXPECT_PTR_EQ(test, b_next, jh_c);
	KUNIT_EXPECT_PTR_EQ(test, c_next, jh_a);
	KUNIT_EXPECT_PTR_EQ(test, a_prev, jh_c);
	KUNIT_EXPECT_PTR_EQ(test, c_prev, jh_b);
	KUNIT_EXPECT_PTR_EQ(test, b_prev, jh_a);

	KUNIT_EXPECT_PTR_EQ(test, a_cp, txn);
	KUNIT_EXPECT_PTR_EQ(test, b_cp, txn);
	KUNIT_EXPECT_PTR_EQ(test, c_cp, txn);
	KUNIT_EXPECT_NULL(test, a_tx);
	KUNIT_EXPECT_NULL(test, b_tx);
	KUNIT_EXPECT_NULL(test, c_tx);

	KUNIT_EXPECT_EQ(test, a_jcount, 1);
	KUNIT_EXPECT_EQ(test, b_jcount, 1);
	KUNIT_EXPECT_EQ(test, c_jcount, 1);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)3);
}

static void test_checkpoint_remove_checkpoint_paths(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh_a, *bh_b, *bh_c;
	struct journal_head *jh_a, *jh_b, *jh_c;
	struct journal_head *head_after_b = NULL, *a_next_after_b = NULL;
	struct journal_head *c_prev_after_b = NULL;
	struct journal_head *head_after_a = NULL, *c_next_after_a = NULL;
	struct journal_head *c_prev_after_a = NULL;
	transaction_t *txn = NULL, *b_cp_after = NULL;
	transaction_t *shrink_after_b = NULL, *shrink_after_a = NULL;
	transaction_t *shrink_after_c = NULL, *cp_after_c = NULL;
	int ret_b = -1, ret_not_on_list = -1, ret_a = -1, ret_c = -1;
	int b_jcount_after = -1;
	s64 cnt_after_b = -1, cnt_after_noop = -1, cnt_after_a = -1;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 1, 3, 0x20);

	bh_a = __getblk(fx->fs_disk->bdev, 1, fx->blocksize);
	bh_b = __getblk(fx->fs_disk->bdev, 2, fx->blocksize);
	bh_c = __getblk(fx->fs_disk->bdev, 3, fx->blocksize);
	if (!bh_a || !bh_b || !bh_c) {
		brelse(bh_a);
		brelse(bh_b);
		brelse(bh_c);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}

	/* Keep jh_b alive after unlinking so we can call remove on a detached jh. */
	jh_b = jbd2_journal_grab_journal_head(bh_b);
	if (!jh_b) {
		brelse(bh_a);
		brelse(bh_b);
		brelse(bh_c);
		KUNIT_FAIL_AND_ABORT(test, "missing journal_head on bh_b");
	}

	spin_lock(&j->j_list_lock);
	txn = j->j_checkpoint_transactions;
	jh_a = buffer_jbd(bh_a) ? bh2jh(bh_a) : NULL;
	jh_c = buffer_jbd(bh_c) ? bh2jh(bh_c) : NULL;
	if (txn && jh_a && jh_c) {
		j->j_shrink_transaction = txn;

		/* 1. Remove non-head, non-last element B from [A, B, C]. */
		ret_b = __jbd2_journal_remove_checkpoint(jh_b);
		b_cp_after = jh_b->b_cp_transaction;
		head_after_b = txn->t_checkpoint_list;
		a_next_after_b = jh_a->b_cpnext;
		c_prev_after_b = jh_c->b_cpprev;
		shrink_after_b = j->j_shrink_transaction;
		cnt_after_b = percpu_counter_sum(&j->j_checkpoint_jh_count);

		/* 2. Remove buffer not on list -> 0, no ref/count drop. */
		ret_not_on_list = __jbd2_journal_remove_checkpoint(jh_b);
		jbd_lock_bh_journal_head(bh_b);
		b_jcount_after = jh_b->b_jcount;
		jbd_unlock_bh_journal_head(bh_b);
		cnt_after_noop = percpu_counter_sum(&j->j_checkpoint_jh_count);

		/* 3. Remove head, non-last element A from [A, C]. */
		ret_a = __jbd2_journal_remove_checkpoint(jh_a);
		head_after_a = txn->t_checkpoint_list;
		c_next_after_a = jh_c->b_cpnext;
		c_prev_after_a = jh_c->b_cpprev;
		shrink_after_a = j->j_shrink_transaction;
		cnt_after_a = percpu_counter_sum(&j->j_checkpoint_jh_count);

		/* 4. Remove last element C of T_FINISHED txn -> 1, dropped. */
		ret_c = __jbd2_journal_remove_checkpoint(jh_c);
		cp_after_c = j->j_checkpoint_transactions;
		shrink_after_c = j->j_shrink_transaction;
	}
	spin_unlock(&j->j_list_lock);

	jbd2_journal_put_journal_head(jh_b);

	KUNIT_EXPECT_EQ(test, ret_b, 0);
	KUNIT_EXPECT_NULL(test, b_cp_after);
	KUNIT_EXPECT_PTR_EQ(test, head_after_b, jh_a);
	KUNIT_EXPECT_PTR_EQ(test, a_next_after_b, jh_c);
	KUNIT_EXPECT_PTR_EQ(test, c_prev_after_b, jh_a);
	KUNIT_EXPECT_PTR_EQ(test, shrink_after_b, txn);
	KUNIT_EXPECT_EQ(test, cnt_after_b, (s64)2);

	KUNIT_EXPECT_EQ(test, ret_not_on_list, 0);
	KUNIT_EXPECT_EQ(test, b_jcount_after, 1);
	KUNIT_EXPECT_EQ(test, cnt_after_noop, (s64)2);

	KUNIT_EXPECT_EQ(test, ret_a, 0);
	KUNIT_EXPECT_PTR_EQ(test, head_after_a, jh_c);
	KUNIT_EXPECT_PTR_EQ(test, c_next_after_a, jh_c);
	KUNIT_EXPECT_PTR_EQ(test, c_prev_after_a, jh_c);
	KUNIT_EXPECT_PTR_EQ(test, shrink_after_a, txn);
	KUNIT_EXPECT_EQ(test, cnt_after_a, (s64)1);

	KUNIT_EXPECT_EQ(test, ret_c, 1);
	KUNIT_EXPECT_NULL(test, cp_after_c);
	KUNIT_EXPECT_NULL(test, shrink_after_c);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_a));
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_b));
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_c));

	brelse(bh_a);
	brelse(bh_b);
	brelse(bh_c);
}

/*
 * Removing the last buffer of a transaction that has not reached T_FINISHED
 * (paused in T_COMMIT_CALLBACK via commit_cb_gate) empties t_checkpoint_list
 * and returns 0 without dropping or freeing the transaction; kjournald2 then
 * drops it upon entering T_FINISHED.
 */
static void test_checkpoint_remove_non_finished_txn(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *txn = NULL, *cp_after = NULL;
	struct journal_head *list_after = NULL;
	tid_t tid = 0;
	int t_state = -1, ret = -1;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	KUNIT_ASSERT_EQ(test, checkpoint_dirty_range(fx, 10, 1, 0x44), 0);

	jbd2_test_cb_gate_arm(&fx->commit_cb_gate);
	KUNIT_ASSERT_EQ(test, jbd2_journal_start_commit(j, &tid), 1);
	KUNIT_ASSERT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx->commit_cb_gate,
						     2 * HZ));

	spin_lock(&j->j_list_lock);
	txn = j->j_checkpoint_transactions;
	if (txn && txn->t_checkpoint_list) {
		t_state = txn->t_state;
		ret = __jbd2_journal_remove_checkpoint(txn->t_checkpoint_list);
		list_after = txn->t_checkpoint_list;
		cp_after = j->j_checkpoint_transactions;
	}
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_NOT_NULL(test, txn);
	KUNIT_EXPECT_EQ(test, t_state, T_COMMIT_CALLBACK);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, list_after);
	KUNIT_EXPECT_PTR_EQ(test, cp_after, txn);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);

	jbd2_test_cb_gate_release(&fx->commit_cb_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_wait_commit_idle(j, 2 * HZ));
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(j, tid), 0);

	spin_lock(&j->j_list_lock);
	cp_after = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp_after);
}

static void test_checkpoint_try_remove_checkpoint_paths(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh_a, *bh_b;
	handle_t *handle;
	transaction_t *cp_after_a = NULL, *cp_after_b = NULL;
	int err, stop_err;
	int ret_attached = 0, ret_dirty = 0, ret_locked = 0;
	int ret_clean_nonlast = -1, ret_clean_last = -1;
	bool has_txn = false, locked_after_dirty = true;
	bool locked_after_lock = false;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Commit [A (blk 1), B (blk 2)] in Tx 1. */
	checkpoint_commit_range(test, fx, 1, 2, 0x30);

	bh_a = __getblk(fx->fs_disk->bdev, 1, fx->blocksize);
	bh_b = __getblk(fx->fs_disk->bdev, 2, fx->blocksize);
	if (!bh_a || !bh_b) {
		brelse(bh_a);
		brelse(bh_b);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}

	/*
	 * 1. Clean B while A remains dirty, then attach B to a new running
	 * transaction via get_write_access(): b_transaction != NULL must
	 * return -EBUSY even though B is clean and unlocked.
	 */
	err = sync_dirty_buffer(bh_b);
	if (err) {
		brelse(bh_a);
		brelse(bh_b);
		KUNIT_FAIL_AND_ABORT(test, "sync_dirty_buffer(bh_b) failed: %d",
				     err);
	}

	handle = jbd2_journal_start(j, 1);
	if (IS_ERR(handle)) {
		brelse(bh_a);
		brelse(bh_b);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	err = jbd2_journal_get_write_access(handle, bh_b);
	if (!err) {
		spin_lock(&j->j_list_lock);
		has_txn = !!bh2jh(bh_b)->b_transaction;
		ret_attached = jbd2_journal_try_remove_checkpoint(bh2jh(bh_b));
		spin_unlock(&j->j_list_lock);
	}
	stop_err = jbd2_journal_stop(handle);

	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	KUNIT_EXPECT_TRUE(test, has_txn);
	KUNIT_EXPECT_EQ(test, ret_attached, -EBUSY);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)2);

	/*
	 * Commit the empty Tx 2 to release B's BJ_Reserved attachment
	 * (b_transaction -> NULL). A is still dirty at the head of Tx 1, so
	 * commit's BUSY_STOP cleanup stops before B.
	 */
	err = jbd2_journal_force_commit(j);
	if (err) {
		brelse(bh_a);
		brelse(bh_b);
		KUNIT_FAIL_AND_ABORT(test, "force_commit failed: %d", err);
	}

	/* 2. BH_Dirty set on A -> -EBUSY, and buffer is unlocked on return. */
	spin_lock(&j->j_list_lock);
	ret_dirty = jbd2_journal_try_remove_checkpoint(bh2jh(bh_a));
	locked_after_dirty = buffer_locked(bh_a);
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret_dirty, -EBUSY);
	KUNIT_EXPECT_FALSE(test, locked_after_dirty);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)2);

	/* 3. Clean A, then set BH_Lock -> -EBUSY with caller's lock intact. */
	err = sync_dirty_buffer(bh_a);
	if (err) {
		brelse(bh_a);
		brelse(bh_b);
		KUNIT_FAIL_AND_ABORT(test, "sync_dirty_buffer(bh_a) failed: %d",
				     err);
	}
	lock_buffer(bh_a);
	spin_lock(&j->j_list_lock);
	ret_locked = jbd2_journal_try_remove_checkpoint(bh2jh(bh_a));
	spin_unlock(&j->j_list_lock);
	locked_after_lock = buffer_locked(bh_a);
	unlock_buffer(bh_a);

	KUNIT_EXPECT_EQ(test, ret_locked, -EBUSY);
	KUNIT_EXPECT_TRUE(test, locked_after_lock);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)2);

	/* 4. Clean unlocked detached non-last buffer A -> 0. */
	spin_lock(&j->j_list_lock);
	ret_clean_nonlast = jbd2_journal_try_remove_checkpoint(bh2jh(bh_a));
	cp_after_a = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret_clean_nonlast, 0);
	KUNIT_EXPECT_NOT_NULL(test, cp_after_a);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_a));
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)1);

	/* 5. Clean unlocked detached last buffer B -> 1, txn dropped. */
	spin_lock(&j->j_list_lock);
	ret_clean_last = jbd2_journal_try_remove_checkpoint(bh2jh(bh_b));
	cp_after_b = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret_clean_last, 1);
	KUNIT_EXPECT_NULL(test, cp_after_b);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_b));
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);

	brelse(bh_a);
	brelse(bh_b);
}

static void test_checkpoint_drop_transaction_unlink_positions(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *t1 = NULL, *t2 = NULL, *t3 = NULL;
	transaction_t *head1 = NULL, *t1_next = NULL, *t1_prev = NULL;
	transaction_t *t3_next1 = NULL, *t3_prev1 = NULL, *shrink1 = NULL;
	transaction_t *head2 = NULL, *t3_next2 = NULL, *t3_prev2 = NULL;
	transaction_t *shrink2 = NULL;
	transaction_t *head3 = NULL, *shrink3 = NULL;
	int ret_mid = -1, ret_head = -1, ret_sole = -1;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Create 3 separate checkpoint transactions [T1, T2, T3]. */
	checkpoint_commit_range(test, fx, 1, 1, 0x41);
	checkpoint_commit_range(test, fx, 2, 1, 0x42);
	checkpoint_commit_range(test, fx, 3, 1, 0x43);

	spin_lock(&j->j_list_lock);
	t1 = j->j_checkpoint_transactions;
	if (t1) {
		t2 = t1->t_cpnext;
		t3 = t2->t_cpnext;
	}
	if (t1 && t2 && t3 && t1 != t2 && t2 != t3 && t3->t_cpnext == t1) {
		/* Unlink middle element T2 via its sole buffer. */
		j->j_shrink_transaction = t3;
		ret_mid = __jbd2_journal_remove_checkpoint(t2->t_checkpoint_list);
		head1 = j->j_checkpoint_transactions;
		t1_next = t1->t_cpnext;
		t1_prev = t1->t_cpprev;
		t3_next1 = t3->t_cpnext;
		t3_prev1 = t3->t_cpprev;
		shrink1 = j->j_shrink_transaction;

		/* Unlink head element T1 from [T1, T3]. */
		j->j_shrink_transaction = t3;
		ret_head = __jbd2_journal_remove_checkpoint(t1->t_checkpoint_list);
		head2 = j->j_checkpoint_transactions;
		t3_next2 = t3->t_cpnext;
		t3_prev2 = t3->t_cpprev;
		shrink2 = j->j_shrink_transaction;

		/* Unlink sole remaining element T3. */
		j->j_shrink_transaction = t3;
		ret_sole = __jbd2_journal_remove_checkpoint(t3->t_checkpoint_list);
		head3 = j->j_checkpoint_transactions;
		shrink3 = j->j_shrink_transaction;
	}
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret_mid, 1);
	KUNIT_EXPECT_PTR_EQ(test, head1, t1);
	KUNIT_EXPECT_PTR_EQ(test, t1_next, t3);
	KUNIT_EXPECT_PTR_EQ(test, t1_prev, t3);
	KUNIT_EXPECT_PTR_EQ(test, t3_next1, t1);
	KUNIT_EXPECT_PTR_EQ(test, t3_prev1, t1);
	KUNIT_EXPECT_NULL(test, shrink1);

	KUNIT_EXPECT_EQ(test, ret_head, 1);
	KUNIT_EXPECT_PTR_EQ(test, head2, t3);
	KUNIT_EXPECT_PTR_EQ(test, t3_next2, t3);
	KUNIT_EXPECT_PTR_EQ(test, t3_prev2, t3);
	KUNIT_EXPECT_NULL(test, shrink2);

	KUNIT_EXPECT_EQ(test, ret_sole, 1);
	KUNIT_EXPECT_NULL(test, head3);
	KUNIT_EXPECT_NULL(test, shrink3);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
}

/* -------------------------------------------------------------------------
 * 2. Shrinking & cleanup loops
 */

static unsigned long checkpoint_shrink_all(journal_t *j, unsigned long *budget)
{
	unsigned long total = 0;
	unsigned int tries = 0;

	/*
	 * Under CONFIG_PREEMPT, a scheduler tick can set need_resched() mid-
	 * scan and cause jbd2_journal_shrink_checkpoint_list() to stop early
	 * on a single-transaction list. Retry while budget and buffers remain.
	 */
	while (*budget > 0 &&
	       percpu_counter_sum(&j->j_checkpoint_jh_count) > 0 &&
	       tries++ < 16) {
		cond_resched();
		total += jbd2_journal_shrink_checkpoint_list(j, budget);
	}
	return total;
}

static void test_checkpoint_shrink_empty_and_budget(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *cp;
	unsigned long budget, freed;
	unsigned int i;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Empty list returns 0 and leaves *nr_to_scan untouched. */
	budget = 10;
	cond_resched();
	freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
	KUNIT_EXPECT_EQ(test, freed, 0UL);
	KUNIT_EXPECT_EQ(test, budget, 10UL);

	/* 5 clean buffers with budget 10 -> returns 5, remaining budget 5. */
	checkpoint_commit_range(test, fx, 1, 5, 0x10);
	for (i = 0; i < 5; i++)
		checkpoint_sync_block(test, fx, 1 + i);

	budget = 10;
	freed = checkpoint_shrink_all(j, &budget);
	KUNIT_EXPECT_EQ(test, freed, 5UL);
	KUNIT_EXPECT_EQ(test, budget, 5UL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp);

	/* 5 clean buffers with budget 3 -> returns 3, budget 0; then 2 left. */
	checkpoint_commit_range(test, fx, 10, 5, 0x20);
	for (i = 0; i < 5; i++)
		checkpoint_sync_block(test, fx, 10 + i);

	budget = 3;
	freed = checkpoint_shrink_all(j, &budget);
	KUNIT_EXPECT_EQ(test, freed, 3UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)2);
	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NOT_NULL(test, cp);

	budget = 5;
	freed = checkpoint_shrink_all(j, &budget);
	KUNIT_EXPECT_EQ(test, freed, 2UL);
	KUNIT_EXPECT_EQ(test, budget, 3UL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp);
}

static void test_checkpoint_shrink_multi_txn_cursor_and_reset(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *t1 = NULL, *t2 = NULL, *t3 = NULL;
	transaction_t *t4 = NULL, *t5 = NULL;
	transaction_t *cursor = NULL, *cp = NULL;
	unsigned long budget, freed;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/*
	 * Commit [T1 (1 dirty), T2 (1 clean), T3 (1 clean)] with 1 buffer per
	 * transaction so budget=1 scans exhaust *nr_to_scan on the first buffer
	 * before need_resched() can advance past a transaction under PREEMPT.
	 */
	checkpoint_commit_range(test, fx, 1, 1, 0x10);
	checkpoint_commit_range(test, fx, 3, 1, 0x20);
	checkpoint_commit_range(test, fx, 5, 1, 0x30);
	checkpoint_sync_block(test, fx, 3);
	checkpoint_sync_block(test, fx, 5);

	spin_lock(&j->j_list_lock);
	t1 = j->j_checkpoint_transactions;
	if (t1) {
		t2 = t1->t_cpnext;
		t3 = t2->t_cpnext;
	}
	spin_unlock(&j->j_list_lock);
	KUNIT_ASSERT_NOT_NULL(test, t1);
	KUNIT_ASSERT_PTR_NE(test, t1, t2);
	KUNIT_ASSERT_PTR_NE(test, t2, t3);

	/* Scan 1 (budget 1): examines T1's 1 busy buffer -> cursor = T2. */
	budget = 1;
	cond_resched();
	freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
	spin_lock(&j->j_list_lock);
	cursor = j->j_shrink_transaction;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_EQ(test, freed, 0UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, cursor, t2);

	/* Scan 2 (budget 1): resumes at T2, drops T2 -> cursor = T3. */
	budget = 1;
	cond_resched();
	freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
	spin_lock(&j->j_list_lock);
	cursor = j->j_shrink_transaction;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_EQ(test, freed, 1UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, cursor, t3);

	/* Scan 3 (budget 5): resumes at T3 (last_transaction), drops T3 -> NULL. */
	budget = 5;
	cond_resched();
	freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
	spin_lock(&j->j_list_lock);
	cursor = j->j_shrink_transaction;
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_EQ(test, freed, 1UL);
	KUNIT_EXPECT_EQ(test, budget, 4UL);
	KUNIT_EXPECT_NULL(test, cursor);
	KUNIT_ASSERT_PTR_EQ(test, cp, t1);

	/*
	 * Verify external drop of any transaction resets j_shrink_transaction
	 * so the next scan restarts from j_checkpoint_transactions (T1).
	 */
	checkpoint_commit_range(test, fx, 7, 1, 0x40);
	checkpoint_commit_range(test, fx, 9, 1, 0x50);
	checkpoint_sync_block(test, fx, 7);
	checkpoint_sync_block(test, fx, 9);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	if (cp == t1) {
		t4 = t1->t_cpnext;
		t5 = t4 ? t4->t_cpnext : NULL;
	}
	spin_unlock(&j->j_list_lock);
	KUNIT_ASSERT_PTR_EQ(test, cp, t1);
	KUNIT_ASSERT_NOT_NULL(test, t4);
	KUNIT_ASSERT_NOT_NULL(test, t5);
	KUNIT_ASSERT_PTR_NE(test, t4, t1);
	KUNIT_ASSERT_PTR_NE(test, t5, t4);

	/* Advance cursor to T4 while T1 is still dirty. */
	budget = 1;
	cond_resched();
	freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
	spin_lock(&j->j_list_lock);
	cursor = j->j_shrink_transaction;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_EQ(test, freed, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, cursor, t4);

	/* Make T1 cleanable, then drop T5 externally to reset the cursor. */
	checkpoint_sync_block(test, fx, 1);
	KUNIT_EXPECT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 9), 1);

	spin_lock(&j->j_list_lock);
	cursor = j->j_shrink_transaction;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cursor);

	/* Next scan with budget 1 restarts at T1 (dropping T1, leaving T4). */
	budget = 1;
	cond_resched();
	freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_EQ(test, freed, 1UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, cp, t4);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)1);
}

/*
 * Characterizes JBD2_SHRINK_BUSY_SKIP: every examined buffer (including busy
 * ones) is charged against *nr_to_scan, and on a single transaction every scan
 * restarts from t_checkpoint_list head, so a busy prefix of K buffers causes
 * repeated scans with budget <= K to free nothing while larger budgets skip
 * past the prefix and free trailing clean buffers.
 */
static void test_checkpoint_shrink_busy_skip_and_prefix(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *cursor;
	unsigned long budget, freed;
	unsigned int tries;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Commit 8 buffers [1..8]: keep [1..6] dirty, clean [7..8]. */
	checkpoint_commit_range(test, fx, 1, 8, 0x10);
	checkpoint_sync_block(test, fx, 7);
	checkpoint_sync_block(test, fx, 8);

	/* Budget equal to busy prefix (6) examines 6 busy buffers, frees 0. */
	for (tries = 0; tries < 8; tries++) {
		budget = 6;
		cond_resched();
		freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
		if (budget == 0)
			break;
	}
	spin_lock(&j->j_list_lock);
	cursor = j->j_shrink_transaction;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_EQ(test, freed, 0UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_NULL(test, cursor);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)8);

	/* Repeating with budget 6 restarts at head and still frees 0. */
	for (tries = 0; tries < 8; tries++) {
		budget = 6;
		cond_resched();
		freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
		if (budget == 0)
			break;
	}
	KUNIT_EXPECT_EQ(test, freed, 0UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)8);

	/* Budget 7 skips 6 busy buffers and frees 1 trailing clean buffer. */
	for (tries = 0; tries < 8; tries++) {
		budget = 7;
		cond_resched();
		freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
		if (freed > 0)
			break;
	}
	KUNIT_EXPECT_EQ(test, freed, 1UL);
	KUNIT_EXPECT_EQ(test, budget, 0UL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)7);

	/* Budget 10 examines remaining 6 busy + 1 clean (7 total), leaving 3. */
	for (tries = 0; tries < 8; tries++) {
		budget = 10;
		cond_resched();
		freed = jbd2_journal_shrink_checkpoint_list(j, &budget);
		if (freed > 0)
			break;
	}
	KUNIT_EXPECT_EQ(test, freed, 1UL);
	KUNIT_EXPECT_EQ(test, budget, 3UL);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)6);
}

static void test_checkpoint_clean_list_modes(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *t1 = NULL, *t2 = NULL, *cp = NULL, *cp_next = NULL;
	unsigned int tries;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Empty list is a safe no-op. */
	spin_lock(&j->j_list_lock);
	__jbd2_journal_clean_checkpoint_list(j, JBD2_SHRINK_BUSY_STOP);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp);

	/*
	 * 1. JBD2_SHRINK_BUSY_STOP: T1 has [1 clean, 2 dirty, 3 clean] and T2
	 * has [4 clean, 5 clean]. Must free 1, stop at 2 without touching 3 or
	 * T2.
	 */
	checkpoint_commit_range(test, fx, 1, 3, 0x10);
	checkpoint_commit_range(test, fx, 4, 2, 0x20);
	checkpoint_sync_block(test, fx, 1);
	checkpoint_sync_block(test, fx, 3);
	checkpoint_sync_block(test, fx, 4);
	checkpoint_sync_block(test, fx, 5);

	spin_lock(&j->j_list_lock);
	t1 = j->j_checkpoint_transactions;
	t2 = t1 ? t1->t_cpnext : NULL;
	spin_unlock(&j->j_list_lock);
	KUNIT_ASSERT_NOT_NULL(test, t1);
	KUNIT_ASSERT_PTR_NE(test, t1, t2);

	cond_resched();
	spin_lock(&j->j_list_lock);
	__jbd2_journal_clean_checkpoint_list(j, JBD2_SHRINK_BUSY_STOP);
	cp = j->j_checkpoint_transactions;
	cp_next = cp ? cp->t_cpnext : NULL;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_PTR_EQ(test, cp, t1);
	KUNIT_EXPECT_PTR_EQ(test, cp_next, t2);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)4);

	/* Cleaning block 2 lets BUSY_STOP drain both T1 and T2 completely. */
	checkpoint_sync_block(test, fx, 2);
	for (tries = 0; tries < 16; tries++) {
		cond_resched();
		spin_lock(&j->j_list_lock);
		__jbd2_journal_clean_checkpoint_list(j, JBD2_SHRINK_BUSY_STOP);
		cp = j->j_checkpoint_transactions;
		spin_unlock(&j->j_list_lock);
		if (!cp)
			break;
	}
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);

	/* 2. JBD2_SHRINK_DESTROY removes all dirty buffers across txns. */
	checkpoint_commit_range(test, fx, 10, 2, 0x30);
	checkpoint_commit_range(test, fx, 12, 2, 0x40);
	for (tries = 0; tries < 16; tries++) {
		cond_resched();
		spin_lock(&j->j_list_lock);
		__jbd2_journal_clean_checkpoint_list(j, JBD2_SHRINK_DESTROY);
		cp = j->j_checkpoint_transactions;
		spin_unlock(&j->j_list_lock);
		if (!cp)
			break;
	}
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);

	/*
	 * 3. JBD2_SHRINK_BUSY_SKIP triggers WARN_ON_ONCE and skips busy
	 * buffers to free clean ones.
	 */
	checkpoint_commit_range(test, fx, 20, 2, 0x50);
	checkpoint_sync_block(test, fx, 21);

	kunit_warning_suppress(test) {
		for (tries = 0; tries < 16; tries++) {
			cond_resched();
			spin_lock(&j->j_list_lock);
			__jbd2_journal_clean_checkpoint_list(j,
						JBD2_SHRINK_BUSY_SKIP);
			cp = j->j_checkpoint_transactions;
			spin_unlock(&j->j_list_lock);
			if (percpu_counter_sum(&j->j_checkpoint_jh_count) == 1)
				break;
		}
	}
	KUNIT_EXPECT_NOT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)1);
}

static void test_checkpoint_destroy_checkpoint_unconditional(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh2, *bh3;
	handle_t *handle;
	transaction_t *cp;
	int err, stop_err;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Safe no-op on empty list. */
	jbd2_journal_destroy_checkpoint(j);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);

	/*
	 * Create two checkpoint transactions holding dirty (blk 1, 4), locked
	 * (blk 2), and running-txn-attached (blk 3) buffers.
	 */
	checkpoint_commit_range(test, fx, 1, 2, 0x10);
	checkpoint_commit_range(test, fx, 3, 2, 0x20);
	checkpoint_sync_block(test, fx, 2);

	bh2 = __getblk(fx->fs_disk->bdev, 2, fx->blocksize);
	bh3 = __getblk(fx->fs_disk->bdev, 3, fx->blocksize);
	if (!bh2 || !bh3) {
		brelse(bh2);
		brelse(bh3);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}

	handle = jbd2_journal_start(j, 1);
	if (IS_ERR(handle)) {
		brelse(bh2);
		brelse(bh3);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	err = jbd2_journal_get_write_access(handle, bh3);

	lock_buffer(bh2);
	jbd2_journal_destroy_checkpoint(j);
	unlock_buffer(bh2);

	stop_err = jbd2_journal_stop(handle);
	brelse(bh2);
	brelse(bh3);

	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp);
}

/* -------------------------------------------------------------------------
 * 3. Tail cleanup (jbd2_cleanup_journal_tail)
 */

static void test_checkpoint_cleanup_tail_aborted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 1, 0x11);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	jbd2_journal_abort(j, -EIO);
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_test_io_log_reset(fx->fs_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE,
						     true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
						     true),
			0U);
}

static void test_checkpoint_cleanup_tail_cannot_move(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	/* Fresh loaded journal: j_tail_sequence == j_transaction_sequence. */
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_test_io_log_reset(fx->fs_disk);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE,
						     true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
						     true),
			0U);

	/* Committed transaction still pinned on checkpoint list -> 1. */
	checkpoint_commit_range(test, fx, 10, 1, 0x22);
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_test_io_log_reset(fx->fs_disk);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE,
						     true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
						     true),
			0U);
}

static void
test_checkpoint_cleanup_tail_zero_blocknr_t_log_start(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 1, 0x31);
	checkpoint_commit_range(test, fx, 11, 1, 0x32);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	/* Corrupt T2->t_log_start = 0 so jbd2_journal_get_log_tail yields 0. */
	spin_lock(&j->j_list_lock);
	if (j->j_checkpoint_transactions)
		j->j_checkpoint_transactions->t_log_start = 0;
	spin_unlock(&j->j_list_lock);

	kunit_warning_suppress(test) {
		mutex_lock_io(&j->j_checkpoint_mutex);
		ret = jbd2_cleanup_journal_tail(j);
		mutex_unlock(&j->j_checkpoint_mutex);
	}

	KUNIT_EXPECT_EQ(test, ret, -EFSCORRUPTED);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EFSCORRUPTED);
}

static void test_checkpoint_cleanup_tail_zero_blocknr_j_head(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	unsigned long saved_head;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 1, 0x33);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	write_lock(&j->j_state_lock);
	saved_head = j->j_head;
	j->j_head = 0;
	write_unlock(&j->j_state_lock);

	kunit_warning_suppress(test) {
		mutex_lock_io(&j->j_checkpoint_mutex);
		ret = jbd2_cleanup_journal_tail(j);
		mutex_unlock(&j->j_checkpoint_mutex);
	}

	write_lock(&j->j_state_lock);
	j->j_head = saved_head;
	write_unlock(&j->j_state_lock);

	KUNIT_EXPECT_EQ(test, ret, -EFSCORRUPTED);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EFSCORRUPTED);
}

static void
test_checkpoint_cleanup_tail_success_with_barrier(struct kunit *test)
{
	struct jbd2_test_fx *fx_sep, *fx_single;
	journal_t *j;
	journal_superblock_t *disk_sb;
	int ret, flush_idx, sb_idx;

	/* Part A: separate disks + JBD2_BARRIER. */
	fx_sep = checkpoint_setup(test, true, true, 1);
	j = fx_sep->journal;

	/*
	 * Separate disk layout: s_first=1, s_maxlen=2048, s_sequence=1.
	 * Load sets j_tail_sequence=j_transaction_sequence=2, j_head=j_tail=1,
	 * j_free=2047. Committing 1 block uses 3 log blocks -> j_head=4,
	 * j_transaction_sequence=3.
	 */
	checkpoint_commit_range(test, fx_sep, 10, 1, 0x55);
	KUNIT_ASSERT_EQ(test,
			checkpoint_sync_and_remove_block(test, fx_sep, 10), 1);

	jbd2_test_io_log_reset(fx_sep->j_disk);
	jbd2_test_io_log_reset(fx_sep->fs_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, j->j_tail, 4UL);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, 3U);
	KUNIT_EXPECT_EQ(test, j->j_free, 2047UL);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx_sep->j_disk,
							  JBD2_TEST_SEP_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 4U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 3U);

	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx_sep->fs_disk, JBD2_IO_FLUSH,
					       true),
			1U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx_sep->j_disk, JBD2_IO_FLUSH,
					       true),
			0U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx_sep->j_disk, JBD2_IO_WRITE,
					       true, JBD2_TEST_SEP_SB_BLK,
					       REQ_FUA, true));

	/*
	 * Part B: single disk + JBD2_BARRIER verifies in the shared I/O log
	 * that JBD2_IO_FLUSH strictly precedes the REQ_FUA superblock write.
	 */
	fx_single = checkpoint_setup(test, false, true, 1);
	j = fx_single->journal;
	checkpoint_commit_range(test, fx_single, 10, 1, 0x56);
	KUNIT_ASSERT_EQ(test,
			checkpoint_sync_and_remove_block(test, fx_single, 10),
			1);

	jbd2_test_io_log_reset(fx_single->j_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, 0);
	flush_idx = find_io_event_index(fx_single->j_disk, JBD2_IO_FLUSH,
					false, 0, 0);
	sb_idx = find_io_event_index(fx_single->j_disk, JBD2_IO_WRITE,
				     true, JBD2_TEST_SINGLE_SB_BLK, REQ_FUA);
	KUNIT_EXPECT_GE(test, flush_idx, 0);
	KUNIT_EXPECT_GE(test, sb_idx, 0);
	KUNIT_EXPECT_LT(test, flush_idx, sb_idx);
}

static void
test_checkpoint_cleanup_tail_success_without_barrier(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	int ret;

	fx = checkpoint_setup(test, true, false, 1);
	j = fx->journal;
	KUNIT_ASSERT_EQ(test, j->j_flags & JBD2_BARRIER, 0UL);

	checkpoint_commit_range(test, fx, 10, 1, 0x57);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_test_io_log_reset(fx->fs_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, j->j_tail, 4UL);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, 3U);
	KUNIT_EXPECT_EQ(test, j->j_free, 2047UL);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SEP_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 4U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 3U);

	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
					       true),
			0U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE,
					       true, JBD2_TEST_SEP_SB_BLK,
					       0, true));
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE,
						true, JBD2_TEST_SEP_SB_BLK,
						REQ_FUA, true));
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE,
						true, JBD2_TEST_SEP_SB_BLK,
						REQ_PREFLUSH, true));
}

static void test_checkpoint_cleanup_tail_barrier_flush_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	unsigned long tail_before, free_before;
	tid_t seq_before;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 1, 0x58);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	tail_before = j->j_tail;
	seq_before = j->j_tail_sequence;
	free_before = j->j_free;

	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_test_io_log_reset(fx->fs_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_FLUSH,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, j->j_tail, tail_before);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, seq_before);
	KUNIT_EXPECT_EQ(test, j->j_free, free_before);

	/*
	 * The tail superblock update is skipped; only the abort path's s_errno
	 * write reaches j_disk, leaving s_start and s_sequence unchanged.
	 */
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SEP_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), (u32)tail_before);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), seq_before);
	KUNIT_EXPECT_EQ(test, (s32)be32_to_cpu(disk_sb->s_errno), -EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			1U);
}

static void test_checkpoint_cleanup_tail_sb_write_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	unsigned long tail_before, free_before;
	tid_t seq_before;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 1, 0x59);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	tail_before = j->j_tail;
	seq_before = j->j_tail_sequence;
	free_before = j->j_free;

	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, JBD2_TEST_SEP_SB_BLK,
						  JBD2_TEST_SEP_SB_BLK, 0,
						  BLK_STS_IOERR),
			0);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, j->j_tail, tail_before);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, seq_before);
	KUNIT_EXPECT_EQ(test, j->j_free, free_before);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SEP_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), (u32)tail_before);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), seq_before);
}

static void test_checkpoint_cleanup_tail_tid_wraparound(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	int ret;

	/*
	 * Start with s_sequence = 0xfffffffd so load sets
	 * j_transaction_sequence = j_tail_sequence = 0xfffffffe.
	 * Three 1-block commits produce TIDs 0xfffffffe, 0xffffffff, and 0
	 * (3 log blocks each, advancing j_head: 1 -> 4 -> 7 -> 10).
	 */
	fx = checkpoint_setup(test, true, true, 0xfffffffdU);
	j = fx->journal;
	KUNIT_ASSERT_EQ(test, j->j_tail_sequence, 0xfffffffeU);
	KUNIT_ASSERT_EQ(test, j->j_transaction_sequence, 0xfffffffeU);

	checkpoint_commit_range(test, fx, 1, 1, 0x61);
	checkpoint_commit_range(test, fx, 2, 1, 0x62);
	checkpoint_commit_range(test, fx, 3, 1, 0x63);
	KUNIT_ASSERT_EQ(test, j->j_transaction_sequence, 1U);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SEP_SB_BLK);

	/* All 3 pinned -> cannot move (1). */
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 1);

	/* Drop T1 (0xfffffffe) -> tail advances to T2 (0xffffffff). */
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 1), 1);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, 0xffffffffU);
	KUNIT_EXPECT_EQ(test, j->j_tail, 4UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 0xffffffffU);

	/* Drop T2 (0xffffffff) -> tail wraps across 32-bit boundary to 0. */
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 2), 1);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, 0U);
	KUNIT_EXPECT_EQ(test, j->j_tail, 7UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 0U);

	/* Drop T3 (0) -> tail advances to j_transaction_sequence (1). */
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 3), 1);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, 1U);
	KUNIT_EXPECT_EQ(test, j->j_tail, 10UL);
	KUNIT_EXPECT_EQ(test, j->j_free, 2047UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 1U);

	/* Nothing left to clean -> 1. */
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 1);
}

/* -------------------------------------------------------------------------
 * 4. Synchronous checkpoint (jbd2_log_do_checkpoint)
 */

static void
test_checkpoint_do_checkpoint_aborted_and_early_exit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *t2, *cp;
	tid_t t2_tid;
	int ret;

	/* 1. Idle journal (empty checkpoint list, tail stuck) -> 0, no I/O. */
	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;
	jbd2_test_io_log_reset(fx->fs_disk);
	jbd2_test_io_log_reset(fx->j_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			0U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);

	/*
	 * 2. Initial jbd2_cleanup_journal_tail() returns 0: early exit without
	 * writing or dropping the remaining checkpoint transaction T2.
	 */
	checkpoint_commit_range(test, fx, 10, 1, 0x71);
	checkpoint_commit_range(test, fx, 11, 1, 0x72);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 10), 1);

	spin_lock(&j->j_list_lock);
	t2 = j->j_checkpoint_transactions;
	t2_tid = t2 ? t2->t_tid : 0;
	spin_unlock(&j->j_list_lock);
	KUNIT_ASSERT_NOT_NULL(test, t2);

	jbd2_test_io_log_reset(fx->fs_disk);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, t2_tid);
	KUNIT_EXPECT_PTR_EQ(test, cp, t2);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);

	/*
	 * 3. Initial jbd2_cleanup_journal_tail() returns < 0 (superblock write
	 * fault): returns -EIO immediately without writing remaining T3.
	 */
	checkpoint_commit_range(test, fx, 12, 1, 0x73);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 11), 1);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, JBD2_TEST_SEP_SB_BLK,
						  JBD2_TEST_SEP_SB_BLK, 0,
						  BLK_STS_IOERR),
			0);
	jbd2_test_io_log_reset(fx->fs_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_NOT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			0U);

	/* 4. Already-aborted journal -> -EIO immediately, zero fs writes. */
	jbd2_test_io_log_reset(fx->fs_disk);
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			0U);
}

static void test_checkpoint_do_checkpoint_clean_and_mixed(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *cp;
	int ret;
	unsigned int i;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	/* 1. All buffers clean -> txn dropped with zero data writes. */
	checkpoint_commit_range(test, fx, 10, 3, 0x10);
	for (i = 0; i < 3; i++)
		checkpoint_sync_block(test, fx, 10 + i);

	jbd2_test_io_log_reset(fx->fs_disk);
	jbd2_test_io_log_reset(fx->j_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			0U);
	KUNIT_EXPECT_EQ(test, j->j_tail, j->j_head);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, j->j_transaction_sequence);
	KUNIT_EXPECT_EQ(test, j->j_free, 2047UL);

	/* 2. Mixed clean (20, 22) + dirty (21, 23) -> only dirty written. */
	checkpoint_commit_range(test, fx, 20, 4, 0x20);
	checkpoint_sync_block(test, fx, 20);
	checkpoint_sync_block(test, fx, 22);

	jbd2_test_io_log_reset(fx->fs_disk);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			2U);
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->fs_disk, JBD2_IO_WRITE,
						true, 20, 0, true));
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->fs_disk, JBD2_IO_WRITE,
					       true, 21, 0, true));
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->fs_disk, JBD2_IO_WRITE,
						true, 22, 0, true));
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->fs_disk, JBD2_IO_WRITE,
					       true, 23, 0, true));
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 20 + i)[0],
				(u8)(0x20 + i));
	KUNIT_EXPECT_EQ(test, j->j_tail, j->j_head);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, j->j_transaction_sequence);
}

struct checkpoint_batch_case {
	const char *name;
	unsigned int nr_blocks;
};

static const struct checkpoint_batch_case checkpoint_batch_cases[] = {
	{ .name = "1_block",		.nr_blocks = 1 },
	{ .name = "63_blocks",		.nr_blocks = 63 },
	{ .name = "64_blocks_exact",	.nr_blocks = 64 },
	{ .name = "65_blocks_plus1",	.nr_blocks = 65 },
	{ .name = "74_blocks_plus10",	.nr_blocks = 74 },
};

static void checkpoint_batch_case_desc(const struct checkpoint_batch_case *c,
				       char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_checkpoint_batch, checkpoint_batch_cases,
		  checkpoint_batch_case_desc);

static void test_checkpoint_do_checkpoint_batch_sizes(struct kunit *test)
{
	const struct checkpoint_batch_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	transaction_t *cp;
	unsigned int i;
	int ret;

	/* Separate disks give fs_disk 2048 dedicated blocks with no SB overlap. */
	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 0, c->nr_blocks, 0x20);
	for (i = 0; i < c->nr_blocks; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, i)[0],
				(u8)0x00);

	jbd2_test_io_log_reset(fx->fs_disk);
	jbd2_test_io_log_reset(fx->j_disk);

	cond_resched();
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			c->nr_blocks);

	for (i = 0; i < c->nr_blocks; i++) {
		u8 expected = (u8)(0x20 + (i & 0x7f));
		u8 *blk = jbd2_test_block(fx->fs_disk, i);

		KUNIT_EXPECT_EQ(test, blk[0], expected);
		KUNIT_EXPECT_EQ(test, blk[fx->blocksize - 1], expected);
	}

	KUNIT_EXPECT_EQ(test, j->j_tail, j->j_head);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, 3U);
	KUNIT_EXPECT_EQ(test, j->j_free, 2047UL);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SEP_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), (u32)j->j_head);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 3U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE,
					       true, JBD2_TEST_SEP_SB_BLK,
					       REQ_FUA, true));
}

/*
 * Verifies JBD2_NR_BATCH + 10 (74) checkpoint behavior in detail:
 * - Part A pauses in T_COMMIT_CALLBACK so the transaction stays alive after
 *   jbd2_log_do_checkpoint() removes all 74 buffers, allowing safe inspection
 *   of t_chp_stats.cs_written == 74 without UAF.
 * - Part B marks the 65th buffer (block 64, first element of the second batch)
 *   with BH_JWrite to verify that batch 1 flushes exactly 64 buffers before
 *   examining batch 2.
 */
static void
test_checkpoint_do_checkpoint_batch_74_stats_and_split(struct kunit *test)
{
	struct jbd2_test_fx *fx_a, *fx_b;
	journal_t *j;
	transaction_t *txn = NULL, *cp = NULL;
	struct journal_head *list_after = NULL;
	struct buffer_head *bh64;
	u32 cs_written = 0;
	tid_t tid = 0;
	unsigned int i;
	int ret;

	/* Part A: non-aborting observation of cs_written == 74. */
	fx_a = checkpoint_setup(test, true, true, 1);
	j = fx_a->journal;
	KUNIT_ASSERT_EQ(test, checkpoint_dirty_range(fx_a, 0, 74, 0x10), 0);

	jbd2_test_cb_gate_arm(&fx_a->commit_cb_gate);
	KUNIT_ASSERT_EQ(test, jbd2_journal_start_commit(j, &tid), 1);
	KUNIT_ASSERT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx_a->commit_cb_gate,
						     2 * HZ));

	jbd2_test_io_log_reset(fx_a->fs_disk);
	cond_resched();
	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	txn = j->j_checkpoint_transactions;
	if (txn) {
		cs_written = txn->t_chp_stats.cs_written;
		list_after = txn->t_checkpoint_list;
	}
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NOT_NULL(test, txn);
	KUNIT_EXPECT_NULL(test, list_after);
	KUNIT_EXPECT_EQ(test, cs_written, 74U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx_a->fs_disk, JBD2_IO_WRITE,
					       true),
			74U);
	for (i = 0; i < 74; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_a->fs_disk, i)[0],
				(u8)(0x10 + (i & 0x7f)));

	jbd2_test_cb_gate_release(&fx_a->commit_cb_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_wait_commit_idle(j, 2 * HZ));
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(j, tid), 0);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp);

	/* Part B: BH_JWrite on 65th buffer proves batch 1 flushed 64 buffers. */
	fx_b = checkpoint_setup(test, true, true, 1);
	j = fx_b->journal;
	checkpoint_commit_range(test, fx_b, 0, 74, 0x30);

	bh64 = __getblk(fx_b->fs_disk->bdev, 64, fx_b->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh64);
	ret = kunit_add_action_or_reset(test, restore_bh_jwrite_action, bh64);
	KUNIT_ASSERT_EQ(test, ret, 0);
	set_buffer_jwrite(bh64);

	jbd2_test_io_log_reset(fx_b->fs_disk);
	cond_resched();
	kunit_warning_suppress(test) {
		mutex_lock_io(&j->j_checkpoint_mutex);
		ret = jbd2_log_do_checkpoint(j);
		mutex_unlock(&j->j_checkpoint_mutex);
	}
	clear_buffer_jwrite(bh64);

	cs_written = 0;
	spin_lock(&j->j_list_lock);
	txn = j->j_checkpoint_transactions;
	if (txn)
		cs_written = txn->t_chp_stats.cs_written;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, -EFSCORRUPTED);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, cs_written, 64U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx_b->fs_disk, JBD2_IO_WRITE,
					       true),
			64U);
	for (i = 0; i < 64; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_b->fs_disk, i)[0],
				(u8)(0x30 + (i & 0x7f)));
	for (i = 64; i < 74; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_b->fs_disk, i)[0],
				(u8)0x00);
}

static void test_checkpoint_do_checkpoint_home_write_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	transaction_t *cp;
	unsigned long tail_before, free_before;
	tid_t seq_before;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 3, 0xaa);
	tail_before = j->j_tail;
	seq_before = j->j_tail_sequence;
	free_before = j->j_free;

	/* Fail home-block write to block 11; 10 and 12 succeed. */
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_WRITE,
						  true, 11, 11, 0,
						  BLK_STS_IOERR),
			0);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	/*
	 * Home-block write error records errseq on j_fs_dev->bd_mapping; the
	 * trailing jbd2_cleanup_journal_tail() detects it, aborts -EIO, and
	 * leaves the log tail unadvanced so recovery can replay block 11.
	 */
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EIO);
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, percpu_counter_sum(&j->j_checkpoint_jh_count),
			(s64)0);
	KUNIT_EXPECT_EQ(test, j->j_tail, tail_before);
	KUNIT_EXPECT_EQ(test, j->j_tail_sequence, seq_before);
	KUNIT_EXPECT_EQ(test, j->j_free, free_before);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SEP_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), (u32)tail_before);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), seq_before);
	KUNIT_EXPECT_EQ(test, (s32)be32_to_cpu(disk_sb->s_errno), -EIO);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xaa);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0xac);
}

static void
test_checkpoint_do_checkpoint_jwrite_flushes_batch_and_aborts(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *bh12;
	transaction_t *txn;
	u32 cs_written = 0;
	int ret;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	/* Commit [10, 11, 12, 13]; set BH_JWrite on 12 (3rd buffer). */
	checkpoint_commit_range(test, fx, 10, 4, 0xa0);

	bh12 = __getblk(fx->fs_disk->bdev, 12, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh12);
	ret = kunit_add_action_or_reset(test, restore_bh_jwrite_action, bh12);
	KUNIT_ASSERT_EQ(test, ret, 0);
	set_buffer_jwrite(bh12);

	jbd2_test_io_log_reset(fx->fs_disk);
	cond_resched();
	kunit_warning_suppress(test) {
		mutex_lock_io(&j->j_checkpoint_mutex);
		ret = jbd2_log_do_checkpoint(j);
		mutex_unlock(&j->j_checkpoint_mutex);
	}
	clear_buffer_jwrite(bh12);

	spin_lock(&j->j_list_lock);
	txn = j->j_checkpoint_transactions;
	if (txn)
		cs_written = txn->t_chp_stats.cs_written;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_EQ(test, ret, -EFSCORRUPTED);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EFSCORRUPTED);
	KUNIT_EXPECT_NOT_NULL(test, txn);
	KUNIT_EXPECT_EQ(test, cs_written, 2U);
	KUNIT_EXPECT_NULL(test, j->j_chkpt_bhs[0]);
	KUNIT_EXPECT_NULL(test, j->j_chkpt_bhs[1]);

	/* Already-batched buffers 10 and 11 were flushed; 12 and 13 were not. */
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			2U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xa0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0xa1);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x00);
}

/* -------------------------------------------------------------------------
 * 5. Waiting for log space (__jbd2_log_wait_for_space, single-thread)
 */

static void
test_checkpoint_wait_for_space_sufficient_and_reserve_boundary(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *cp;
	unsigned long nblocks, orig_free, free_at_boundary, free_below_boundary;
	bool held_write_1, cp_locked_1, held_write_2, cp_locked_2;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Commit 1 block (uses 3 log blocks) so checkpointing reclaims 3 blocks. */
	checkpoint_commit_range(test, fx, 10, 1, 0x66);
	nblocks = j->j_max_transaction_buffers;

	/*
	 * Exact 32-block reserve boundary: j_free == nblocks + 32 gives
	 * jbd2_log_space_left() == nblocks -> returns immediately with
	 * j_state_lock still write-locked and without touching checkpoints.
	 */
	write_lock(&j->j_state_lock);
	orig_free = j->j_free;
	j->j_free = nblocks + 32;
	__jbd2_log_wait_for_space(j);
	held_write_1 = lockdep_is_held_type(&j->j_state_lock, 0);
	cp_locked_1 = mutex_is_locked(&j->j_checkpoint_mutex);
	free_at_boundary = j->j_free;
	j->j_free = orig_free;
	write_unlock(&j->j_state_lock);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_TRUE(test, held_write_1);
	KUNIT_EXPECT_FALSE(test, cp_locked_1);
	KUNIT_EXPECT_EQ(test, free_at_boundary, nblocks + 32);
	KUNIT_EXPECT_NOT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);

	/*
	 * 1 block below boundary: j_free == nblocks + 31 gives
	 * jbd2_log_space_left() == nblocks - 1 < nblocks -> checkpoints T1,
	 * reclaiming 3 blocks (j_free -> nblocks + 34).
	 */
	write_lock(&j->j_state_lock);
	j->j_free = nblocks + 31;
	__jbd2_log_wait_for_space(j);
	held_write_2 = lockdep_is_held_type(&j->j_state_lock, 0);
	cp_locked_2 = mutex_is_locked(&j->j_checkpoint_mutex);
	free_below_boundary = j->j_free;
	j->j_free = j->j_last - j->j_first;
	write_unlock(&j->j_state_lock);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_TRUE(test, held_write_2);
	KUNIT_EXPECT_FALSE(test, cp_locked_2);
	KUNIT_EXPECT_EQ(test, free_below_boundary, nblocks + 34);
	KUNIT_EXPECT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x66);
}

static void test_checkpoint_wait_for_space_aborted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *cp;
	unsigned long orig_free;
	bool held_write, cp_locked;

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	checkpoint_commit_range(test, fx, 10, 1, 0x67);
	jbd2_journal_abort(j, -EIO);
	jbd2_test_io_log_reset(fx->fs_disk);

	write_lock(&j->j_state_lock);
	orig_free = j->j_free;
	j->j_free = 0;
	__jbd2_log_wait_for_space(j);
	held_write = lockdep_is_held_type(&j->j_state_lock, 0);
	cp_locked = mutex_is_locked(&j->j_checkpoint_mutex);
	j->j_free = orig_free;
	write_unlock(&j->j_state_lock);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_TRUE(test, held_write);
	KUNIT_EXPECT_FALSE(test, cp_locked);
	KUNIT_EXPECT_NOT_NULL(test, cp);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_WRITE,
					       true),
			0U);
}

static void
test_checkpoint_wait_for_space_checkpoints_to_reclaim(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	transaction_t *t2, *cp;
	tid_t t2_tid;
	unsigned long nblocks, orig_free, free_after;
	tid_t tail_seq_after;
	bool held_write, cp_locked;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	/* Commit T1 (4 log blocks) and T2 (4 log blocks). */
	checkpoint_commit_range(test, fx, 10, 2, 0x51);
	checkpoint_commit_range(test, fx, 12, 2, 0x53);

	spin_lock(&j->j_list_lock);
	t2 = j->j_checkpoint_transactions ?
	     j->j_checkpoint_transactions->t_cpnext : NULL;
	t2_tid = t2 ? t2->t_tid : 0;
	spin_unlock(&j->j_list_lock);
	KUNIT_ASSERT_NOT_NULL(test, t2);

	nblocks = j->j_max_transaction_buffers;
	write_lock(&j->j_state_lock);
	orig_free = j->j_free;
	j->j_free = nblocks + 30;
	__jbd2_log_wait_for_space(j);
	held_write = lockdep_is_held_type(&j->j_state_lock, 0);
	cp_locked = mutex_is_locked(&j->j_checkpoint_mutex);
	free_after = j->j_free;
	tail_seq_after = j->j_tail_sequence;
	j->j_free = orig_free + 4;
	write_unlock(&j->j_state_lock);

	spin_lock(&j->j_list_lock);
	cp = j->j_checkpoint_transactions;
	spin_unlock(&j->j_list_lock);

	KUNIT_EXPECT_TRUE(test, held_write);
	KUNIT_EXPECT_FALSE(test, cp_locked);
	KUNIT_EXPECT_EQ(test, free_after, nblocks + 34);
	KUNIT_EXPECT_EQ(test, tail_seq_after, t2_tid);
	KUNIT_EXPECT_PTR_EQ(test, cp, t2);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x51);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x52);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x00);
}

static void
test_checkpoint_wait_for_space_cleans_tail_when_cp_empty(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	unsigned long nblocks, free_after, tail_after, head_after;
	tid_t tail_seq_after, txn_seq_after;
	bool held_write, cp_locked;

	fx = checkpoint_setup(test, true, true, 1);
	j = fx->journal;

	/* Commit 2 blocks (4 log blocks), then empty checkpoint list manually. */
	checkpoint_commit_range(test, fx, 20, 2, 0x61);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 20), 0);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 21), 1);

	jbd2_test_io_log_reset(fx->fs_disk);
	jbd2_test_io_log_reset(fx->j_disk);

	nblocks = j->j_max_transaction_buffers;
	write_lock(&j->j_state_lock);
	j->j_free = nblocks + 30;
	__jbd2_log_wait_for_space(j);
	held_write = lockdep_is_held_type(&j->j_state_lock, 0);
	cp_locked = mutex_is_locked(&j->j_checkpoint_mutex);
	free_after = j->j_free;
	tail_after = j->j_tail;
	head_after = j->j_head;
	tail_seq_after = j->j_tail_sequence;
	txn_seq_after = j->j_transaction_sequence;
	j->j_free = j->j_last - j->j_first;
	write_unlock(&j->j_state_lock);

	KUNIT_EXPECT_TRUE(test, held_write);
	KUNIT_EXPECT_FALSE(test, cp_locked);
	KUNIT_EXPECT_EQ(test, free_after, nblocks + 34);
	KUNIT_EXPECT_EQ(test, tail_after, head_after);
	KUNIT_EXPECT_EQ(test, tail_seq_after, txn_seq_after);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
					       true),
			1U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE,
					       true, JBD2_TEST_SEP_SB_BLK,
					       REQ_FUA, true));

	/*
	 * Also verify tail-cleanup superblock write error aborts the journal
	 * and lets __jbd2_log_wait_for_space() exit cleanly on the next check.
	 */
	checkpoint_commit_range(test, fx, 22, 1, 0x62);
	KUNIT_ASSERT_EQ(test, checkpoint_sync_and_remove_block(test, fx, 22), 1);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, JBD2_TEST_SEP_SB_BLK,
						  JBD2_TEST_SEP_SB_BLK, 0,
						  BLK_STS_IOERR),
			0);

	write_lock(&j->j_state_lock);
	j->j_free = 0;
	__jbd2_log_wait_for_space(j);
	held_write = lockdep_is_held_type(&j->j_state_lock, 0);
	cp_locked = mutex_is_locked(&j->j_checkpoint_mutex);
	write_unlock(&j->j_state_lock);

	KUNIT_EXPECT_TRUE(test, held_write);
	KUNIT_EXPECT_FALSE(test, cp_locked);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -EIO);
}

static void
test_checkpoint_wait_for_space_no_progress_aborts_enospc(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	journal_superblock_t *disk_sb;
	unsigned long orig_free;
	bool held_write, cp_locked;

	/*
	 * Fresh loaded journal: empty checkpoint list, tail stuck, and no
	 * committing transaction. Setting j_free = 0 leaves no way to reclaim
	 * space, triggering unconditional WARN_ON(1) and -ENOSPC abort.
	 */
	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	kunit_warning_suppress(test) {
		write_lock(&j->j_state_lock);
		orig_free = j->j_free;
		j->j_free = 0;
		__jbd2_log_wait_for_space(j);
		held_write = lockdep_is_held_type(&j->j_state_lock, 0);
		cp_locked = mutex_is_locked(&j->j_checkpoint_mutex);
		j->j_free = orig_free;
		write_unlock(&j->j_state_lock);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}

	KUNIT_EXPECT_TRUE(test, held_write);
	KUNIT_EXPECT_FALSE(test, cp_locked);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(j));
	KUNIT_EXPECT_EQ(test, j->j_errno, -ENOSPC);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, (s32)be32_to_cpu(disk_sb->s_errno), -ENOSPC);
}

/*
 * Bounded regression test for an unmapped journal superblock buffer during
 * tail cleanup: jbd2_write_superblock() returning -EIO without aborting the
 * journal would trap __jbd2_log_wait_for_space() in an infinite loop.
 */
static void
test_checkpoint_unmapped_sb_aborts_on_tail_cleanup(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_t *j;
	struct buffer_head *sb_bh;
	handle_t *handle;
	bool aborted, sb_locked;
	int ret;

	jbd2_test_known_bug(test,
			    "jbd2_write_superblock() returns -EIO without aborting when !buffer_mapped(j_sb_buffer)");

	fx = checkpoint_setup(test, false, true, 1);
	j = fx->journal;

	/* Commit an empty txn so checkpoint list is empty and tail can move. */
	handle = jbd2_journal_start(j, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	ret = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(j), 0);

	/*
	 * Register a cleanup action to re-set BH_Mapped on j_sb_buffer before
	 * journal teardown runs (LIFO order).
	 */
	sb_bh = j->j_sb_buffer;
	KUNIT_ASSERT_NOT_NULL(test, sb_bh);
	get_bh(sb_bh);
	ret = kunit_add_action_or_reset(test, restore_sb_mapped_action, sb_bh);
	KUNIT_ASSERT_EQ(test, ret, 0);

	clear_buffer_mapped(sb_bh);

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_cleanup_journal_tail(j);
	mutex_unlock(&j->j_checkpoint_mutex);

	aborted = !!is_journal_aborted(j);
	sb_locked = buffer_locked(sb_bh);
	set_buffer_mapped(sb_bh);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, sb_locked);
	KUNIT_EXPECT_TRUE(test, aborted);

	/*
	 * Only invoke __jbd2_log_wait_for_space() once aborted is true so an
	 * unfixed kernel fails the expectation above instead of hanging.
	 */
	if (aborted) {
		bool held_write, cp_locked;

		write_lock(&j->j_state_lock);
		j->j_free = 0;
		__jbd2_log_wait_for_space(j);
		held_write = lockdep_is_held_type(&j->j_state_lock, 0);
		cp_locked = mutex_is_locked(&j->j_checkpoint_mutex);
		write_unlock(&j->j_state_lock);

		KUNIT_EXPECT_TRUE(test, held_write);
		KUNIT_EXPECT_FALSE(test, cp_locked);
	}
}

/* Phase 8: concurrency ([2nd-thread], [pause-gate]) and [anon-sb] tests. */

static int cp_p8_worker_force_commit_fn(void *arg)
{
	return jbd2_journal_force_commit(arg);
}

static int cp_p8_worker_do_checkpoint_fn(void *arg)
{
	journal_t *j = arg;
	int ret;

	mutex_lock_io(&j->j_checkpoint_mutex);
	ret = jbd2_log_do_checkpoint(j);
	mutex_unlock(&j->j_checkpoint_mutex);
	return ret;
}

static int cp_p8_worker_wait_for_space_fn(void *arg)
{
	journal_t *j = arg;

	write_lock(&j->j_state_lock);
	__jbd2_log_wait_for_space(j);
	write_unlock(&j->j_state_lock);
	return 0;
}

static void test_remove_checkpoint_last_buf_non_finished_txn(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	struct buffer_head *bh;
	struct journal_head *jh;
	transaction_t *cp_txn = NULL;
	int ret = -1, txn_state = -1;
	bool only_buf = false;
	bool list_empty_after = false;
	bool txn_kept = false;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x81), 0);

	bh = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	/* Pause kjournald2 in T_COMMIT_CALLBACK before T_FINISHED. */
	jbd2_test_cb_gate_arm(&fx->commit_cb_gate);
	w = jbd2_test_worker_start(test, fx, cp_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx->commit_cb_gate,
						     2 * HZ));

	/* Clean the buffer so teardown sees no dirty page left behind. */
	KUNIT_EXPECT_EQ(test, sync_dirty_buffer(bh), 0);

	spin_lock(&fx->journal->j_list_lock);
	cp_txn = fx->journal->j_checkpoint_transactions;
	if (cp_txn && cp_txn->t_checkpoint_list) {
		jh = cp_txn->t_checkpoint_list;
		txn_state = cp_txn->t_state;
		only_buf = (jh->b_cpnext == jh);

		/*
		 * Removing the last buffer of a non-T_FINISHED transaction
		 * empties t_checkpoint_list and returns 0 without dropping or
		 * freeing the transaction.
		 */
		ret = __jbd2_journal_remove_checkpoint(jh);
		list_empty_after = (cp_txn->t_checkpoint_list == NULL);
		txn_kept = (fx->journal->j_checkpoint_transactions == cp_txn);
	}
	spin_unlock(&fx->journal->j_list_lock);

	KUNIT_EXPECT_NOT_NULL(test, cp_txn);
	KUNIT_EXPECT_EQ(test, txn_state, T_COMMIT_CALLBACK);
	KUNIT_EXPECT_TRUE(test, only_buf);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, list_empty_after);
	KUNIT_EXPECT_TRUE(test, txn_kept);
	KUNIT_EXPECT_EQ(test,
			percpu_counter_sum(&fx->journal->j_checkpoint_jh_count),
			(s64)0);

	/*
	 * Releasing commit_cb_gate lets kjournald2 transition cp_txn to
	 * T_FINISHED, observe t_checkpoint_list == NULL, and drop/free it.
	 */
	jbd2_test_cb_gate_release(&fx->commit_cb_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	spin_lock(&fx->journal->j_list_lock);
	cp_txn = fx->journal->j_checkpoint_transactions;
	spin_unlock(&fx->journal->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp_txn);

	brelse(bh);
}

static void test_log_do_checkpoint_relogged_buffer_forces_commit(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	struct buffer_head *bh_a, *bh_b, *bh_first, *bh_second;
	transaction_t *t1 = NULL;
	tid_t t1_tid = 0, tail_seq;
	handle_t *h;
	u32 forced_count = 0;
	bool flushed_first;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	bh_a = __getblk(fx->fs_disk->bdev, 10, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh_a);
	bh_b = __getblk(fx->fs_disk->bdev, 11, JBD2_TEST_DEFAULT_BLKSIZE);
	if (!bh_b) {
		brelse(bh_a);
		KUNIT_FAIL_AND_ABORT(test, "__getblk(bh_b) failed");
	}

	/* Commit two dirty buffers in T1 so both sit on T1->t_checkpoint_list. */
	h = jbd2_journal_start(fx->journal, 2);
	if (IS_ERR(h)) {
		KUNIT_FAIL(test, "jbd2_journal_start(T1) failed: %ld",
			   PTR_ERR(h));
		goto out_bhs;
	}
	t1_tid = h->h_transaction->t_tid;

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_a), 0);
	memset(bh_a->b_data, 0x31, JBD2_TEST_DEFAULT_BLKSIZE);
	set_buffer_uptodate(bh_a);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_a), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_b), 0);
	memset(bh_b->b_data, 0x32, JBD2_TEST_DEFAULT_BLKSIZE);
	set_buffer_uptodate(bh_b);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_b), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	if (jbd2_journal_force_commit(fx->journal)) {
		KUNIT_FAIL(test, "force_commit(T1) failed");
		goto out_bhs;
	}

	/* Inspect checkpoint list order so the 2nd buffer is the relogged one. */
	spin_lock(&fx->journal->j_list_lock);
	t1 = fx->journal->j_checkpoint_transactions;
	bh_first = t1 && t1->t_checkpoint_list ?
		   jh2bh(t1->t_checkpoint_list) : NULL;
	bh_second = t1 && t1->t_checkpoint_list ?
		    jh2bh(t1->t_checkpoint_list->b_cpnext) : NULL;
	spin_unlock(&fx->journal->j_list_lock);
	if (!bh_first || !bh_second || bh_first == bh_second) {
		KUNIT_FAIL(test, "unexpected T1 checkpoint list");
		goto out_bhs;
	}

	/*
	 * Relog bh_second in T2 and keep h open so kjournald2 cannot complete
	 * T2 until we stop h; meanwhile jbd2_log_do_checkpoint() must batch
	 * bh_first, flush that batch, bump cs_forced_to_close, request T2
	 * commit, drop j_checkpoint_mutex, and sleep on j_wait_done_commit.
	 */
	h = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(h)) {
		KUNIT_FAIL(test, "jbd2_journal_start(T2) failed: %ld",
			   PTR_ERR(h));
		goto out_bhs;
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_second), 0);
	memset(bh_second->b_data, 0x39, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_second), 0);

	jbd2_test_io_log_reset(fx->fs_disk);
	w = jbd2_test_worker_start(test, fx, cp_p8_worker_do_checkpoint_fn,
				   fx->journal);

	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_worker_wait_wq(w,
						   &fx->journal->j_wait_done_commit,
						   2 * HZ));
	KUNIT_EXPECT_FALSE(test, completion_done(&w->done));
	KUNIT_EXPECT_FALSE(test,
			   mutex_is_locked(&fx->journal->j_checkpoint_mutex));

	flushed_first = jbd2_test_io_log_has(fx->fs_disk, JBD2_IO_WRITE, true,
					     bh_first->b_blocknr, 0, true);
	KUNIT_EXPECT_TRUE(test, flushed_first);

	spin_lock(&fx->journal->j_list_lock);
	if (fx->journal->j_checkpoint_transactions == t1)
		forced_count = t1->t_chp_stats.cs_forced_to_close;
	spin_unlock(&fx->journal->j_list_lock);
	KUNIT_EXPECT_EQ(test, forced_count, 1U);

	/* Stopping h lets T2 commit and unblocks jbd2_log_do_checkpoint(). */
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/* T1 is dropped and log tail advanced past T1. */
	read_lock(&fx->journal->j_state_lock);
	tail_seq = fx->journal->j_tail_sequence;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_TRUE(test, tid_gt(tail_seq, t1_tid));

out_bhs:
	brelse(bh_a);
	brelse(bh_b);
}

static void test_log_do_checkpoint_locked_buffer_waits_and_retries(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	struct buffer_head *bh_a, *bh_b, *bh_first, *bh_locked;
	transaction_t *t1, *cp_after;
	handle_t *h;
	unsigned long deadline;
	int ref_before;
	bool waiter_observed = false;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	bh_a = __getblk(fx->fs_disk->bdev, 12, JBD2_TEST_DEFAULT_BLKSIZE);
	KUNIT_ASSERT_NOT_NULL(test, bh_a);
	bh_b = __getblk(fx->fs_disk->bdev, 13, JBD2_TEST_DEFAULT_BLKSIZE);
	if (!bh_b) {
		brelse(bh_a);
		KUNIT_FAIL_AND_ABORT(test, "__getblk(bh_b) failed");
	}

	h = jbd2_journal_start(fx->journal, 2);
	if (IS_ERR(h)) {
		KUNIT_FAIL(test, "jbd2_journal_start(T1) failed: %ld",
			   PTR_ERR(h));
		goto out_bhs;
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_a), 0);
	memset(bh_a->b_data, 0x76, JBD2_TEST_DEFAULT_BLKSIZE);
	set_buffer_uptodate(bh_a);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_a), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bh_b), 0);
	memset(bh_b->b_data, 0x77, JBD2_TEST_DEFAULT_BLKSIZE);
	set_buffer_uptodate(bh_b);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bh_b), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	if (jbd2_journal_force_commit(fx->journal)) {
		KUNIT_FAIL(test, "force_commit(T1) failed");
		goto out_bhs;
	}

	spin_lock(&fx->journal->j_list_lock);
	t1 = fx->journal->j_checkpoint_transactions;
	bh_first = t1 && t1->t_checkpoint_list ?
		   jh2bh(t1->t_checkpoint_list) : NULL;
	bh_locked = t1 && t1->t_checkpoint_list ?
		    jh2bh(t1->t_checkpoint_list->b_cpnext) : NULL;
	spin_unlock(&fx->journal->j_list_lock);
	if (!bh_first || !bh_locked || bh_first == bh_locked) {
		KUNIT_FAIL(test, "unexpected T1 checkpoint list");
		goto out_bhs;
	}

	/*
	 * Lock bh_locked: worker batches bh_first, hits !trylock_buffer() on
	 * bh_locked, bumps bh_locked->b_count, and sleeps in wait_on_buffer().
	 */
	ref_before = atomic_read(&bh_locked->b_count);
	lock_buffer(bh_locked);

	w = jbd2_test_worker_start(test, fx, cp_p8_worker_do_checkpoint_fn,
				   fx->journal);

	deadline = jiffies + 2 * HZ;
	while (time_before(jiffies, deadline)) {
		if (atomic_read(&bh_locked->b_count) > ref_before &&
		    wq_has_sleeper(bit_waitqueue(&bh_locked->b_state,
						 BH_Lock))) {
			waiter_observed = true;
			break;
		}
		if (completion_done(&w->done))
			break;
		cond_resched();
		schedule_timeout_uninterruptible(1);
	}

	KUNIT_EXPECT_TRUE(test, waiter_observed);
	KUNIT_EXPECT_FALSE(test, completion_done(&w->done));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_locked->b_count),
			ref_before + 1);

	/* Unlock bh_locked so worker flushes batch, retries, and finishes T1. */
	unlock_buffer(bh_locked);

	/*
	 * After completion, both the temporary wait_on_buffer() reference and
	 * the detached journal_head (BH_JBD) reference must be released.
	 */
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_locked));
	KUNIT_EXPECT_LE(test, atomic_read(&bh_locked->b_count),
			ref_before - 1);
	KUNIT_EXPECT_GE(test, atomic_read(&bh_locked->b_count), 1);

	spin_lock(&fx->journal->j_list_lock);
	cp_after = fx->journal->j_checkpoint_transactions;
	spin_unlock(&fx->journal->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp_after);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x76);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x77);

out_bhs:
	brelse(bh_a);
	brelse(bh_b);
}

static void test_log_wait_for_space_tail_stuck_waits_committing_txn(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w_wait;
	tid_t tid1 = 0;
	unsigned long delta = 0, target_free;
	unsigned long space_left;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/*
	 * Start T1 asynchronously via jbd2_journal_start_commit() (so nobody
	 * else sleeps on j_wait_done_commit) and pause T1 in T_COMMIT_JFLUSH
	 * on the synchronous commit record. T1 has t_tid == j_tail_sequence
	 * and j_checkpoint_transactions == NULL.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 14, 0x91), 0);

	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, &tid1), 1);
	KUNIT_EXPECT_NE(test, tid1, 0U);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	/*
	 * Temporarily lower j_free so jbd2_log_space_left() is below
	 * j_max_transaction_buffers while keeping j_free well above 1.
	 * Because j_checkpoint_transactions == NULL and T1->t_tid ==
	 * j_tail_sequence, jbd2_cleanup_journal_tail() returns 1 (tail stuck)
	 * and __jbd2_log_wait_for_space() must drop j_checkpoint_mutex and be
	 * the sole waiter sleeping on j_wait_done_commit waiting for T1.
	 */
	target_free = fx->journal->j_max_transaction_buffers;
	write_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_free > target_free) {
		delta = fx->journal->j_free - target_free;
		fx->journal->j_free -= delta;
	}
	space_left = jbd2_log_space_left(fx->journal);
	write_unlock(&fx->journal->j_state_lock);

	KUNIT_EXPECT_LT(test, space_left,
			(unsigned long)fx->journal->j_max_transaction_buffers);

	w_wait = jbd2_test_worker_start(test, fx,
					cp_p8_worker_wait_for_space_fn,
					fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_worker_wait_wq(w_wait,
						   &fx->journal->j_wait_done_commit,
						   2 * HZ));
	KUNIT_EXPECT_FALSE(test, completion_done(&w_wait->done));
	KUNIT_EXPECT_FALSE(test,
			   mutex_is_locked(&fx->journal->j_checkpoint_mutex));

	/* Always restore j_free and release gate before joining worker. */
	write_lock(&fx->journal->j_state_lock);
	fx->journal->j_free += delta;
	write_unlock(&fx->journal->j_state_lock);
	jbd2_test_gate_release(fx->j_disk);

	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w_wait, 2 * HZ));
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, tid1), 0);
	KUNIT_EXPECT_EQ(test, w_wait->ret, 0);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_FALSE(test,
			   mutex_is_locked(&fx->journal->j_checkpoint_mutex));
}

static struct kunit_case jbd2_checkpoint_test_cases[] = {
	KUNIT_CASE(test_checkpoint_list_order_after_commit),
	KUNIT_CASE(test_checkpoint_remove_checkpoint_paths),
	KUNIT_CASE(test_checkpoint_remove_non_finished_txn),
	KUNIT_CASE(test_checkpoint_try_remove_checkpoint_paths),
	KUNIT_CASE(test_checkpoint_drop_transaction_unlink_positions),
	KUNIT_CASE(test_checkpoint_shrink_empty_and_budget),
	KUNIT_CASE(test_checkpoint_shrink_multi_txn_cursor_and_reset),
	KUNIT_CASE(test_checkpoint_shrink_busy_skip_and_prefix),
	KUNIT_CASE(test_checkpoint_clean_list_modes),
	KUNIT_CASE(test_checkpoint_destroy_checkpoint_unconditional),
	KUNIT_CASE(test_checkpoint_cleanup_tail_aborted),
	KUNIT_CASE(test_checkpoint_cleanup_tail_cannot_move),
	KUNIT_CASE(test_checkpoint_cleanup_tail_zero_blocknr_t_log_start),
	KUNIT_CASE(test_checkpoint_cleanup_tail_zero_blocknr_j_head),
	KUNIT_CASE(test_checkpoint_cleanup_tail_success_with_barrier),
	KUNIT_CASE(test_checkpoint_cleanup_tail_success_without_barrier),
	KUNIT_CASE(test_checkpoint_cleanup_tail_barrier_flush_err),
	KUNIT_CASE(test_checkpoint_cleanup_tail_sb_write_err),
	KUNIT_CASE(test_checkpoint_cleanup_tail_tid_wraparound),
	KUNIT_CASE(test_checkpoint_do_checkpoint_aborted_and_early_exit),
	KUNIT_CASE(test_checkpoint_do_checkpoint_clean_and_mixed),
	KUNIT_CASE_PARAM(test_checkpoint_do_checkpoint_batch_sizes,
			 jbd2_checkpoint_batch_gen_params),
	KUNIT_CASE(test_checkpoint_do_checkpoint_batch_74_stats_and_split),
	KUNIT_CASE(test_checkpoint_do_checkpoint_home_write_err),
	KUNIT_CASE(test_checkpoint_do_checkpoint_jwrite_flushes_batch_and_aborts),
	KUNIT_CASE(test_checkpoint_wait_for_space_sufficient_and_reserve_boundary),
	KUNIT_CASE(test_checkpoint_wait_for_space_aborted),
	KUNIT_CASE(test_checkpoint_wait_for_space_checkpoints_to_reclaim),
	KUNIT_CASE(test_checkpoint_wait_for_space_cleans_tail_when_cp_empty),
	KUNIT_CASE(test_checkpoint_wait_for_space_no_progress_aborts_enospc),
	KUNIT_CASE(test_checkpoint_unmapped_sb_aborts_on_tail_cleanup),
	/* Phase 8: concurrency and anon-sb tests. */
	KUNIT_CASE(test_remove_checkpoint_last_buf_non_finished_txn),
	KUNIT_CASE(test_log_do_checkpoint_relogged_buffer_forces_commit),
	KUNIT_CASE(test_log_do_checkpoint_locked_buffer_waits_and_retries),
	KUNIT_CASE(test_log_wait_for_space_tail_stuck_waits_committing_txn),
	{}
};

static struct kunit_suite jbd2_checkpoint_test_suite = {
	.name = "jbd2_checkpoint_test",
	.test_cases = jbd2_checkpoint_test_cases,
};

kunit_test_suites(&jbd2_checkpoint_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/checkpoint.c");
MODULE_LICENSE("GPL");
