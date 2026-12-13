// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/journal.c and include/linux/jbd2.h.
 */

#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/jbd2.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/percpu_counter.h>
#include <linux/sched.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/wait.h>

#include "jbd2-test-lib.h"

struct blksize_case {
	const char *name;
	u32 blocksize;
};

static const struct blksize_case blksize_cases[] = {
	{ .name = "1k", .blocksize = 1024 },
	{ .name = "2k", .blocksize = 2048 },
	{ .name = "4k", .blocksize = 4096 },
};

static void blksize_case_desc(const struct blksize_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_blksize, blksize_cases, blksize_case_desc);

static void test_smoke_load_commit_destroy(struct kunit *test)
{
	const struct blksize_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	u8 *blk;
	int err;

	fx = jbd2_test_fx_create(test, c->blocksize, false, 0, 0);
	jbd2_test_sb_params_default(&p, c->blocksize, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	err = jbd2_test_journal_block(fx, 10, 0x5a);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	blk = jbd2_test_block(fx->fs_disk, 10);
	KUNIT_EXPECT_EQ(test, blk[0], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, blk[c->blocksize - 1], (u8)0x5a);
}

static void test_smoke_crash_snapshot_and_recover(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	u8 *snap;
	u8 *blk;
	tid_t seq_before;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 7;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	seq_before = fx->journal->j_transaction_sequence;
	KUNIT_EXPECT_EQ(test, seq_before, 8U);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 12, 0xc3), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/*
	 * Snapshot before checkpointing: block 12 is still zero in the FS
	 * home location, while the committed transaction is in the log.
	 */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
	snap = jbd2_test_snapshot(test, fx->j_disk);

	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	blk = jbd2_test_block(fx->fs_disk, 12);
	KUNIT_EXPECT_EQ(test, blk[0], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, blk[JBD2_TEST_DEFAULT_BLKSIZE - 1], (u8)0xc3);
	/* Recovery skips one TID beyond end_transaction (8 -> end 9 -> 10). */
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 10U);
}

static void test_smoke_write_fault_aborts_commit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 14, 0x33), 0);

	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, JBD2_TEST_SINGLE_JFIRST,
						  JBD2_TEST_SINGLE_JMAXLEN - 1,
						  0, BLK_STS_IOERR),
			0);

	err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_journal_errno(fx->journal), -EROFS);
}

static void test_smoke_sparse_64bit_block(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	u8 *buf;

	/*
	 * Separate dense journal disk + sparse 64-bit FS disk on 1 KiB blocks
	 * (§4.1, §3 item 12).
	 */
	fx = jbd2_test_fx_create(test, 1024, true, 0, JBD2_TEST_DISK_SPARSE);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			       JBD2_FEATURE_INCOMPAT_CSUM_V3;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test,
			jbd2_test_journal_block(fx, JBD2_TEST_SPARSE_HIGH_BLK,
						0x7b),
			0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_flush(fx->journal, 0), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	jbd2_test_block_read(fx->fs_disk, JBD2_TEST_SPARSE_HIGH_BLK, buf);
	KUNIT_EXPECT_EQ(test, buf[0], (u8)0x7b);
	KUNIT_EXPECT_EQ(test, buf[1023], (u8)0x7b);
}

static void test_smoke_discard_and_zeroout(struct kunit *test)
{
	struct jbd2_test_fx *fx, *fx_nodisc;
	struct jbd2_test_sb_params p;

	/* Disk with discard + poison support. */
	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
				 JBD2_TEST_DISK_DISCARD |
				 JBD2_TEST_DISK_DISCARD_POISON, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 8, 0x11), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			0);
	KUNIT_EXPECT_GT(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_DISCARD,
					       true),
			0U);
	KUNIT_EXPECT_GT(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_FLUSH, true),
			0U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_block(fx->j_disk, JBD2_TEST_SINGLE_JFIRST)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_ZEROOUT),
			0);
	KUNIT_EXPECT_GT(test,
			jbd2_test_io_log_count(fx->j_disk,
					       JBD2_IO_WRITE_ZEROES, true),
			0U);
	KUNIT_EXPECT_GT(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_FLUSH, true),
			0U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_block(fx->j_disk, JBD2_TEST_SINGLE_JFIRST)[0],
			(u8)0x00);

	/* Disk without discard returns -EOPNOTSUPP. */
	fx_nodisc = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					0, 0);
	jbd2_test_format(fx_nodisc->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_nodisc), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx_nodisc), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx_nodisc->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			-EOPNOTSUPP);
}

static void test_smoke_image_builder_recovery(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	payload = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	memset(payload, 0x9e, JBD2_TEST_DEFAULT_BLKSIZE);

	tag.blocknr = 20;
	tag.flags = 0;
	tag.data = payload;

	jbd2_img_write_descriptor(fx->j_disk, JBD2_TEST_SINGLE_JFIRST, 10,
				  p.s_feature_incompat, p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, JBD2_TEST_SINGLE_JFIRST + 1, payload,
			    JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, JBD2_TEST_SINGLE_JFIRST + 2, 10,
			      p.s_feature_compat, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 20)[0], (u8)0x9e);
	/* Recovery skips one TID beyond end_transaction (10 -> end 11 -> 12). */
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

static void test_smoke_inode_journal_lifecycle(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *j_inode;

	/*
	 * Register disk -> anon_sb -> fx so LIFO cleanup destroys the journal
	 * (calling iput on j_inode) before anon_sb evicts inodes and
	 * deactivates the superblock.
	 */
	disk = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE,
				     JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	asb = jbd2_test_anon_sb_create(test, disk);
	asb->bmap_cfg.phys_base = 64;
	j_inode = jbd2_test_create_journal_inode(test, asb, 1536, true);

	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 64, 1536);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.sb_blk = 64;		/* physical block for inode logical block 0 */
	p.s_first = 1;		/* logical block 1 inside journal inode */
	p.s_maxlen = 1536;
	p.s_head = 1;
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open_inode(fx, j_inode), 0);
	KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_inode, j_inode);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 5, 0x42), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 5)[0], (u8)0x42);
}

static void test_smoke_anon_sb_folio_invalidate(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *inode;
	struct folio *folio;
	struct buffer_head *head, *bh;
	handle_t *handle;
	size_t fsz;
	unsigned int nbufs;
	int err;

	disk = jbd2_test_disk_create(test, 1024, JBD2_TEST_DEFAULT_DISK_BLOCKS,
				     0);
	asb = jbd2_test_anon_sb_create(test, disk);
	inode = jbd2_test_create_data_inode(test, asb, PAGE_SIZE);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk,
					    JBD2_TEST_SINGLE_SB_BLK,
					    JBD2_TEST_SINGLE_JMAXLEN);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	folio = jbd2_test_folio_create(test, inode, 0, 16, 1024, disk->bdev);
	fsz = folio_size(folio);
	nbufs = fsz / 1024;
	KUNIT_EXPECT_GE(test, nbufs, 4U);

	handle = jbd2_journal_start(fx->journal, nbufs);
	if (IS_ERR(handle)) {
		folio_unlock(folio);
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(handle));
	}

	head = folio_buffers(folio);
	bh = head;
	do {
		err = jbd2_journal_get_write_access(handle, bh);
		KUNIT_EXPECT_EQ(test, err, 0);
		if (!err)
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_dirty_metadata(handle, bh),
					0);
		bh = bh->b_this_page;
	} while (bh != head);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	jbd2_journal_invalidate_folio(fx->journal, folio, 0, fsz);
	KUNIT_EXPECT_NULL(test, folio_buffers(folio));

	folio_unlock(folio);
	folio_put(folio);
}

static int worker_lock_updates_fn(void *arg)
{
	journal_t *journal = arg;

	jbd2_journal_lock_updates(journal);
	jbd2_journal_unlock_updates(journal);
	return 0;
}

static void test_smoke_worker_blocked_and_released(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	handle_t *handle;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));

	w = jbd2_test_worker_start(test, fx, worker_lock_updates_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_worker_wait_wq(w,
						   &fx->journal->j_wait_updates,
						   2 * HZ));
	KUNIT_EXPECT_FALSE(test, completion_done(&w->done));

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
}

static void test_smoke_procfs_info_read(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	char *buf;
	ssize_t n;

	if (!IS_ENABLED(CONFIG_PROC_FS))
		kunit_skip(test, "CONFIG_PROC_FS is disabled");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	n = jbd2_test_read_proc_info(test, fx->journal->j_devname, buf, 1024);
	KUNIT_EXPECT_GT(test, n, (ssize_t)0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "transaction"));
}

static int worker_force_commit_fn(void *arg)
{
	return jbd2_journal_force_commit(arg);
}

static void test_smoke_pause_gates_bio_and_callback(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	int state = -1;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* 1. Bio gate on sync commit record (REQ_PREFLUSH | REQ_FUA). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 18, 0x61), 0);
	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);
	w = jbd2_test_worker_start(test, fx, worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_committing_transaction)
		state = fx->journal->j_committing_transaction->t_state;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test, state, T_COMMIT_JFLUSH);

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/* 2. Native callback gate on j_commit_callback (T_COMMIT_CALLBACK). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 19, 0x62), 0);
	jbd2_test_cb_gate_arm(&fx->commit_cb_gate);
	w = jbd2_test_worker_start(test, fx, worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx->commit_cb_gate,
						     2 * HZ));

	read_lock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_NULL(test, fx->journal->j_committing_transaction);
	read_unlock(&fx->journal->j_state_lock);

	jbd2_test_cb_gate_release(&fx->commit_cb_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);
}

/*
 * Enabling FAST_COMMIT after a clean load with JBD2_CYCLE_RECORD whose s_head
 * lies in the last num_fc_blks blocks must reset j_head/j_tail below the new
 * j_last without writing the superblock (JBD2_FLUSHED remains set).
 */
static void test_fc_enable_after_cycle_record_clean(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	int i;

	disk = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE, 1088, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 64, 1088);

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_maxlen = 1088;
	p.s_sequence = 10;
	p.s_start = 0;
	p.s_head = 1080;
	p.s_num_fc_blks = 16;
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 1080UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 1080UL);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);

	jbd2_test_io_log_reset(disk);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 1072UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_first, 1073UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_last, 1088UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1007UL);
	KUNIT_EXPECT_EQ(test, jbd2_test_io_log_count(disk, JBD2_IO_WRITE, true),
			0U);

	for (i = 0; i < 4; i++) {
		KUNIT_ASSERT_EQ(test,
				jbd2_test_journal_block(fx, 10 + i,
							(u8)(0x20 + i)),
				0);
		KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal),
				0);
		KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
		KUNIT_EXPECT_LT(test, fx->journal->j_head, fx->journal->j_last);
	}
}

/*
 * Enabling FAST_COMMIT after crash recovery with JBD2_CYCLE_RECORD where the
 * recovered head landed inside the last num_fc_blks blocks must reset
 * j_head/j_tail AND persist the updated s_start on disk with REQ_FUA.
 */
static void test_fc_enable_after_cycle_record_post_recovery(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	journal_superblock_t *disk_sb;
	u8 *payload;
	int i;

	disk = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE, 1088, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 64, 1088);

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_maxlen = 1088;
	p.s_sequence = 10;
	p.s_start = 1077;
	p.s_num_fc_blks = 16;
	jbd2_test_format(disk, &p);

	payload = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	memset(payload, 0x5c, JBD2_TEST_DEFAULT_BLKSIZE);

	tag.blocknr = 16;
	tag.flags = 0;
	tag.data = payload;
	jbd2_img_write_descriptor(disk, 1077, 10, p.s_feature_incompat, p.uuid,
				  &tag, 1, false);
	jbd2_img_write_data(disk, 1078, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(disk, 1079, 10, 0, p.s_feature_incompat, p.uuid,
			      100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 16)[0], (u8)0x5c);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 1080UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 1080UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);

	disk_sb = (journal_superblock_t *)jbd2_test_block(disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 1080U);

	jbd2_test_io_log_reset(disk);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 1072UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 65UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 65U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(disk, JBD2_IO_WRITE, true, 64,
					       REQ_FUA, true));

	for (i = 0; i < 4; i++) {
		KUNIT_ASSERT_EQ(test,
				jbd2_test_journal_block(fx, 20 + i,
							(u8)(0x30 + i)),
				0);
		KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal),
				0);
		KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
		KUNIT_EXPECT_LT(test, fx->journal->j_head, fx->journal->j_last);
	}
}

/*
 * If updating the superblock tail fails while enabling FAST_COMMIT on a
 * post-recovery cycle-recorded head, jbd2_journal_set_features() must fail
 * cleanly without mutating j_last or leaking j_fc_wbuf.
 */
static void test_fc_enable_after_cycle_record_sb_err(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	disk = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE, 1088, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 64, 1088);

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_maxlen = 1088;
	p.s_sequence = 10;
	p.s_start = 1077;
	p.s_num_fc_blks = 16;
	jbd2_test_format(disk, &p);

	payload = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	memset(payload, 0x5d, JBD2_TEST_DEFAULT_BLKSIZE);

	tag.blocknr = 17;
	tag.flags = 0;
	tag.data = payload;
	jbd2_img_write_descriptor(disk, 1077, 10, p.s_feature_incompat, p.uuid,
				  &tag, 1, false);
	jbd2_img_write_data(disk, 1078, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(disk, 1079, 10, 0, p.s_feature_incompat, p.uuid,
			      100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(disk, JBD2_IO_WRITE, true,
						  64, 64, 0, BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			0);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 1088UL);
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_fast_commit(fx->journal));
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
}

/* =========================================================================
 * Phase 1: Inline header helpers, superblock validation, geometry, limits,
 * and feature check/set/clear.
 * =========================================================================
 */

struct tid_case {
	const char *name;
	tid_t a;
	tid_t b;
	int expect_gt;
	int expect_geq;
};

static const struct tid_case tid_cases[] = {
	{ "gt_normal", 5, 3, 1, 1 },
	{ "lt_normal", 3, 5, 0, 0 },
	{ "eq_nonzero", 7, 7, 0, 1 },
	{ "eq_zero", 0, 0, 0, 1 },
	{ "wrap_gt", 1, 0xfffffffeU, 1, 1 },
	{ "wrap_lt", 0xfffffffeU, 1, 0, 0 },
	{ "wrap_zero_gt_max", 0, 0xffffffffU, 1, 1 },
	{ "wrap_max_lt_zero", 0xffffffffU, 0, 0, 0 },
	{ "half_pos", 0x7fffffffU, 0, 1, 1 },
	{ "half_neg", 0x80000000U, 0, 0, 0 },
	{ "half_boundary", 0x80000000U, 0x7fffffffU, 1, 1 },
};

static void tid_case_desc(const struct tid_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_tid, tid_cases, tid_case_desc);

static void test_tid_ordering_and_wrap(struct kunit *test)
{
	const struct tid_case *c = test->param_value;

	KUNIT_EXPECT_EQ(test, tid_gt(c->a, c->b), c->expect_gt);
	KUNIT_EXPECT_EQ(test, tid_geq(c->a, c->b), c->expect_geq);
}

static void test_time_diff_forward(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, jbd2_time_diff(100UL, 100UL), 0UL);
	KUNIT_EXPECT_EQ(test, jbd2_time_diff(100UL, 250UL), 150UL);
	KUNIT_EXPECT_EQ(test, jbd2_time_diff(0UL, 1000UL), 1000UL);
}

static void test_time_diff_wrap(struct kunit *test)
{
	jbd2_test_known_bug(test,
			    "jbd2_time_diff() adds MAX_JIFFY_OFFSET across jiffies wrap");
	KUNIT_EXPECT_EQ(test, jbd2_time_diff(~0UL - 9UL, 5UL), 15UL);
}

static void test_num_fc_blks_helper(struct kunit *test)
{
	journal_superblock_t *sb;

	sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sb);

	sb->s_num_fc_blks = cpu_to_be32(0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_num_fc_blks(sb), 256);

	sb->s_num_fc_blks = cpu_to_be32(16);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_num_fc_blks(sb), 16);

	sb->s_num_fc_blks = cpu_to_be32(512);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_num_fc_blks(sb), 512);
}

static void test_log_space_left_helper(struct kunit *test)
{
	journal_t *j;
	transaction_t *tx;

	j = kunit_kzalloc(test, sizeof(*j), GFP_KERNEL);
	tx = kunit_kzalloc(test, sizeof(*tx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, j);
	KUNIT_ASSERT_NOT_NULL(test, tx);

	j->j_free = 20;
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 0UL);

	j->j_free = 32;
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 0UL);

	j->j_free = 33;
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 1UL);

	j->j_free = 100;
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 68UL);

	j->j_committing_transaction = tx;
	atomic_set(&tx->t_outstanding_credits, 30);
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 38UL);

	atomic_set(&tx->t_outstanding_credits, 68);
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 0UL);

	atomic_set(&tx->t_outstanding_credits, 120);
	KUNIT_EXPECT_EQ(test, jbd2_log_space_left(j), 0UL);
}

static void test_handle_buffer_credits_helper(struct kunit *test)
{
	journal_t *j;
	transaction_t *tx;
	handle_t *h;

	j = kunit_kzalloc(test, sizeof(*j), GFP_KERNEL);
	tx = kunit_kzalloc(test, sizeof(*tx), GFP_KERNEL);
	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, j);
	KUNIT_ASSERT_NOT_NULL(test, tx);
	KUNIT_ASSERT_NOT_NULL(test, h);

	j->j_revoke_records_per_block = 251;
	tx->t_journal = j;

	/* Normal handle (h_reserved == 0) reads journal via h_transaction. */
	h->h_reserved = 0;
	h->h_transaction = tx;
	h->h_total_credits = 10;

	h->h_revoke_credits_requested = 0;
	KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 10);
	h->h_revoke_credits_requested = 1;
	KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 9);
	h->h_revoke_credits_requested = 251;
	KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 9);
	h->h_revoke_credits_requested = 252;
	KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 8);

	/* Reserved handle (h_reserved == 1) reads journal via h_journal. */
	h->h_reserved = 1;
	h->h_transaction = NULL;
	h->h_journal = j;
	h->h_total_credits = 12;
	h->h_revoke_credits_requested = 502;
	KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 10);
	h->h_revoke_credits_requested = 503;
	KUNIT_EXPECT_EQ(test, jbd2_handle_buffer_credits(h), 9);
}

static void test_has_feature_predicates_v1_vs_v2(struct kunit *test)
{
	journal_t *j;
	journal_superblock_t *sb;

	j = kunit_kzalloc(test, sizeof(*j), GFP_KERNEL);
	sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, j);
	KUNIT_ASSERT_NOT_NULL(test, sb);
	j->j_superblock = sb;

	/* V1 ignores all feature bits even when populated. */
	sb->s_header.h_blocktype = cpu_to_be32(JBD2_SUPERBLOCK_V1);
	sb->s_feature_compat = cpu_to_be32(JBD2_FEATURE_COMPAT_CHECKSUM);
	sb->s_feature_incompat = cpu_to_be32(JBD2_FEATURE_INCOMPAT_REVOKE |
					     JBD2_FEATURE_INCOMPAT_64BIT |
					     JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT |
					     JBD2_FEATURE_INCOMPAT_CSUM_V2 |
					     JBD2_FEATURE_INCOMPAT_CSUM_V3 |
					     JBD2_FEATURE_INCOMPAT_FAST_COMMIT);
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_checksum(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_revoke(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_64bit(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_async_commit(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum2(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum3(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_fast_commit(j));
	KUNIT_EXPECT_FALSE(test, jbd2_journal_has_csum_v2or3(j));

	/* V2 reflects each bit accurately. */
	sb->s_header.h_blocktype = cpu_to_be32(JBD2_SUPERBLOCK_V2);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_checksum(j));
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_revoke(j));
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_64bit(j));
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_async_commit(j));
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_csum2(j));
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_csum3(j));
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_fast_commit(j));
	KUNIT_EXPECT_TRUE(test, jbd2_journal_has_csum_v2or3(j));

	sb->s_feature_incompat = cpu_to_be32(JBD2_FEATURE_INCOMPAT_CSUM_V2);
	KUNIT_EXPECT_TRUE(test, jbd2_journal_has_csum_v2or3(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum3(j));

	sb->s_feature_incompat = cpu_to_be32(JBD2_FEATURE_INCOMPAT_CSUM_V3);
	KUNIT_EXPECT_TRUE(test, jbd2_journal_has_csum_v2or3(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum2(j));

	sb->s_feature_incompat = 0;
	sb->s_feature_compat = 0;
	KUNIT_EXPECT_FALSE(test, jbd2_journal_has_csum_v2or3(j));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_checksum(j));
}

static void test_blocks_per_folio(struct kunit *test)
{
	struct super_block *sb;
	struct inode *inode;
	struct address_space *mapping;
	static const u32 blksizes[] = { 1024, 2048, 4096 };
	static const unsigned int orders[] = { 0, 2, 4 };
	int i, j;

	sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	inode = kunit_kzalloc(test, sizeof(*inode), GFP_KERNEL);
	mapping = kunit_kzalloc(test, sizeof(*mapping), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sb);
	KUNIT_ASSERT_NOT_NULL(test, inode);
	KUNIT_ASSERT_NOT_NULL(test, mapping);

	inode->i_sb = sb;
	inode->i_mapping = mapping;

	for (i = 0; i < ARRAY_SIZE(blksizes); i++) {
		sb->s_blocksize = blksizes[i];
		sb->s_blocksize_bits = ilog2(blksizes[i]);

		for (j = 0; j < ARRAY_SIZE(orders); j++) {
			unsigned int eff_order = 0;
			int expected;

			mapping->flags = 0;
			mapping_set_folio_order_range(mapping, 0, orders[j]);
			if (IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE))
				eff_order = min_t(unsigned int, orders[j],
						  MAX_PAGECACHE_ORDER);
			expected = (PAGE_SIZE << eff_order) / blksizes[i];
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_blocks_per_folio(inode),
					expected);
		}
	}
}

/* Helper to attempt jbd2_journal_init_dev() and immediately destroy on success. */
static int try_init_dev(struct jbd2_test_disk *disk, u64 sb_blk, u64 len)
{
	journal_t *j;

	invalidate_bdev(disk->bdev);
	j = jbd2_journal_init_dev(disk->bdev, disk->bdev, sb_blk, len,
				  disk->blocksize);
	if (IS_ERR(j))
		return PTR_ERR(j);
	jbd2_journal_destroy(j);
	return 0;
}

static void test_sb_reject_bad_magic(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(disk, &p);

	sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
	sb->s_header.h_magic = cpu_to_be32(0xdeadbeefU);
	sb->s_checksum = jbd2_test_sb_csum(sb);

	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);
}

static void test_sb_reject_blocksize_mismatch(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(disk, &p);

	sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
	sb->s_blocksize = cpu_to_be32(4096);
	sb->s_checksum = jbd2_test_sb_csum(sb);

	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);
}

static void test_sb_reject_bad_blocktype(struct kunit *test)
{
	static const u32 bad_types[] = { 0, 1, 2, 5 };
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;
	int i;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	for (i = 0; i < ARRAY_SIZE(bad_types); i++) {
		jbd2_test_sb_params_default(&p, 1024, false);
		jbd2_test_format(disk, &p);
		sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
		sb->s_header.h_blocktype = cpu_to_be32(bad_types[i]);
		sb->s_checksum = jbd2_test_sb_csum(sb);

		KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048),
				-EINVAL);
	}
}

static void test_sb_maxlen_boundaries(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	/* s_maxlen > len rejected */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_maxlen = 2049;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	/* s_maxlen == len accepted */
	p.s_maxlen = 2048;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), 0);
}

static void test_sb_reject_bad_s_first(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_first = 0;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	p.s_first = 2048;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	p.s_first = 2500;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);
}

static void test_sb_reject_s_first_ge_s_maxlen(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "journal_check_superblock() checks s_first against j_total_len instead of s_maxlen and skips min-size on V1");

	disk = jbd2_test_disk_create(test, 1024, 4096, 0);

	/* s_first == s_maxlen when s_maxlen < len */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_maxlen = 2048;
	p.s_first = 2048;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 4096), -EINVAL);

	/* s_first > s_maxlen when s_maxlen < len */
	p.s_first = 2500;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 4096), -EINVAL);

	/* One-block log: s_first == len - 1 */
	p.s_maxlen = 4096;
	p.s_first = 4095;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 4096), -EINVAL);

	/* V1 superblock below minimum journal size */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.h_blocktype = JBD2_SUPERBLOCK_V1;
	p.s_feature_incompat = 0;
	p.s_maxlen = 512;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 4096), -EINVAL);
}

static void test_sb_v1_accepts_unknown_features(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.h_blocktype = JBD2_SUPERBLOCK_V1;
	jbd2_test_format(disk, &p);

	/*
	 * jbd2_test_format() only writes s_feature_* for V2 superblocks, so
	 * inject unknown feature masks directly into the on-disk V1 block.
	 */
	sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
	sb->s_feature_compat = cpu_to_be32(0x80000000U);
	sb->s_feature_ro_compat = cpu_to_be32(0x80000000U);
	sb->s_feature_incompat = cpu_to_be32(0x80000000U);

	KUNIT_ASSERT_EQ(test, be32_to_cpu(sb->s_feature_compat), 0x80000000U);
	KUNIT_ASSERT_EQ(test, be32_to_cpu(sb->s_feature_ro_compat),
			0x80000000U);
	KUNIT_ASSERT_EQ(test, be32_to_cpu(sb->s_feature_incompat), 0x80000000U);

	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), 0);
}

static void test_sb_v2_feature_masks(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	/* Any ro_compat bit rejected */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_ro_compat = 0x1;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	/* Unknown incompat bit rejected */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_incompat |= BIT(31);
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	/* Unknown compat bit accepted */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_compat = BIT(31);
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), 0);
}

static void test_sb_min_length_and_fc_boundaries(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	/* Without FAST_COMMIT: 1023 rejected, 1024 accepted. */
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1023;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	p.s_maxlen = 1024;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), 0);

	/* FAST_COMMIT with default 256 blocks: 1279 rejected, 1280 accepted. */
	p.s_feature_incompat |= JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	p.s_num_fc_blks = 0;
	p.s_maxlen = 1279;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	p.s_maxlen = 1280;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), 0);

	/* Explicit s_num_fc_blks = 64: 1087 rejected, 1088 accepted. */
	p.s_num_fc_blks = 64;
	p.s_maxlen = 1087;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	p.s_maxlen = 1088;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), 0);
}

static void test_sb_reject_fc_ignores_s_first(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "journal_check_superblock() FC minimum-size check ignores s_first");

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_first = 1025;
	p.s_maxlen = 2048;
	p.s_num_fc_blks = 1024;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);
}

static void test_sb_reject_mutually_exclusive_csums(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	/* CSUM_V2 | CSUM_V3 */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			       JBD2_FEATURE_INCOMPAT_CSUM_V3;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	/* CSUM_V2 | COMPAT_CHECKSUM */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	/* CSUM_V3 | COMPAT_CHECKSUM */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3;
	jbd2_test_format(disk, &p);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);
}

static void test_sb_reject_bad_csum_type(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	/* CSUM_V3 with s_checksum_type = 0 */
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(disk, &p);
	sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
	sb->s_checksum_type = 0;
	sb->s_checksum = jbd2_test_sb_csum(sb);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);

	/* CSUM_V2 with s_checksum_type = 1 */
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2;
	jbd2_test_format(disk, &p);
	sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
	sb->s_checksum_type = 1;
	sb->s_checksum = jbd2_test_sb_csum(sb);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EINVAL);
}

static void test_sb_reject_bad_checksum(struct kunit *test)
{
	static const u32 csum_feats[] = {
		JBD2_FEATURE_INCOMPAT_CSUM_V2,
		JBD2_FEATURE_INCOMPAT_CSUM_V3,
	};
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;
	int i;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);

	for (i = 0; i < ARRAY_SIZE(csum_feats); i++) {
		/* Bad s_checksum directly */
		jbd2_test_sb_params_default(&p, 1024, false);
		p.s_feature_incompat = csum_feats[i];
		p.corrupt_csum = true;
		jbd2_test_format(disk, &p);
		KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048),
				-EFSBADCRC);

		/* Flip byte in s_uuid */
		p.corrupt_csum = false;
		jbd2_test_format(disk, &p);
		sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
		sb->s_uuid[7] ^= 0x40;
		KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048),
				-EFSBADCRC);

		/* Flip byte in s_nr_users */
		jbd2_test_format(disk, &p);
		sb = (journal_superblock_t *)jbd2_test_block(disk, p.sb_blk);
		sb->s_nr_users = cpu_to_be32(be32_to_cpu(sb->s_nr_users) ^ 1U);
		KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048),
				-EFSBADCRC);

		/* Flip byte in unused padding before s_checksum */
		jbd2_test_format(disk, &p);
		jbd2_test_block(disk, p.sb_blk)[0x300] ^= 0x01;
		KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048),
				-EFSBADCRC);
	}
}

static void test_sb_read_io_error(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_sb_params p;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(disk, p.sb_blk, p.sb_blk,
						 BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test, try_init_dev(disk, p.sb_blk, 2048), -EIO);
}

static void test_init_dev_geometry_fields(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* V2 with s_maxlen < len and FAST_COMMIT on disk. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_first = 65;
	p.s_maxlen = 1600;
	p.s_sequence = 42;
	p.s_start = 70;
	p.s_errno = (u32)-EIO;
	p.s_num_fc_blks = 32;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_first, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_total_len, 1600UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_last, 1600UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 1568UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_first, 1569UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 70UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 42U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, fx->journal->j_csum_seed,
			jbd2_test_csum_seed(p.uuid));
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_LOADED, 0UL);
	/* Journal was never loaded, so JBD2_ABORT is set and destroy returns -EIO. */
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* V1 superblock. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.h_blocktype = JBD2_SUPERBLOCK_V1;
	p.s_feature_incompat = 0;
	p.s_sequence = 9;
	p.s_maxlen = 1500;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_first, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 1500UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_total_len, 1500UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 9U);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
}

static void test_load_clean_and_dirty_reset(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* Clean journal (s_start == 0): sets JBD2_FLUSHED, zero writes. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 19;
	p.s_start = 0;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_LOADED, 0UL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 20U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1983UL);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* Dirty s_start != 0 with empty log: journal_reset writes SB with FUA. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 30;
	p.s_start = 65;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       64, REQ_FUA, true));
}

static void restore_abort_action(void *arg)
{
	journal_t *j = arg;

	if (j && !j->j_sb_buffer)
		j->j_flags |= JBD2_ABORT;
}

static void test_load_rejects_short_reset_range(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	int err;

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 2048);

	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_first = 100;
	p.s_maxlen = 1024;
	p.s_start = 0;
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	/* Ensure safe teardown even if journal_reset clears j_sb_buffer. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, restore_abort_action,
						  fx->journal),
			0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EINVAL);
	fx->journal->j_flags |= JBD2_ABORT;
}

static void test_destroy_after_short_reset_with_fs_err(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	int err;

	jbd2_test_known_bug(test,
			    "jbd2_journal_load() clears JBD2_ABORT before journal_reset() fails and frees j_sb_buffer, causing NULL deref in jbd2_journal_destroy()");

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 2048);

	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_first = 100;
	p.s_maxlen = 1024;
	p.s_start = 0;
	jbd2_test_format(disk, &p);

	err = jbd2_test_open(fx);
	if (err == -EINVAL)
		return;
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, restore_abort_action,
						  fx->journal),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EINVAL);
	/*
	 * Assert the precondition before calling destroy so running with
	 * run_known_bugs=1 fails cleanly rather than panicking the kernel.
	 */
	KUNIT_ASSERT_TRUE(test,
			  fx->journal->j_sb_buffer != NULL ||
			  is_journal_aborted(fx->journal));
	mapping_set_error(disk->bdev->bd_mapping, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), 0);
}

static void test_load_cycle_record_head(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* Valid s_head in [first, last) preserved when JBD2_CYCLE_RECORD set. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_head = 500;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 500UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 500UL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* s_head < first falls back to j_first. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	p.s_head = 10;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* s_head >= last falls back to j_first. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	p.s_head = 2048;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* Without JBD2_CYCLE_RECORD, valid s_head is ignored -> j_first. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	p.s_head = 500;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
}

static void test_load_failed_commit_returns_efscorrupted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 42;
	p.s_start = 65;
	jbd2_test_format(fx->j_disk, &p);

	payload = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	memset(payload, 0x44, 1024);

	tag.blocknr = 10;
	tag.flags = 0;
	tag.data = payload;
	jbd2_img_write_descriptor(fx->j_disk, 65, 42, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, 1024);
	jbd2_img_write_commit(fx->j_disk, 67, 42, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 42U);
}

static void test_load_failed_commit_tid_zero(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	jbd2_test_known_bug(test,
			    "TID 0 is conflated with unset in j_failed_commit, ignoring corrupt TID 0 commit");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 0;
	p.s_start = 65;
	jbd2_test_format(fx->j_disk, &p);

	payload = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	memset(payload, 0x55, 1024);

	tag.blocknr = 10;
	tag.flags = 0;
	tag.data = payload;
	jbd2_img_write_descriptor(fx->j_disk, 65, 0, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, 1024);
	jbd2_img_write_commit(fx->j_disk, 67, 0, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSCORRUPTED);
}

static void test_fc_enable_after_load_bounds(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* Exact 1024 remaining blocks (1040 - 16 == 1024) succeeds. */
	disk = jbd2_test_disk_create(test, 1024, 1040, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 1040);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1040;
	p.s_num_fc_blks = 16;
	jbd2_test_format(disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 1024UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_first, 1025UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_last, 1040UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1023UL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* 1023 remaining blocks (1039 - 16 == 1023 < 1024) fails (-ENOSPC). */
	disk = jbd2_test_disk_create(test, 1024, 1039, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 1039);
	p.s_maxlen = 1039;
	p.s_num_fc_blks = 16;
	jbd2_test_format(disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			0);
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_fast_commit(fx->journal));
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* num_fc_blks > j_last fails (-EFSCORRUPTED). */
	disk = jbd2_test_disk_create(test, 1024, 1040, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 1040);
	p.s_maxlen = 1040;
	p.s_num_fc_blks = 2000;
	jbd2_test_format(disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			0);
}

static void test_fc_enable_after_load_ignores_s_first(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "jbd2_journal_initialize_fast_commit() ignores j_first, allowing j_last < j_first and j_free underflow");

	disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 2048);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_first = 1025;
	p.s_maxlen = 2048;
	p.s_num_fc_blks = 1024;
	jbd2_test_format(disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			0);
}

struct tag_bytes_case {
	const char *name;
	u32 incompat;
	size_t expected;
};

static const struct tag_bytes_case tag_bytes_cases[] = {
	{ "32bit_none", 0, 8 },
	{ "64bit_none", JBD2_FEATURE_INCOMPAT_64BIT, 12 },
	{ "32bit_csum2", JBD2_FEATURE_INCOMPAT_CSUM_V2, 10 },
	{ "64bit_csum2",
	  JBD2_FEATURE_INCOMPAT_64BIT | JBD2_FEATURE_INCOMPAT_CSUM_V2, 14 },
	{ "32bit_csum3", JBD2_FEATURE_INCOMPAT_CSUM_V3, 16 },
	{ "64bit_csum3",
	  JBD2_FEATURE_INCOMPAT_64BIT | JBD2_FEATURE_INCOMPAT_CSUM_V3, 16 },
};

static void tag_bytes_case_desc(const struct tag_bytes_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_tag_bytes, tag_bytes_cases, tag_bytes_case_desc);

static void test_journal_tag_bytes_all_formats(struct kunit *test)
{
	const struct tag_bytes_case *c = test->param_value;
	journal_t *j;
	journal_superblock_t *sb;

	j = kunit_kzalloc(test, sizeof(*j), GFP_KERNEL);
	sb = kunit_kzalloc(test, sizeof(*sb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, j);
	KUNIT_ASSERT_NOT_NULL(test, sb);

	sb->s_header.h_blocktype = cpu_to_be32(JBD2_SUPERBLOCK_V2);
	sb->s_feature_incompat = cpu_to_be32(c->incompat);
	j->j_superblock = sb;

	KUNIT_EXPECT_EQ(test, journal_tag_bytes(j), c->expected);
}

static void test_transaction_limits_literals(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* 1024B journal, j_total_len = 2048. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* 32-bit, no csum: revoke=252, max=682, tags/blk=122, overhead=7. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 252);
	KUNIT_EXPECT_EQ(test, fx->journal->j_max_transaction_buffers, 682);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_overhead_buffers, 7);

	/* Enable CSUM_V3 (32-bit): revoke=251, max=682, tags/blk=61, overhead=13. */
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_CSUM_V3),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 251);
	KUNIT_EXPECT_EQ(test, fx->journal->j_max_transaction_buffers, 682);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_overhead_buffers, 13);

	/* Enable 64BIT + CSUM_V3: revoke=125. */
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_64BIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 125);

	/* Clear CSUM_V3 (64-bit, no csum): revoke=126. */
	jbd2_journal_clear_features(fx->journal, 0, 0,
				    JBD2_FEATURE_INCOMPAT_CSUM_V3);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 126);

	/* Enable FAST_COMMIT (16 blks): max = (2048 - 16) / 3 = 677. */
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_max_transaction_buffers, 677);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* 4096B journal: verify revoke record capacities (1020, 1019, 510, 509). */
	fx = jbd2_test_fx_create(test, 4096, false, 0, 0);
	jbd2_test_sb_params_default(&p, 4096, false);
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 1020);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_CSUM_V3),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 1019);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_64BIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 509);
	jbd2_journal_clear_features(fx->journal, 0, 0,
				    JBD2_FEATURE_INCOMPAT_CSUM_V3);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 510);
}

static void test_max_txn_bufs_ignores_s_first(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	handle_t *h;

	jbd2_test_known_bug(test,
			    "jbd2_journal_get_max_txn_bufs() ignores j_first, exceeding usable log space and aborting first transaction");

	disk = jbd2_test_disk_create(test, 1024, 10000, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 10000);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_first = 8000;
	p.s_maxlen = 10000;
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_LE(test, (unsigned long)fx->journal->j_max_transaction_buffers,
			fx->journal->j_free);

	h = jbd2_journal_start(fx->journal, 1);
	KUNIT_EXPECT_FALSE(test, IS_ERR(h));
	if (!IS_ERR(h))
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
}

static void test_feature_check_used_and_available(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* V1: (0,0,0) -> 1; any non-zero -> 0. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.h_blocktype = JBD2_SUPERBLOCK_V1;
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_check_used_features(fx->journal, 0, 0, 0), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_check_available_features(fx->journal, 0, 0, 0), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_used_features(fx->journal, 0, 0,
							 JBD2_FEATURE_INCOMPAT_REVOKE),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_available_features(fx->journal, 0, 0,
							      JBD2_FEATURE_INCOMPAT_REVOKE),
			0);
	/* Journal was never loaded, so JBD2_ABORT is set and destroy returns -EIO. */
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* V2: known vs unknown vs ro_compat. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3;
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_check_used_features(fx->journal, 0, 0, 0), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_used_features(fx->journal, 0, 0,
							 JBD2_FEATURE_INCOMPAT_CSUM_V3),
			1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_used_features(fx->journal, 0, 0,
							 JBD2_FEATURE_INCOMPAT_64BIT),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_available_features(fx->journal, 0, 0,
							      JBD2_FEATURE_INCOMPAT_64BIT),
			1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_available_features(fx->journal, 0, 1, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_check_available_features(fx->journal, 0, 0, BIT(31)),
			0);
}

static void test_feature_set_and_clear(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *sb;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_incompat = 0;
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	sb = fx->journal->j_superblock;

	/* Unavailable feature rejected with no change. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_set_features(fx->journal, 0, 1, 0), 0);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(sb->s_feature_ro_compat), 0U);

	/* Asking for CSUM_V2 upgrades to CSUM_V3 and updates seed + checksum. */
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_CSUM_V2),
			1);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_csum3(fx->journal));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum2(fx->journal));
	KUNIT_EXPECT_EQ(test, sb->s_checksum_type, (u8)JBD2_CRC32C_CHKSUM);
	KUNIT_EXPECT_EQ(test, fx->journal->j_csum_seed,
			jbd2_test_csum_seed(p.uuid));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(sb->s_checksum),
			be32_to_cpu(jbd2_test_sb_csum(sb)));

	/* Setting already-set feature returns 1 without changing anything. */
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_CSUM_V3),
			1);

	/* Enabling COMPAT_CHECKSUM downgrades and clears CSUM_V3. */
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal,
						  JBD2_FEATURE_COMPAT_CHECKSUM,
						  0, 0),
			1);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_checksum(fx->journal));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum3(fx->journal));

	/* Asking for both CSUM_V3 and COMPAT_CHECKSUM gives only CSUM_V3. */
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal,
						  JBD2_FEATURE_COMPAT_CHECKSUM,
						  0,
						  JBD2_FEATURE_INCOMPAT_CSUM_V3),
			1);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_csum3(fx->journal));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_checksum(fx->journal));

	/* Enabling FAST_COMMIT, then setting FAST_COMMIT|64BIT must not re-init FC. */
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 2032UL);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT |
						  JBD2_FEATURE_INCOMPAT_64BIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 2032UL);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_64bit(fx->journal));

	/* Clearing 64BIT refreshes s_checksum and recomputes limits. */
	jbd2_journal_clear_features(fx->journal, 0, 0,
				    JBD2_FEATURE_INCOMPAT_64BIT);
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_64bit(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block, 251);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(sb->s_checksum),
			be32_to_cpu(jbd2_test_sb_csum(sb)));
}

static void test_feature_set_csum_v3_on_v2_clears_v2(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "jbd2_journal_set_features(CSUM_V3) on a CSUM_V2 journal leaves both CSUM_V2 and CSUM_V3 set");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_CSUM_V3),
			1);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_csum3(fx->journal));
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_csum2(fx->journal));
}

static void test_feature_clear_and_reenable_fc(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "jbd2_journal_clear_features(FAST_COMMIT) does not tear down j_fc_wbuf or restore j_last");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 2032UL);

	jbd2_journal_clear_features(fx->journal, 0, 0,
				    JBD2_FEATURE_INCOMPAT_FAST_COMMIT);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 2048UL);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf);

	KUNIT_EXPECT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 2032UL);
}

/* =========================================================================
 * Phase 7: Log block allocation, tail, commit requests, abort/errno,
 * superblock writes, flush/erase/wipe/destroy, fast-commit APIs,
 * metadata shadowing, journal_head, jbd2_inode, shrinker, and procfs.
 * =========================================================================
 */

/* Wait for kjournald2 to finish commit teardown and publish j_stats.ts_tid. */
static bool wait_for_stats_tid(journal_t *j, unsigned long expected)
{
	unsigned long deadline = jiffies + 2 * HZ;
	unsigned long cur;

	if (!jbd2_test_wait_commit_idle(j, 2 * HZ))
		return false;

	while (time_before(jiffies, deadline)) {
		spin_lock(&j->j_history_lock);
		cur = j->j_stats.ts_tid;
		spin_unlock(&j->j_history_lock);
		if (cur >= expected)
			return true;
		cond_resched();
		schedule_timeout_uninterruptible(1);
	}
	spin_lock(&j->j_history_lock);
	cur = j->j_stats.ts_tid;
	spin_unlock(&j->j_history_lock);
	return cur >= expected;
}

static int bmap_offset_100_cb(journal_t *journal, sector_t *block)
{
	*block += 100;
	return 0;
}

static int bmap_fail_eio_cb(journal_t *journal, sector_t *block)
{
	return -EIO;
}

static int bmap_fail_enoent_cb(journal_t *journal, sector_t *block)
{
	return -ENOENT;
}

static int bmap_fail_at_100_cb(journal_t *journal, sector_t *block)
{
	if (*block == 100)
		return -EIO;
	return 0;
}

/*
 * Map logical log blocks [1, 1024) onto three non-contiguous physical extents
 * with gaps between them (including a single-block final extent at 1023):
 *   logical [1, 500]    -> physical [100, 599]   (500 blocks)
 *   logical [501, 1022] -> physical [700, 1221]  (522 blocks)
 *   logical 1023        -> physical 1300         (1 block)
 */
static int bmap_three_extents_cb(journal_t *journal, sector_t *block)
{
	u64 lblk = *block;

	if (lblk >= 1 && lblk <= 500)
		*block = 100 + (lblk - 1);
	else if (lblk >= 501 && lblk <= 1022)
		*block = 700 + (lblk - 501);
	else if (lblk == 1023)
		*block = 1300;
	else
		return -EINVAL;
	return 0;
}

/*
 * Item 6: Log block allocation, mapping & descriptors.
 */

static void test_next_log_block_advance_wrap_and_full_lap(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	unsigned long long blk;
	unsigned int i;

	/* 1. Mid-log advance and direct wrap at j_last -> j_first. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_head = 2046;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 2046UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1983UL);

	KUNIT_EXPECT_EQ(test, jbd2_journal_next_log_block(fx->journal, &blk), 0);
	KUNIT_EXPECT_EQ(test, blk, 2046ULL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 2047UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1982UL);

	/* Allocating j_last - 1 wraps j_head to j_first (65). */
	KUNIT_EXPECT_EQ(test, jbd2_journal_next_log_block(fx->journal, &blk), 0);
	KUNIT_EXPECT_EQ(test, blk, 2047ULL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1981UL);

	KUNIT_EXPECT_EQ(test, jbd2_journal_next_log_block(fx->journal, &blk), 0);
	KUNIT_EXPECT_EQ(test, blk, 65ULL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 66UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1980UL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/*
	 * 2. Full lap around a 1023-block log ring [1, 1024), reclaiming tail
	 * halfway through so j_free stays above J_ASSERT(j_free > 1).
	 */
	disk = jbd2_test_disk_create(test, 1024, 1024, 0);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 1024);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1024;
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < 500; i++) {
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_next_log_block(fx->journal, &blk),
				0);
		KUNIT_EXPECT_EQ(test, blk, (unsigned long long)(1 + i));
	}
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 501UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 523UL);

	jbd2_update_log_tail(fx->journal, fx->journal->j_tail_sequence + 1, 501);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1023UL);

	for (i = 0; i < 523; i++) {
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_next_log_block(fx->journal, &blk),
				0);
		KUNIT_EXPECT_EQ(test, blk, (unsigned long long)(501 + i));
	}
	/* Wrapped cleanly back to j_first (1) after full 1023-block lap. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 1UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 500UL);

	KUNIT_ASSERT_EQ(test, jbd2_journal_next_log_block(fx->journal, &blk), 0);
	KUNIT_EXPECT_EQ(test, blk, 1ULL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 2UL);
}

static void test_journal_bmap_identity_and_custom_cb(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	unsigned long long pblk;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Identity map when j_inode == NULL && j_bmap == NULL. */
	pblk = 0;
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 65, &pblk), 0);
	KUNIT_EXPECT_EQ(test, pblk, 65ULL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 2047, &pblk), 0);
	KUNIT_EXPECT_EQ(test, pblk, 2047ULL);

	/* Custom j_bmap callback success. */
	fx->journal->j_bmap = bmap_offset_100_cb;
	pblk = 0;
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 65, &pblk), 0);
	KUNIT_EXPECT_EQ(test, pblk, 165ULL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));

	/* Custom j_bmap error propagates without modifying *retp or aborting. */
	fx->journal->j_bmap = bmap_fail_enoent_cb;
	pblk = 0xfeedfaceULL;
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 65, &pblk),
			-ENOENT);
	KUNIT_EXPECT_EQ(test, pblk, 0xfeedfaceULL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));

	fx->journal->j_bmap = NULL;
}

static void test_get_descriptor_buffer_and_bmap_failure(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *pre_bh, *bh1, *bh2, *bh_fail;
	journal_header_t *hdr;
	transaction_t *txn;
	handle_t *handle;
	int credits_before;
	unsigned long expected_blk;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 14;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Pre-populate target block in cache to prove it gets zeroed. */
	expected_blk = fx->journal->j_head;
	pre_bh = __getblk(fx->j_disk->bdev, expected_blk, 1024);
	KUNIT_ASSERT_NOT_NULL(test, pre_bh);
	memset(pre_bh->b_data, 0xaa, 1024);
	brelse(pre_bh);

	handle = jbd2_journal_start(fx->journal, 4);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	txn = handle->h_transaction;

	credits_before = atomic_read(&txn->t_outstanding_credits);
	bh1 = jbd2_journal_get_descriptor_buffer(txn, JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_NOT_NULL(test, bh1);
	if (bh1) {
		hdr = (journal_header_t *)bh1->b_data;
		KUNIT_EXPECT_EQ(test, (u64)bh1->b_blocknr, (u64)expected_blk);
		KUNIT_EXPECT_PTR_EQ(test, bh1->b_bdev, fx->j_disk->bdev);
		KUNIT_EXPECT_TRUE(test, buffer_uptodate(bh1));
		KUNIT_EXPECT_FALSE(test, buffer_locked(bh1));
		KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
				credits_before - 1);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_magic),
				(u32)JBD2_MAGIC_NUMBER);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
				(u32)JBD2_DESCRIPTOR_BLOCK);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 15U);
		KUNIT_EXPECT_NULL(test,
				  memchr_inv(bh1->b_data + sizeof(*hdr), 0,
					     1024 - sizeof(*hdr)));
		brelse(bh1);
		atomic_inc(&txn->t_outstanding_credits);
	}

	/* Verify a second block type (revoke descriptor) as well. */
	credits_before = atomic_read(&txn->t_outstanding_credits);
	bh2 = jbd2_journal_get_descriptor_buffer(txn, JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_NOT_NULL(test, bh2);
	if (bh2) {
		hdr = (journal_header_t *)bh2->b_data;
		KUNIT_EXPECT_EQ(test, (u64)bh2->b_blocknr,
				(u64)(expected_blk + 1));
		KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
				credits_before - 1);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
				(u32)JBD2_REVOKE_BLOCK);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 15U);
		brelse(bh2);
		atomic_inc(&txn->t_outstanding_credits);
	}

	/* Failing j_bmap returns NULL without decrementing credits or abort. */
	fx->journal->j_bmap = bmap_fail_eio_cb;
	credits_before = atomic_read(&txn->t_outstanding_credits);
	bh_fail = jbd2_journal_get_descriptor_buffer(txn,
						     JBD2_DESCRIPTOR_BLOCK);
	fx->journal->j_bmap = NULL;
	KUNIT_EXPECT_NULL(test, bh_fail);
	KUNIT_EXPECT_EQ(test, atomic_read(&txn->t_outstanding_credits),
			credits_before);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_descriptor_block_csum_set(struct kunit *test)
{
	static const u32 incompat_modes[] = {
		0,
		JBD2_FEATURE_INCOMPAT_CSUM_V2,
		JBD2_FEATURE_INCOMPAT_CSUM_V3,
	};
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh;
	struct jbd2_journal_block_tail *tail;
	int i;

	for (i = 0; i < ARRAY_SIZE(incompat_modes); i++) {
		fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
		jbd2_test_sb_params_default(&p, 1024, false);
		p.s_feature_incompat = incompat_modes[i];
		if (!incompat_modes[i])
			p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
		jbd2_test_format(fx->j_disk, &p);

		KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
		KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

		bh = __getblk(fx->j_disk->bdev, JBD2_TEST_SINGLE_JFIRST, 1024);
		KUNIT_ASSERT_NOT_NULL(test, bh);
		memset(bh->b_data, 0x3c, 1024);
		tail = (struct jbd2_journal_block_tail *)(bh->b_data + 1024 -
							  sizeof(*tail));
		tail->t_checksum = cpu_to_be32(0x12345678U);

		jbd2_descriptor_block_csum_set(fx->journal, bh);

		if (!incompat_modes[i]) {
			KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
					0x12345678U);
		} else {
			__be32 want = jbd2_test_block_tail_csum(p.uuid,
								bh->b_data,
								1024);

			KUNIT_EXPECT_NE(test, be32_to_cpu(tail->t_checksum),
					0x12345678U);
			KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
					be32_to_cpu(want));
		}

		brelse(bh);
		KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);
	}
}

/*
 * Item 7: Log tail.
 */

static void sync_fs_block(struct kunit *test, struct jbd2_test_disk *d, u64 blk)
{
	struct buffer_head *bh;

	bh = __getblk(d->bdev, blk, d->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	KUNIT_EXPECT_EQ(test, sync_dirty_buffer(bh), 0);
	brelse(bh);
}

static void test_get_log_tail_priority_and_wrap(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct shrink_control sc = { .gfp_mask = GFP_KERNEL, .nr_to_scan = 1 };
	handle_t *handle;
	tid_t tid;
	unsigned long blk;

	/* 1. Priority: checkpoint > running > idle j_transaction_sequence. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Idle fresh load: tail == j_transaction_sequence (11) -> 0. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			0);
	KUNIT_EXPECT_EQ(test, tid, 11U);
	KUNIT_EXPECT_EQ(test, blk, 65UL);

	/* Commit Tx 11 (log blocks 65..67) and Tx 12 (log blocks 68..70). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x11), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x22), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 2));

	/* Start running Tx 13 (leave uncommitted after stopping handle). */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	/* Oldest checkpoint Tx 11 wins over Tx 12 and running Tx 13. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			0);
	KUNIT_EXPECT_EQ(test, tid, 11U);
	KUNIT_EXPECT_EQ(test, blk, 65UL);

	/* Drop checkpoint Tx 11 -> checkpoint Tx 12 wins over running Tx 13. */
	sync_fs_block(test, fx->fs_disk, 10);
	cond_resched();
	sc.nr_to_scan = 1;
	KUNIT_EXPECT_EQ(test,
			fx->journal->j_shrinker->scan_objects(fx->journal->j_shrinker,
							      &sc),
			1UL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			1);
	KUNIT_EXPECT_EQ(test, tid, 12U);
	KUNIT_EXPECT_EQ(test, blk, 68UL);

	/* Drop checkpoint Tx 12 -> running Tx 13 wins over j_transaction_sequence (14). */
	sync_fs_block(test, fx->fs_disk, 11);
	cond_resched();
	sc.nr_to_scan = 1;
	KUNIT_EXPECT_EQ(test,
			fx->journal->j_shrinker->scan_objects(fx->journal->j_shrinker,
							      &sc),
			1UL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			1);
	KUNIT_EXPECT_EQ(test, tid, 13U);
	KUNIT_EXPECT_EQ(test, blk, 71UL);

	/* Commit empty Tx 13 -> idle branch returns j_transaction_sequence (14). */
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 3));
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			1);
	KUNIT_EXPECT_EQ(test, tid, 14U);
	KUNIT_EXPECT_EQ(test, blk, 72UL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* 2. tid_gt across 32-bit TID wraparound (0xffffffff -> 0 -> 1). */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 0xfffffffeU;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 0xffffffffU);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			1);
	KUNIT_EXPECT_EQ(test, tid, 0U);
	KUNIT_EXPECT_EQ(test, blk, 66UL);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_get_log_tail(fx->journal, &tid, &blk),
			1);
	KUNIT_EXPECT_EQ(test, tid, 1U);
	KUNIT_EXPECT_EQ(test, blk, 67UL);
}

static void test_update_log_tail_forward_wrap_nomove_and_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	unsigned long long blk;
	unsigned long tail_before, free_before;
	tid_t seq_before;
	int i, ret;

	/* 1. Forward advance, no-move, stale-tid filter, and SB write error. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < 10; i++)
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_next_log_block(fx->journal, &blk),
				0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 75UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1973UL);

	jbd2_test_io_log_reset(fx->j_disk);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = __jbd2_update_log_tail(fx->journal, 12, 75);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 75UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 12U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1983UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       64, REQ_FUA, true));
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 75U);

	/* No-move (block == j_tail) frees 0 blocks and advances sequence. */
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = __jbd2_update_log_tail(fx->journal, 13, 75);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 75UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 13U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1983UL);

	/* jbd2_update_log_tail() ignores stale tid <= j_tail_sequence. */
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_update_log_tail(fx->journal, 13, 80);
	jbd2_update_log_tail(fx->journal, 12, 80);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 75UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 13U);

	/* Newer tid passes jbd2_update_log_tail() and writes superblock. */
	for (i = 0; i < 5; i++)
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_next_log_block(fx->journal, &blk),
				0);
	jbd2_update_log_tail(fx->journal, 14, 80);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			1U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 80UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 14U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1983UL);

	/* Injected SB write error leaves j_tail, j_free, j_tail_sequence intact. */
	for (i = 0; i < 4; i++)
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_next_log_block(fx->journal, &blk),
				0);
	tail_before = fx->journal->j_tail;
	free_before = fx->journal->j_free;
	seq_before = fx->journal->j_tail_sequence;

	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, 64, 64, 0,
						  BLK_STS_IOERR),
			0);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = __jbd2_update_log_tail(fx->journal, seq_before + 1, 84);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, tail_before);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, free_before);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, seq_before);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* 2. Wrapped tail advance (block < j_tail) across ring end + TID wrap. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 0xfffffffeU;
	p.s_head = 2040;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 2040UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 0xffffffffU);

	for (i = 0; i < 20; i++)
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_next_log_block(fx->journal, &blk),
				0);
	/* 8 blocks (2040..2047) + 12 blocks (65..76) -> j_head == 77. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 77UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1963UL);

	/* Stale TID before wrap is ignored; wrapped TID 0 advances tail. */
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_update_log_tail(fx->journal, 0xfffffffeU, 77);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);

	jbd2_update_log_tail(fx->journal, 0U, 77);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 77UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 0U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1983UL);
}

static void test_mark_journal_empty_fields_and_fc_preservation(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x51), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);

	KUNIT_ASSERT_EQ(test, jbd2_journal_flush(fx->journal, 0), 0);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_fast_commit(fx->journal));

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 0U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_head), 68U);
	KUNIT_EXPECT_EQ(test,
			be32_to_cpu(disk_sb->s_feature_incompat) &
			JBD2_FEATURE_INCOMPAT_FAST_COMMIT,
			0U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_checksum),
			be32_to_cpu(jbd2_test_sb_csum(disk_sb)));

	/* Second flush on an already-empty journal writes nothing. */
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_EXPECT_EQ(test, jbd2_journal_flush(fx->journal, 0), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
}

/*
 * Prepare a separate-disk journal where 1 transaction has been committed,
 * checkpointed, and its tail advanced so on-disk s_start == j_head != 0 while
 * j_tail == j_head and j_checkpoint_transactions == NULL.  The next
 * jbd2_journal_flush() or jbd2_journal_destroy() therefore reaches
 * jbd2_mark_journal_empty() directly without any prior SB write.
 */
static struct jbd2_test_fx *
setup_clean_tail_nonzero_s_start(struct kunit *test, unsigned int j_disk_flags)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct shrink_control sc = { .gfp_mask = GFP_KERNEL, .nr_to_scan = 16 };
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, 1024, true, j_disk_flags, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x44), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));

	sync_blockdev(fx->fs_disk->bdev);
	cond_resched();
	KUNIT_ASSERT_EQ(test,
			fx->journal->j_shrinker->scan_objects(fx->journal->j_shrinker,
							      &sc),
			1UL);
	KUNIT_ASSERT_NULL(test, fx->journal->j_checkpoint_transactions);

	jbd2_update_log_tail(fx->journal, fx->journal->j_transaction_sequence,
			     fx->journal->j_head);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 0);
	KUNIT_ASSERT_EQ(test, be32_to_cpu(disk_sb->s_start), 4U);
	return fx;
}

static void test_mark_empty_flush_sb_write_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_superblock_t *disk_sb;

	jbd2_test_known_bug(test,
			    "jbd2_mark_journal_empty() ignores jbd2_write_superblock() failure and sets JBD2_FLUSHED");

	fx = setup_clean_tail_nonzero_s_start(test, 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, 0, 0, 0, BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_flush(fx->journal, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 0);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 4U);
}

/*
 * Item 8: Commit requests, waiting & data-barrier predicate (non-pause-gate).
 */

static void test_log_start_commit_paths_and_wrap(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	handle_t *handle;
	tid_t tid;
	int ret;

	/* 1. Older TID, impossible future TID, running TID, already requested. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_request, 10U);

	/* Equal and older TIDs return 0 without warning. */
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, 10U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, 9U), 0);

	/* Impossible future TID without running txn triggers WARN_ONCE -> 0. */
	kunit_warning_suppress(test) {
		ret = jbd2_log_start_commit(fx->journal, 20U);
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_request, 10U);

	/* Hold handle open so kjournald2 waits while we check already-requested. */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = handle->h_transaction->t_tid;
	KUNIT_EXPECT_EQ(test, tid, 11U);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, tid), 1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_request, 11U);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, tid), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, tid - 1), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, tid), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 11U);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* 2. TID wraparound across 0xffffffff -> 0. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 0xfffffffeU;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = handle->h_transaction->t_tid;
	KUNIT_EXPECT_EQ(test, tid, 0xffffffffU);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, 0xffffffffU),
			1);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, 0xffffffffU),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 0xffffffffU), 0);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = handle->h_transaction->t_tid;
	KUNIT_EXPECT_EQ(test, tid, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, 0xffffffffU),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_log_start_commit(fx->journal, 0U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 0U), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 0U);
}

static void
test_journal_start_commit_running_idle_and_null_ptid(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	handle_t *handle;
	tid_t tid;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 5;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Idle: returns 0, leaves *ptid untouched, tolerates NULL ptid. */
	tid = 0xdeadbeefU;
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, &tid), 0);
	KUNIT_EXPECT_EQ(test, tid, 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, NULL), 0);

	/* Running with non-NULL ptid. */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = 0;
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, &tid), 1);
	KUNIT_EXPECT_EQ(test, tid, 6U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_request, 6U);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 6U), 0);

	/* Running with NULL ptid. */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, NULL), 1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_request, 7U);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 7U), 0);
}

static void test_force_commit_and_nested(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	handle_t *handle;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 1;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Idle: both return 0 and commit nothing. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit_nested(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 1U);

	/* Running txn: force_commit maps progress to 0. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x11), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 2U);

	/* Running txn without active handle: force_commit_nested returns 1. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x22), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit_nested(fx->journal), 1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 3U);

	/*
	 * With an active current->journal_info handle, _nested skips the
	 * running transaction without deadlocking and returns 0.
	 */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit_nested(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 3U);
	KUNIT_EXPECT_NOT_NULL(test, fx->journal->j_running_transaction);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit_nested(fx->journal), 1);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 4U);

	/* Aborted commit: _nested maps negative -EIO to 0 (ret > 0 == 0). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 12, 0x33), 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, JBD2_TEST_SINGLE_JFIRST,
						  JBD2_TEST_SINGLE_JMAXLEN - 1,
						  0, BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit_nested(fx->journal), 0);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* Aborted commit: force_commit propagates negative -EIO. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 13, 0x44), 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, JBD2_TEST_SINGLE_JFIRST,
						  JBD2_TEST_SINGLE_JMAXLEN - 1,
						  0, BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
}

static void test_log_wait_commit_committed_and_aborted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 7;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Already committed TID returns 0 immediately. */
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 7U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 6U), 0);

	/* Started running txn waits cleanly and returns 0. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x42), 0);
	KUNIT_ASSERT_EQ(test, jbd2_log_start_commit(fx->journal, 8U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 8U), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 8U);

	/* Aborted journal returns -EIO even for an already-committed TID. */
	jbd2_journal_abort(fx->journal, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 8U), -EIO);
}

static void test_complete_transaction_and_committed_wrap(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 0xfffffffeU;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Stale vs future TIDs before wrap. */
	KUNIT_EXPECT_EQ(test,
			jbd2_transaction_committed(fx->journal, 0xfffffffeU),
			1);
	KUNIT_EXPECT_EQ(test,
			jbd2_transaction_committed(fx->journal, 0xfffffffdU),
			1);
	KUNIT_EXPECT_EQ(test,
			jbd2_transaction_committed(fx->journal, 0xffffffffU),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 0U), 0);

	/* Completing stale or non-existent idle TID returns 0 without commit. */
	KUNIT_EXPECT_EQ(test,
			jbd2_complete_transaction(fx->journal, 0xfffffffeU), 0);
	KUNIT_EXPECT_EQ(test, jbd2_complete_transaction(fx->journal, 5U), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 0xfffffffeU);

	/* Running TID 0xffffffff completes cleanly. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0xaa), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_transaction_committed(fx->journal, 0xffffffffU),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_complete_transaction(fx->journal, 0xffffffffU), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_transaction_committed(fx->journal, 0xffffffffU),
			1);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 0U), 0);

	/* Wrapped running TID 0 completes cleanly. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0xbb), 0);
	KUNIT_EXPECT_EQ(test, jbd2_complete_transaction(fx->journal, 0U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 0U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 1U), 0);

	/* Repeating complete on now-stale TID 0 is a no-op returning 0. */
	KUNIT_EXPECT_EQ(test, jbd2_complete_transaction(fx->journal, 0U), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 0U);
}

static void test_trans_will_send_data_barrier_non_committing(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	transaction_t *txn;
	handle_t *handle;
	int ret;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* 1. !JBD2_BARRIER always returns 0 without setting t_need_data_flush. */
	write_lock(&fx->journal->j_state_lock);
	fx->journal->j_flags &= ~JBD2_BARRIER;
	write_unlock(&fx->journal->j_state_lock);
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	txn = handle->h_transaction;
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal,
							  txn->t_tid),
			0);
	KUNIT_EXPECT_EQ(test, txn->t_need_data_flush, 0);

	/* 2. With JBD2_BARRIER: committed TID returns 0. */
	write_lock(&fx->journal->j_state_lock);
	fx->journal->j_flags |= JBD2_BARRIER;
	write_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, 10U), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, 9U), 0);

	/* 3. Running TID sets t_need_data_flush = 1 and returns 1. */
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal,
							  txn->t_tid),
			1);
	KUNIT_EXPECT_EQ(test, txn->t_need_data_flush, 1);

	/* 4. Unknown future TID while a different txn is running -> WARN + 0. */
	kunit_warning_suppress(test) {
		ret = jbd2_trans_will_send_data_barrier(fx->journal,
							txn->t_tid + 5);
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	/* Commit Tx 11 so journal is idle, then test unknown future TID -> 0. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	kunit_warning_suppress(test) {
		ret = jbd2_trans_will_send_data_barrier(fx->journal, 99U);
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
}

/*
 * Item 9: Abort, errno & superblock write.
 */

static void test_abort_precedence_and_sb_errno(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 3;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Create a running transaction so first abort kicks off its commit. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x2a), 0);
	KUNIT_ASSERT_NOT_NULL(test, fx->journal->j_running_transaction);

	jbd2_journal_abort(fx->journal, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, 4U), -EIO);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 4U);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_checksum),
			be32_to_cpu(jbd2_test_sb_csum(disk_sb)));

	/* Second abort with non-ESHUTDOWN does not overwrite -EIO or write SB. */
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_journal_abort(fx->journal, -ENOMEM);
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);

	/* Subsequent abort with -ESHUTDOWN overwrites j_errno and writes s_errno=0. */
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_journal_abort(fx->journal, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_errno), 0U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       64, REQ_FUA, true));

	/* Repeated -ESHUTDOWN is a no-op (no second SB write). */
	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_journal_abort(fx->journal, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
}

static void test_errno_ack_clear_and_reopen_persistence(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	handle_t *handle;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Non-aborted, no error. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_errno(fx->journal), 0);
	jbd2_journal_ack_err(fx->journal);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_ACK_ERR, 0UL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_clear_err(fx->journal), 0);

	/* Aborted: errno and clear_err return -EROFS; ack_err sets flag. */
	jbd2_journal_abort(fx->journal, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_journal_errno(fx->journal), -EROFS);
	KUNIT_EXPECT_EQ(test, jbd2_journal_clear_err(fx->journal), -EROFS);
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	jbd2_journal_ack_err(fx->journal);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_ACK_ERR, 0UL);

	/* Close, flush/invalidate cache, and reopen: s_errno persists on disk. */
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);
	sync_blockdev(fx->j_disk->bdev);
	invalidate_bdev(fx->j_disk->bdev);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, jbd2_journal_errno(fx->journal), -EIO);

	/* New handle blocked with -EROFS until error is acked or cleared. */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_EXPECT_TRUE(test, IS_ERR(handle));
	if (IS_ERR(handle))
		KUNIT_EXPECT_EQ(test, PTR_ERR(handle), -EROFS);
	else
		jbd2_journal_stop(handle);

	/* Acking lets handles start while preserving j_errno. */
	jbd2_journal_ack_err(fx->journal);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_ACK_ERR, 0UL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_errno(fx->journal), -EIO);
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	/* Clearing resets j_errno and update_sb_errno persists 0 to disk. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_clear_err(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_errno(fx->journal), 0);
	jbd2_journal_update_sb_errno(fx->journal);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_errno), 0U);
}

static void restore_sb_mapped_action(void *arg)
{
	struct jbd2_test_fx *fx = arg;

	if (fx && fx->journal_alive && fx->journal && fx->journal->j_sb_buffer)
		set_buffer_mapped(fx->journal->j_sb_buffer);
}

static void test_write_superblock_paths(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *sb_bh;
	bool locked;
	int ret;

	/* 1. !JBD2_BARRIER strips FUA|PREFLUSH; retry after pre-existing EIO; !mapped. */
	fx = jbd2_test_fx_create(test, 1024, true, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  restore_sb_mapped_action, fx),
			0);
	sb_bh = fx->journal->j_sb_buffer;

	/* Without JBD2_BARRIER, REQ_FUA | REQ_PREFLUSH are stripped. */
	fx->journal->j_flags &= ~JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail,
					      REQ_PREFLUSH | REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			1U);
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
						0, REQ_FUA, true));
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
						0, REQ_PREFLUSH, true));
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       0, JBD2_JOURNAL_REQ_FLAGS,
					       true));

	/* With JBD2_BARRIER, REQ_PREFLUSH | REQ_FUA are preserved. */
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail,
					      REQ_PREFLUSH | REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       0, REQ_PREFLUSH | REQ_FUA,
					       true));

	/* Pre-existing BH_Write_EIO is cleared and retried successfully. */
	set_buffer_write_io_error(sb_bh);
	clear_buffer_uptodate(sb_bh);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail, REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, buffer_write_io_error(sb_bh));
	KUNIT_EXPECT_TRUE(test, buffer_uptodate(sb_bh));
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));

	/* !buffer_mapped(j_sb_buffer) returns -EIO with buffer unlocked. */
	clear_buffer_mapped(sb_bh);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail, REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	locked = buffer_locked(sb_bh);
	set_buffer_mapped(sb_bh);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, locked);

	/* Injected SB write failure aborts journal and returns -EIO. */
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, 0, 0, 0, BLK_STS_IOERR),
			0);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail, REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	KUNIT_EXPECT_FALSE(test, buffer_write_io_error(sb_bh));
	KUNIT_EXPECT_TRUE(test, buffer_uptodate(sb_bh));

	/* Once aborted, update_sb_log_tail exits early with -EIO and 0 writes. */
	jbd2_test_io_log_reset(fx->j_disk);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail, REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* 2. Async fs_dev wb_err aborts journal and returns -EIO. */
	fx = jbd2_test_fx_create(test, 1024, true, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	mapping_set_error(fx->fs_disk->bdev->bd_mapping, -EIO);
	mutex_lock_io(&fx->journal->j_checkpoint_mutex);
	ret = jbd2_journal_update_sb_log_tail(fx->journal,
					      fx->journal->j_tail_sequence,
					      fx->journal->j_tail, REQ_FUA);
	mutex_unlock(&fx->journal->j_checkpoint_mutex);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
}

/*
 * Item 10: Flush, erase (discard/zeroout), wipe & destroy.
 */

static void test_flush_basic_and_aborted(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 5;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Leave running txn uncommitted so flush must commit + checkpoint + empty. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x6b), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);

	KUNIT_EXPECT_EQ(test, jbd2_journal_flush(fx->journal, 0), 0);
	KUNIT_EXPECT_NULL(test, fx->journal->j_running_transaction);
	KUNIT_EXPECT_NULL(test, fx->journal->j_committing_transaction);
	KUNIT_EXPECT_NULL(test, fx->journal->j_checkpoint_transactions);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, fx->journal->j_tail);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence,
			fx->journal->j_transaction_sequence);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x6b);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 0U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 7U);

	/* Aborted journal returns -EIO. */
	jbd2_journal_abort(fx->journal, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_journal_flush(fx->journal, 0), -EIO);
}

static void test_erase_flag_validation_and_nodiscard(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	/* Disk with discard support: invalid flag combinations -> -EINVAL. */
	fx = jbd2_test_fx_create(test, 1024, false, JBD2_TEST_DISK_DISCARD, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD |
					   JBD2_JOURNAL_FLUSH_ZEROOUT),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_flush(fx->journal, BIT(4)), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD | BIT(8)),
			-EINVAL);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* Disk without discard support: DISCARD -> -EOPNOTSUPP. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			-EOPNOTSUPP);
}

struct erase_io_summary {
	u64 starts[8];
	u32 lens[8];
	unsigned int nr_erases;
	unsigned int nr_flushes;
	int last_erase_idx;
	int first_flush_idx;
};

static void collect_erase_io(struct jbd2_test_disk *d, enum jbd2_io_op erase_op,
			     struct erase_io_summary *s)
{
	unsigned long flags;
	unsigned int i;

	memset(s, 0, sizeof(*s));
	s->last_erase_idx = -1;
	s->first_flush_idx = -1;

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < d->io_log_count; i++) {
		const struct jbd2_io_event *ev = &d->io_log[i];

		if (ev->task != current)
			continue;
		if (ev->op == erase_op) {
			if (s->nr_erases < ARRAY_SIZE(s->starts)) {
				s->starts[s->nr_erases] = ev->blocknr;
				s->lens[s->nr_erases] = ev->nr_blocks;
			}
			s->nr_erases++;
			s->last_erase_idx = (int)i;
		} else if (ev->op == JBD2_IO_FLUSH) {
			if (s->first_flush_idx < 0)
				s->first_flush_idx = (int)i;
			s->nr_flushes++;
		}
	}
	spin_unlock_irqrestore(&d->io_lock, flags);
}

static void test_erase_contiguous_and_discontiguous_extents(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct erase_io_summary sum;
	journal_superblock_t *disk_sb;

	/*
	 * 1. Contiguous coalescing on single disk: FS [0, 64), SB at 64,
	 * log [65, 2048).  Must erase only [65, 2048) in 1 op + final FLUSH.
	 */
	fx = jbd2_test_fx_create(test, 1024, false,
				 JBD2_TEST_DISK_DISCARD |
				 JBD2_TEST_DISK_DISCARD_POISON, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x55), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_flush(fx->journal, 0), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			0);
	collect_erase_io(fx->j_disk, JBD2_IO_DISCARD, &sum);
	KUNIT_EXPECT_EQ(test, sum.nr_erases, 1U);
	KUNIT_EXPECT_EQ(test, sum.starts[0], 65ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[0], 1983U);
	KUNIT_EXPECT_EQ(test, sum.nr_flushes, 1U);
	KUNIT_EXPECT_GT(test, sum.first_flush_idx, sum.last_erase_idx);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_header.h_magic),
			(u32)JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x55);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 65)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 2047)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);

	/* Contiguous ZEROOUT overwrites poisoned blocks with 0x00 + FLUSH. */
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_ZEROOUT),
			0);
	collect_erase_io(fx->j_disk, JBD2_IO_WRITE_ZEROES, &sum);
	KUNIT_EXPECT_EQ(test, sum.nr_erases, 1U);
	KUNIT_EXPECT_EQ(test, sum.starts[0], 65ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[0], 1983U);
	KUNIT_EXPECT_EQ(test, sum.nr_flushes, 1U);
	KUNIT_EXPECT_GT(test, sum.first_flush_idx, sum.last_erase_idx);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_header.h_magic),
			(u32)JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 65)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 2047)[0], (u8)0x00);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/*
	 * 2. Discontiguous j_bmap extent splitting (3 extents + gap blocks)
	 * for both DISCARD and ZEROOUT.
	 */
	disk = jbd2_test_disk_create(test, 1024, 2048,
				     JBD2_TEST_DISK_DISCARD |
				     JBD2_TEST_DISK_DISCARD_POISON);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 0, 1024);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1024;
	jbd2_test_format(disk, &p);

	/* Sentinel byte in gap blocks between physical extents. */
	memset(jbd2_test_block(disk, 600), 0xab, 1024);
	memset(jbd2_test_block(disk, 650), 0xab, 1024);
	memset(jbd2_test_block(disk, 699), 0xab, 1024);
	memset(jbd2_test_block(disk, 1250), 0xab, 1024);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	fx->journal->j_bmap = bmap_three_extents_cb;

	jbd2_test_io_log_reset(disk);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			0);
	collect_erase_io(disk, JBD2_IO_DISCARD, &sum);
	KUNIT_EXPECT_EQ(test, sum.nr_erases, 3U);
	KUNIT_EXPECT_EQ(test, sum.starts[0], 100ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[0], 500U);
	KUNIT_EXPECT_EQ(test, sum.starts[1], 700ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[1], 522U);
	KUNIT_EXPECT_EQ(test, sum.starts[2], 1300ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[2], 1U);
	KUNIT_EXPECT_EQ(test, sum.nr_flushes, 1U);
	KUNIT_EXPECT_GT(test, sum.first_flush_idx, sum.last_erase_idx);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 100)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 599)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 700)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 1221)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 1300)[0],
			(u8)JBD2_TEST_DISCARD_POISON_BYTE);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 600)[0], (u8)0xab);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 650)[0], (u8)0xab);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 699)[0], (u8)0xab);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 1250)[0], (u8)0xab);

	jbd2_test_io_log_reset(disk);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_ZEROOUT),
			0);
	collect_erase_io(disk, JBD2_IO_WRITE_ZEROES, &sum);
	KUNIT_EXPECT_EQ(test, sum.nr_erases, 3U);
	KUNIT_EXPECT_EQ(test, sum.starts[0], 100ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[0], 500U);
	KUNIT_EXPECT_EQ(test, sum.starts[1], 700ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[1], 522U);
	KUNIT_EXPECT_EQ(test, sum.starts[2], 1300ULL);
	KUNIT_EXPECT_EQ(test, sum.lens[2], 1U);
	KUNIT_EXPECT_EQ(test, sum.nr_flushes, 1U);
	KUNIT_EXPECT_GT(test, sum.first_flush_idx, sum.last_erase_idx);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 100)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 1221)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 1300)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 600)[0], (u8)0xab);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(disk, 1250)[0], (u8)0xab);

	fx->journal->j_bmap = NULL;
}

static void test_erase_error_propagation(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, 1024, true, JBD2_TEST_DISK_DISCARD, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* 1. Discard error stops before final flush. */
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_DISCARD,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			-EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_FLUSH, true),
			0U);
	jbd2_test_fault_clear(fx->j_disk);

	/* 2. Zeroout error stops before final flush. */
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk,
						  JBD2_IO_WRITE_ZEROES, false,
						  0, 0, 0, BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_ZEROOUT),
			-EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_FLUSH, true),
			0U);
	jbd2_test_fault_clear(fx->j_disk);

	/* 3. j_bmap error aborts scan before issuing any discard. */
	jbd2_test_io_log_reset(fx->j_disk);
	fx->journal->j_bmap = bmap_fail_at_100_cb;
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			-EIO);
	fx->journal->j_bmap = NULL;
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_DISCARD,
					       true),
			0U);

	/* 4. Final flush error propagates after discard completes. */
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_FLUSH,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_DISCARD),
			-EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_DISCARD,
					       true),
			1U);
	jbd2_test_fault_clear(fx->j_disk);
}

static void test_erase_skips_after_sb_write_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_superblock_t *disk_sb;

	jbd2_test_known_bug(test,
			    "jbd2_journal_flush() runs __jbd2_journal_erase() and returns 0 after jbd2_mark_journal_empty() superblock write failure");

	fx = setup_clean_tail_nonzero_s_start(test, JBD2_TEST_DISK_DISCARD);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, 0, 0, 0, BLK_STS_IOERR),
			0);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_flush(fx->journal,
					   JBD2_JOURNAL_FLUSH_ZEROOUT),
			-EIO);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE_ZEROES,
					       true),
			0U);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 0);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 4U);
}

static void write_dirty_log_txns(struct kunit *test, struct jbd2_test_disk *d,
				 const struct jbd2_test_sb_params *p,
				 unsigned int nr_txns, bool corrupt_first)
{
	struct jbd2_img_tag tag;
	u8 *payload;
	unsigned int i;

	payload = kunit_kzalloc(test, p->blocksize, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	for (i = 0; i < nr_txns; i++) {
		u64 base = p->s_start + (u64)i * 3;
		u32 tid = p->s_sequence + i;

		memset(payload, (u8)(0xa0 + i), p->blocksize);
		tag.blocknr = 10 + i;
		tag.flags = 0;
		tag.data = payload;

		jbd2_img_write_descriptor(d, base, tid, p->s_feature_incompat,
					  p->uuid, &tag, 1, false);
		jbd2_img_write_data(d, base + 1, payload, p->blocksize);
		jbd2_img_write_commit(d, base + 2, tid, p->s_feature_compat,
				      p->s_feature_incompat, p->uuid, 100 + i,
				      0, 0, false, corrupt_first && i == 0);
	}
}

static void test_wipe_clean_and_dirty_modes(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;

	/* 1. Clean journal (s_start == 0): wipe(0) and wipe(1) are no-ops. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_start = 0;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 0), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 1), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_NONE, true),
			0U);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/* 2. Dirty journal with write = 0: skips recovery, touches no blocks. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_start = 65;
	jbd2_test_format(fx->j_disk, &p);
	write_dirty_log_txns(test, fx->j_disk, &p, 2, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 0), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 71UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 65U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* 3. Dirty journal with write = 1: marks SB empty and sets JBD2_FLUSHED. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	write_dirty_log_txns(test, fx->j_disk, &p, 2, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 1), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 71UL);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       64, REQ_FUA, true));
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 0U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_head), 71U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);
}

static void test_wipe_nowrite_then_load_no_sb_write(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "jbd2_journal_wipe(journal, 0) followed by jbd2_journal_load() still writes the superblock");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_start = 65;
	jbd2_test_format(fx->j_disk, &p);
	write_dirty_log_txns(test, fx->j_disk, &p, 1, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_ASSERT_EQ(test, jbd2_journal_wipe(fx->journal, 0), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

static void test_wipe_then_load_preserves_next_tid(struct kunit *test)
{
	static const int write_modes[] = { 1, 0 };
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	int i;

	jbd2_test_known_bug(test,
			    "jbd2_journal_wipe() followed by jbd2_journal_load() resets j_transaction_sequence to s_sequence + 1");

	for (i = 0; i < ARRAY_SIZE(write_modes); i++) {
		fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
		jbd2_test_sb_params_default(&p, 1024, false);
		p.s_sequence = 10;
		p.s_start = 65;
		jbd2_test_format(fx->j_disk, &p);
		write_dirty_log_txns(test, fx->j_disk, &p, 3, false);

		KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_wipe(fx->journal, write_modes[i]),
				0);
		KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 14U);
		KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
		KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 14U);
		KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);
	}
}

static void test_wipe_corrupt_commit_then_load_succeeds(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "j_failed_commit set during jbd2_journal_wipe() scan makes subsequent jbd2_journal_load() fail with -EFSCORRUPTED");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_start = 65;
	jbd2_test_format(fx->j_disk, &p);
	write_dirty_log_txns(test, fx->j_disk, &p, 1, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_wipe(fx->journal, 1), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
}

static void test_destroy_normal_aborted_and_checkpoint_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;

	/* 1. Normal destroy commits pending txn, checkpoints, bumps s_sequence. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 20;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x77), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x77);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 64);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 0U);
	/* Tx 21 committed -> j_transaction_sequence=22 -> ++ -> s_sequence=23. */
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 23U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       64, REQ_PREFLUSH | REQ_FUA,
					       true));

	/* 2. Aborted journal destroy returns -EIO. */
	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	jbd2_journal_abort(fx->journal, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* 3. Checkpoint write failure returns -EIO and tears down remaining txns. */
	fx = jbd2_test_fx_create(test, 1024, true, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x81), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x82), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_WRITE,
						  true, 10, 10, 0,
						  BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 0);
	KUNIT_EXPECT_NE(test, be32_to_cpu(disk_sb->s_start), 0U);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);
}

static void test_destroy_sb_write_error_mark_empty(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_superblock_t *disk_sb;

	jbd2_test_known_bug(test,
			    "jbd2_journal_destroy() returns 0 when final jbd2_mark_journal_empty() superblock write fails");

	fx = setup_clean_tail_nonzero_s_start(test, 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, 0, 0, 0, BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 0);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 4U);
}

/*
 * Item 11: Fast-commit JBD2 APIs (non-2nd-thread).
 */

static void test_fc_begin_commit_states(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	/* ts_tid == 0 -> -EINVAL. */
	KUNIT_EXPECT_EQ(test, jbd2_fc_begin_commit(fx->journal, 11U), -EINVAL);

	/* Perform one full commit -> ts_tid == 1, j_commit_sequence == 11. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x31), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));

	/* Already-committed TID -> -EALREADY. */
	KUNIT_EXPECT_EQ(test, jbd2_fc_begin_commit(fx->journal, 11U),
			-EALREADY);
	KUNIT_EXPECT_EQ(test, jbd2_fc_begin_commit(fx->journal, 10U),
			-EALREADY);

	/* Uncommitted TID succeeds and sets JBD2_FAST_COMMIT_ONGOING. */
	KUNIT_EXPECT_EQ(test, jbd2_fc_begin_commit(fx->journal, 12U), 0);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING,
			0UL);
	KUNIT_EXPECT_EQ(test, jbd2_fc_end_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING,
			0UL);

	/* JBD2_FLUSHED set (after flush) -> -EINVAL even with ts_tid > 0. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_flush(fx->journal, 0), 0);
	KUNIT_EXPECT_EQ(test, jbd2_fc_begin_commit(fx->journal, 12U), -EINVAL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING,
			0UL);

	/* Aborted journal -> -EIO. */
	jbd2_journal_abort(fx->journal, -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_fc_begin_commit(fx->journal, 12U), -EIO);
}

struct fc_cleanup_rec {
	unsigned int count;
	int full[4];
	tid_t tid[4];
};

static DEFINE_SPINLOCK(fc_cleanup_lock);
static struct fc_cleanup_rec fc_cleanup_log;

static void test_fc_cleanup_cb(journal_t *journal, int full, tid_t tid)
{
	unsigned long flags;

	spin_lock_irqsave(&fc_cleanup_lock, flags);
	if (fc_cleanup_log.count < ARRAY_SIZE(fc_cleanup_log.full)) {
		fc_cleanup_log.full[fc_cleanup_log.count] = full;
		fc_cleanup_log.tid[fc_cleanup_log.count] = tid;
	}
	fc_cleanup_log.count++;
	spin_unlock_irqrestore(&fc_cleanup_lock, flags);
}

static void reset_fc_cleanup_log(void)
{
	unsigned long flags;

	spin_lock_irqsave(&fc_cleanup_lock, flags);
	memset(&fc_cleanup_log, 0, sizeof(fc_cleanup_log));
	spin_unlock_irqrestore(&fc_cleanup_lock, flags);
}

static void test_fc_end_commit_and_fallback(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct fc_cleanup_rec snap;
	unsigned long flags;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	/* Seed one full commit so ts_tid == 1 and JBD2_FLUSHED is clear. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x11), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));

	fx->journal->j_fc_cleanup_callback = test_fc_cleanup_cb;

	/* 1. Normal jbd2_fc_end_commit: callback(journal, 0, 0), flags clear. */
	KUNIT_ASSERT_EQ(test, jbd2_fc_begin_commit(fx->journal, 12U), 0);
	reset_fc_cleanup_log();
	KUNIT_EXPECT_EQ(test, jbd2_fc_end_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING,
			0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FULL_COMMIT_ONGOING,
			0UL);

	spin_lock_irqsave(&fc_cleanup_lock, flags);
	snap = fc_cleanup_log;
	spin_unlock_irqrestore(&fc_cleanup_lock, flags);
	KUNIT_EXPECT_EQ(test, snap.count, 1U);
	KUNIT_EXPECT_EQ(test, snap.full[0], 0);
	KUNIT_EXPECT_EQ(test, snap.tid[0], 0U);

	/* 2. jbd2_fc_end_commit_fallback with running Tx 12 commits it. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x22), 0);
	KUNIT_ASSERT_EQ(test, jbd2_fc_begin_commit(fx->journal, 12U), 0);
	reset_fc_cleanup_log();
	KUNIT_EXPECT_EQ(test, jbd2_fc_end_commit_fallback(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 2));
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING,
			0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FULL_COMMIT_ONGOING,
			0UL);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 12U), 1);

	spin_lock_irqsave(&fc_cleanup_lock, flags);
	snap = fc_cleanup_log;
	spin_unlock_irqrestore(&fc_cleanup_lock, flags);
	KUNIT_EXPECT_EQ(test, snap.count, 2U);
	KUNIT_EXPECT_EQ(test, snap.full[0], 0);
	KUNIT_EXPECT_EQ(test, snap.tid[0], 12U);
	KUNIT_EXPECT_EQ(test, snap.full[1], 1);
	KUNIT_EXPECT_EQ(test, snap.tid[1], 12U);

	fx->journal->j_fc_cleanup_callback = NULL;
}

static void test_fc_end_commit_fallback_no_running_txn(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "jbd2_fc_end_commit_fallback() strands JBD2_FULL_COMMIT_ONGOING when j_running_transaction is NULL");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_sequence = 10;
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x41), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));
	KUNIT_ASSERT_NULL(test, fx->journal->j_running_transaction);

	KUNIT_ASSERT_EQ(test, jbd2_fc_begin_commit(fx->journal, 12U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_fc_end_commit_fallback(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING,
			0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FULL_COMMIT_ONGOING,
			0UL);
}

static void test_fc_get_buf_allocation_full_and_bmap_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh;
	int i;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	p.s_num_fc_blks = 8;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);
	/* j_last=2040, j_fc_first=2041, j_fc_last=2048 -> 7 usable FC blocks. */
	KUNIT_ASSERT_EQ(test, fx->journal->j_fc_first, 2041UL);
	KUNIT_ASSERT_EQ(test, fx->journal->j_fc_last, 2048UL);

	for (i = 0; i < 7; i++) {
		bh = NULL;
		if (jbd2_fc_get_buf(fx->journal, &bh) != 0 || !bh) {
			KUNIT_FAIL(test, "jbd2_fc_get_buf(%d) failed", i);
			goto out_release;
		}
		KUNIT_EXPECT_EQ(test, (u64)bh->b_blocknr, (u64)(2041 + i));
		KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, i + 1);
		KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_fc_wbuf[i], bh);
	}

	/* Full FC area returns -EINVAL leaving j_fc_off unchanged. */
	bh = ERR_PTR(-EINVAL);
	KUNIT_EXPECT_EQ(test, jbd2_fc_get_buf(fx->journal, &bh), -EINVAL);
	KUNIT_EXPECT_NULL(test, bh);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, 7);

	jbd2_fc_release_bufs(fx->journal);
	fx->journal->j_fc_off = 0;

	/* j_bmap failure returns error leaving j_fc_off unchanged. */
	if (jbd2_fc_get_buf(fx->journal, &bh) != 0 ||
	    jbd2_fc_get_buf(fx->journal, &bh) != 0) {
		KUNIT_FAIL(test, "jbd2_fc_get_buf() setup failed");
		goto out_release;
	}
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, 2);

	fx->journal->j_bmap = bmap_fail_eio_cb;
	bh = ERR_PTR(-EINVAL);
	KUNIT_EXPECT_EQ(test, jbd2_fc_get_buf(fx->journal, &bh), -EIO);
	fx->journal->j_bmap = NULL;
	KUNIT_EXPECT_NULL(test, bh);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, 2);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf[2]);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));

out_release:
	jbd2_fc_release_bufs(fx->journal);
}

static void submit_fc_buf(struct buffer_head *bh, u8 fill)
{
	lock_buffer(bh);
	memset(bh->b_data, fill, bh->b_size);
	clear_buffer_dirty(bh);
	set_buffer_uptodate(bh);
	bh_submit(bh, REQ_OP_WRITE | JBD2_JOURNAL_REQ_FLAGS, bh_end_write);
}

static void test_fc_wait_and_release_bufs_and_older_err(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bhs[4];
	int i;

	/* 1. Normal wait releases all buffers and persists written data. */
	fx = jbd2_test_fx_create(test, 1024, true, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_num_fc_blks = 8;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	for (i = 0; i < 3; i++) {
		if (jbd2_fc_get_buf(fx->journal, &bhs[i]) != 0) {
			KUNIT_FAIL(test, "jbd2_fc_get_buf(%d) failed", i);
			jbd2_fc_wait_bufs(fx->journal, i);
			jbd2_fc_release_bufs(fx->journal);
			return;
		}
		submit_fc_buf(bhs[i], (u8)(0xa1 + i));
	}

	KUNIT_EXPECT_EQ(test, jbd2_fc_wait_bufs(fx->journal, 3), 0);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf[i]);
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 2041 + i)[0],
				(u8)(0xa1 + i));
	}
	/* Releasing again after all buffers are NULL is a safe no-op. */
	jbd2_fc_release_bufs(fx->journal);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);

	/*
	 * 2. Write error on an older buffer (index 1 of 4): reverse-order wait
	 * releases indices 3 and 2, sets j_fc_off = i + 1 (2), and returns
	 * -EIO so jbd2_fc_release_bufs() cleanly releases indices 1 and 0.
	 */
	fx = jbd2_test_fx_create(test, 1024, true, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	/* Fail only FC block index 1 (physical block 2042). */
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, 2042, 2042, 0,
						  BLK_STS_IOERR),
			0);
	for (i = 0; i < 4; i++) {
		if (jbd2_fc_get_buf(fx->journal, &bhs[i]) != 0) {
			KUNIT_FAIL(test, "jbd2_fc_get_buf(%d) failed", i);
			jbd2_fc_wait_bufs(fx->journal, i);
			jbd2_fc_release_bufs(fx->journal);
			return;
		}
		submit_fc_buf(bhs[i], (u8)(0xb0 + i));
	}

	KUNIT_EXPECT_EQ(test, jbd2_fc_wait_bufs(fx->journal, 4), -EIO);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, 2);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf[3]);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf[2]);
	KUNIT_EXPECT_NOT_NULL(test, fx->journal->j_fc_wbuf[1]);
	KUNIT_EXPECT_NOT_NULL(test, fx->journal->j_fc_wbuf[0]);

	jbd2_fc_release_bufs(fx->journal);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf[1]);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_wbuf[0]);
}

/*
 * Item 12: Metadata shadowing, journal_head, jbd2_inode, shrinker & procfs.
 */

struct test_frozen_trigger {
	struct jbd2_buffer_trigger_type base;
	unsigned int calls;
	bool write_magic;
	u8 marker;
};

static void test_frozen_trigger_fn(struct jbd2_buffer_trigger_type *type,
				   struct buffer_head *bh, void *mapped_data,
				   size_t size)
{
	struct test_frozen_trigger *t =
		container_of(type, struct test_frozen_trigger, base);
	u8 *buf = mapped_data;

	t->calls++;
	if (t->write_magic)
		*(__be32 *)buf = cpu_to_be32(JBD2_MAGIC_NUMBER);
	else if (size > 8)
		buf[8] = t->marker;
}

static void cleanup_shadowed_buf(struct kunit *test, handle_t *handle,
				 struct buffer_head *bh,
				 struct journal_head *jh,
				 struct buffer_head *new_bh)
{
	if (new_bh) {
		clear_buffer_dirty(new_bh);
		__brelse(new_bh);
		free_buffer_head(new_bh);
	}
	clear_buffer_shadow(bh);
	jbd2_journal_set_triggers(bh, NULL);
	spin_lock(&jh->b_state_lock);
	kfree(jh->b_frozen_data);
	jh->b_frozen_data = NULL;
	jh->b_frozen_triggers = NULL;
	spin_unlock(&jh->b_state_lock);
	jbd2_journal_put_journal_head(jh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_forget(handle, bh), 0);
}

static void test_write_metadata_buffer_direct_folio_reuse(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct test_frozen_trigger trig = {
		.base.t_frozen = test_frozen_trigger_fn,
		.marker = 0x42,
	};
	struct buffer_head *bh, *new_bh = NULL;
	struct journal_head *jh;
	handle_t *handle;
	int err, esc;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));

	bh = __getblk(fx->fs_disk->bdev, 10, 1024);
	KUNIT_EXPECT_NOT_NULL(test, bh);
	if (!bh)
		goto out_stop;

	err = jbd2_journal_get_write_access(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (err) {
		brelse(bh);
		goto out_stop;
	}

	memset(bh->b_data, 0x24, 1024);
	set_buffer_uptodate(bh);
	jbd2_journal_set_triggers(bh, &trig.base);
	err = jbd2_journal_dirty_metadata(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (err) {
		jbd2_journal_set_triggers(bh, NULL);
		brelse(bh);
		goto out_stop;
	}

	jh = jbd2_journal_grab_journal_head(bh);
	KUNIT_EXPECT_NOT_NULL(test, jh);
	if (!jh) {
		brelse(bh);
		goto out_stop;
	}

	esc = jbd2_journal_write_metadata_buffer(handle->h_transaction, jh,
						 &new_bh, 65);
	KUNIT_EXPECT_EQ(test, esc, 0);
	KUNIT_EXPECT_EQ(test, trig.calls, 1U);
	KUNIT_EXPECT_EQ(test, (u8)bh->b_data[8], (u8)0x42);
	KUNIT_EXPECT_TRUE(test, buffer_shadow(bh));
	KUNIT_EXPECT_EQ(test, jh->b_jlist, BJ_Shadow);
	KUNIT_EXPECT_NULL(test, jh->b_frozen_data);
	KUNIT_EXPECT_NOT_NULL(test, new_bh);
	if (new_bh) {
		KUNIT_EXPECT_PTR_EQ(test, new_bh->b_folio, bh->b_folio);
		KUNIT_EXPECT_PTR_EQ(test, new_bh->b_data, bh->b_data);
		KUNIT_EXPECT_EQ(test, new_bh->b_size, bh->b_size);
		KUNIT_EXPECT_PTR_EQ(test, new_bh->b_bdev, fx->j_disk->bdev);
		KUNIT_EXPECT_EQ(test, (u64)new_bh->b_blocknr, 65ULL);
		KUNIT_EXPECT_PTR_EQ(test, new_bh->b_private, bh);
		KUNIT_EXPECT_TRUE(test, buffer_mapped(new_bh));
		KUNIT_EXPECT_TRUE(test, buffer_dirty(new_bh));
	}

	cleanup_shadowed_buf(test, handle, bh, jh, new_bh);
out_stop:
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void
test_write_metadata_buffer_escape_copy_and_trigger(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct test_frozen_trigger trig = {
		.base.t_frozen = test_frozen_trigger_fn,
		.write_magic = true,
	};
	struct buffer_head *bh, *new_bh;
	struct journal_head *jh;
	transaction_t *txn;
	handle_t *handle;
	int err, esc;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	txn = handle->h_transaction;

	/* 1. Data starting with JBD2_MAGIC_NUMBER gets escaped slab copy. */
	bh = __getblk(fx->fs_disk->bdev, 10, 1024);
	KUNIT_EXPECT_NOT_NULL(test, bh);
	if (bh) {
		err = jbd2_journal_get_write_access(handle, bh);
		KUNIT_EXPECT_EQ(test, err, 0);
		if (!err) {
			memset(bh->b_data, 0x55, 1024);
			*(__be32 *)bh->b_data = cpu_to_be32(JBD2_MAGIC_NUMBER);
			set_buffer_uptodate(bh);
			err = jbd2_journal_dirty_metadata(handle, bh);
			KUNIT_EXPECT_EQ(test, err, 0);
		}
		jh = !err ? jbd2_journal_grab_journal_head(bh) : NULL;
		if (jh) {
			new_bh = NULL;
			esc = jbd2_journal_write_metadata_buffer(txn, jh,
								 &new_bh, 65);
			KUNIT_EXPECT_EQ(test, esc, 1);
			KUNIT_EXPECT_TRUE(test, buffer_shadow(bh));
			KUNIT_EXPECT_EQ(test, jh->b_jlist, BJ_Shadow);
			KUNIT_EXPECT_NOT_NULL(test, jh->b_frozen_data);
			KUNIT_EXPECT_EQ(test,
					be32_to_cpup((const __be32 *)bh->b_data),
					(u32)JBD2_MAGIC_NUMBER);
			KUNIT_EXPECT_NOT_NULL(test, new_bh);
			if (new_bh) {
				KUNIT_EXPECT_NULL(test, new_bh->b_folio);
				KUNIT_EXPECT_PTR_EQ(test, new_bh->b_data,
						    jh->b_frozen_data);
				KUNIT_EXPECT_EQ(test,
						be32_to_cpup((const __be32 *)new_bh->b_data),
						0U);
				KUNIT_EXPECT_EQ(test, (u8)new_bh->b_data[4],
						(u8)0x55);
			}
			cleanup_shadowed_buf(test, handle, bh, jh, new_bh);
		} else {
			brelse(bh);
		}
	}

	/* 2. t_frozen trigger writing JBD2_MAGIC_NUMBER triggers escaping. */
	bh = __getblk(fx->fs_disk->bdev, 11, 1024);
	KUNIT_EXPECT_NOT_NULL(test, bh);
	if (bh) {
		err = jbd2_journal_get_write_access(handle, bh);
		KUNIT_EXPECT_EQ(test, err, 0);
		if (!err) {
			memset(bh->b_data, 0x77, 1024);
			set_buffer_uptodate(bh);
			jbd2_journal_set_triggers(bh, &trig.base);
			err = jbd2_journal_dirty_metadata(handle, bh);
			KUNIT_EXPECT_EQ(test, err, 0);
		}
		jh = !err ? jbd2_journal_grab_journal_head(bh) : NULL;
		if (jh) {
			new_bh = NULL;
			esc = jbd2_journal_write_metadata_buffer(txn, jh,
								 &new_bh, 66);
			KUNIT_EXPECT_EQ(test, esc, 1);
			KUNIT_EXPECT_EQ(test, trig.calls, 1U);
			KUNIT_EXPECT_PTR_EQ(test, jh->b_frozen_triggers,
					    &trig.base);
			KUNIT_EXPECT_EQ(test,
					be32_to_cpup((const __be32 *)bh->b_data),
					(u32)JBD2_MAGIC_NUMBER);
			KUNIT_EXPECT_NOT_NULL(test, new_bh);
			if (new_bh) {
				KUNIT_EXPECT_NULL(test, new_bh->b_folio);
				KUNIT_EXPECT_PTR_EQ(test, new_bh->b_data,
						    jh->b_frozen_data);
				KUNIT_EXPECT_EQ(test,
						be32_to_cpup((const __be32 *)new_bh->b_data),
						0U);
				KUNIT_EXPECT_EQ(test, (u8)new_bh->b_data[4],
						(u8)0x77);
			}
			cleanup_shadowed_buf(test, handle, bh, jh, new_bh);
		} else {
			if (buffer_jbd(bh))
				jbd2_journal_set_triggers(bh, NULL);
			brelse(bh);
		}
	}

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_write_metadata_buffer_reuses_frozen_data(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct test_frozen_trigger trig = {
		.base.t_frozen = test_frozen_trigger_fn,
		.marker = 0x99,
	};
	struct buffer_head *bh, *new_bh;
	struct journal_head *jh;
	transaction_t *txn;
	handle_t *handle;
	char *frozen;
	int err, esc;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	txn = handle->h_transaction;

	/* 1. Existing b_frozen_data without magic: reused directly, no trigger. */
	bh = __getblk(fx->fs_disk->bdev, 10, 1024);
	KUNIT_EXPECT_NOT_NULL(test, bh);
	if (bh) {
		err = jbd2_journal_get_write_access(handle, bh);
		KUNIT_EXPECT_EQ(test, err, 0);
		if (!err) {
			memset(bh->b_data, 0x11, 1024);
			set_buffer_uptodate(bh);
			jbd2_journal_set_triggers(bh, &trig.base);
			err = jbd2_journal_dirty_metadata(handle, bh);
			KUNIT_EXPECT_EQ(test, err, 0);
		}
		jh = !err ? jbd2_journal_grab_journal_head(bh) : NULL;
		frozen = jh ? kmalloc(1024, GFP_NOFS) : NULL;
		KUNIT_EXPECT_NOT_NULL(test, frozen);
		if (jh && frozen) {
			memset(frozen, 0x66, 1024);
			spin_lock(&jh->b_state_lock);
			jh->b_frozen_data = frozen;
			spin_unlock(&jh->b_state_lock);

			new_bh = NULL;
			esc = jbd2_journal_write_metadata_buffer(txn, jh,
								 &new_bh, 65);
			KUNIT_EXPECT_EQ(test, esc, 0);
			KUNIT_EXPECT_EQ(test, trig.calls, 0U);
			KUNIT_EXPECT_NOT_NULL(test, new_bh);
			if (new_bh) {
				KUNIT_EXPECT_NULL(test, new_bh->b_folio);
				KUNIT_EXPECT_PTR_EQ(test, new_bh->b_data,
						    frozen);
				KUNIT_EXPECT_EQ(test, (u8)frozen[0], (u8)0x66);
			}
			cleanup_shadowed_buf(test, handle, bh, jh, new_bh);
		} else {
			kfree(frozen);
			if (jh) {
				jbd2_journal_set_triggers(bh, NULL);
				jbd2_journal_put_journal_head(jh);
			} else if (buffer_jbd(bh)) {
				jbd2_journal_set_triggers(bh, NULL);
			}
			brelse(bh);
		}
	}

	/* 2. Existing b_frozen_data with magic: escaped in place, original intact. */
	bh = __getblk(fx->fs_disk->bdev, 11, 1024);
	KUNIT_EXPECT_NOT_NULL(test, bh);
	if (bh) {
		err = jbd2_journal_get_write_access(handle, bh);
		KUNIT_EXPECT_EQ(test, err, 0);
		if (!err) {
			memset(bh->b_data, 0x77, 1024);
			set_buffer_uptodate(bh);
			jbd2_journal_set_triggers(bh, &trig.base);
			err = jbd2_journal_dirty_metadata(handle, bh);
			KUNIT_EXPECT_EQ(test, err, 0);
		}
		jh = !err ? jbd2_journal_grab_journal_head(bh) : NULL;
		frozen = jh ? kmalloc(1024, GFP_NOFS) : NULL;
		KUNIT_EXPECT_NOT_NULL(test, frozen);
		if (jh && frozen) {
			memset(frozen, 0x88, 1024);
			*(__be32 *)frozen = cpu_to_be32(JBD2_MAGIC_NUMBER);
			spin_lock(&jh->b_state_lock);
			jh->b_frozen_data = frozen;
			spin_unlock(&jh->b_state_lock);

			new_bh = NULL;
			esc = jbd2_journal_write_metadata_buffer(txn, jh,
								 &new_bh, 66);
			KUNIT_EXPECT_EQ(test, esc, 1);
			KUNIT_EXPECT_EQ(test, trig.calls, 0U);
			KUNIT_EXPECT_EQ(test, (u8)bh->b_data[0], (u8)0x77);
			KUNIT_EXPECT_NOT_NULL(test, new_bh);
			if (new_bh) {
				KUNIT_EXPECT_NULL(test, new_bh->b_folio);
				KUNIT_EXPECT_PTR_EQ(test, new_bh->b_data,
						    frozen);
				KUNIT_EXPECT_EQ(test,
						be32_to_cpup((const __be32 *)frozen),
						0U);
				KUNIT_EXPECT_EQ(test, (u8)frozen[4], (u8)0x88);
			}
			cleanup_shadowed_buf(test, handle, bh, jh, new_bh);
		} else {
			kfree(frozen);
			if (jh) {
				jbd2_journal_set_triggers(bh, NULL);
				jbd2_journal_put_journal_head(jh);
			} else if (buffer_jbd(bh)) {
				jbd2_journal_set_triggers(bh, NULL);
			}
			brelse(bh);
		}
	}

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_journal_head_add_grab_put_lifecycle(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh;
	struct journal_head *jh, *jh2, *jh3;
	int b_count_init;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	bh = __getblk(fx->fs_disk->bdev, 10, 1024);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	b_count_init = atomic_read(&bh->b_count);

	/* Grab on non-JBD buffer returns NULL without altering b_count. */
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));
	KUNIT_EXPECT_NULL(test, jbd2_journal_grab_journal_head(bh));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), b_count_init);

	/* First add attaches journal_head, sets BH_JBD, elevates b_count by 1. */
	jh = jbd2_journal_add_journal_head(bh);
	KUNIT_EXPECT_NOT_NULL(test, jh);
	if (jh) {
		KUNIT_EXPECT_TRUE(test, buffer_jbd(bh));
		KUNIT_EXPECT_PTR_EQ(test, bh->b_private, jh);
		KUNIT_EXPECT_PTR_EQ(test, jh->b_bh, bh);
		KUNIT_EXPECT_EQ(test, jh->b_jcount, 1);
		KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count),
				b_count_init + 1);

		/* Second add reuses same jh, increments b_jcount, keeps b_count. */
		jh2 = jbd2_journal_add_journal_head(bh);
		KUNIT_EXPECT_PTR_EQ(test, jh2, jh);
		KUNIT_EXPECT_EQ(test, jh->b_jcount, 2);
		KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count),
				b_count_init + 1);

		/* Grab on JBD buffer increments b_jcount. */
		jh3 = jbd2_journal_grab_journal_head(bh);
		KUNIT_EXPECT_PTR_EQ(test, jh3, jh);
		KUNIT_EXPECT_EQ(test, jh->b_jcount, 3);

		/* Putting references down to 0 detaches and frees jh cleanly. */
		jbd2_journal_put_journal_head(jh3);
		KUNIT_EXPECT_EQ(test, jh->b_jcount, 2);
		KUNIT_EXPECT_TRUE(test, buffer_jbd(bh));

		jbd2_journal_put_journal_head(jh2);
		KUNIT_EXPECT_EQ(test, jh->b_jcount, 1);
		KUNIT_EXPECT_TRUE(test, buffer_jbd(bh));

		jbd2_journal_put_journal_head(jh);
		KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));
		KUNIT_EXPECT_NULL(test, bh->b_private);
		KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), b_count_init);
		KUNIT_EXPECT_NULL(test, jbd2_journal_grab_journal_head(bh));
	}

	brelse(bh);
}

static void test_jbd_inode_init_and_release(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *dummy_inode;
	struct jbd2_inode *jinode;
	handle_t *handle;
	int err;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	dummy_inode = kunit_kzalloc(test, sizeof(*dummy_inode), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy_inode);
	dummy_inode->i_ino = 42;

	jinode = jbd2_alloc_inode(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, jinode);
	memset(jinode, 0x5a, sizeof(*jinode));

	jbd2_journal_init_jbd_inode(jinode, dummy_inode);
	KUNIT_EXPECT_NULL(test, jinode->i_transaction);
	KUNIT_EXPECT_NULL(test, jinode->i_next_transaction);
	KUNIT_EXPECT_PTR_EQ(test, jinode->i_vfs_inode, dummy_inode);
	KUNIT_EXPECT_EQ(test, jinode->i_flags, 0UL);
	KUNIT_EXPECT_EQ(test, jinode->i_dirty_start_page, 0UL);
	KUNIT_EXPECT_EQ(test, jinode->i_dirty_end_page, 0UL);
	KUNIT_EXPECT_TRUE(test, list_empty(&jinode->i_list));

	/* NULL journal and unattached release are safe no-ops. */
	jbd2_journal_release_jbd_inode(NULL, jinode);
	jbd2_journal_release_jbd_inode(fx->journal, jinode);
	KUNIT_EXPECT_NULL(test, jinode->i_transaction);

	/* Attach to running transaction and release before commit. */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_EXPECT_FALSE(test, IS_ERR(handle));
	if (!IS_ERR(handle)) {
		err = jbd2_journal_inode_ranged_write(handle, jinode, 0,
						      PAGE_SIZE);
		KUNIT_EXPECT_EQ(test, err, 0);
		KUNIT_EXPECT_PTR_EQ(test, jinode->i_transaction,
				    handle->h_transaction);
		KUNIT_EXPECT_FALSE(test, list_empty(&jinode->i_list));

		jbd2_journal_release_jbd_inode(fx->journal, jinode);
		KUNIT_EXPECT_NULL(test, jinode->i_transaction);
		KUNIT_EXPECT_TRUE(test,
				  list_empty(&handle->h_transaction->t_inode_list));

		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	}
	jbd2_free_inode(jinode);
}

static void test_shrinker_count_and_scan_objects(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct shrink_control sc = { .gfp_mask = GFP_KERNEL };
	struct shrinker *sh;
	unsigned long ret;
	int i;

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	sh = fx->journal->j_shrinker;
	KUNIT_ASSERT_NOT_NULL(test, sh);

	/* Empty checkpoint list: count == 0, scan returns SHRINK_STOP. */
	sc.nr_to_scan = 16;
	sc.nr_scanned = 0;
	KUNIT_EXPECT_EQ(test, sh->count_objects(sh, &sc), 0UL);
	KUNIT_EXPECT_EQ(test, sh->scan_objects(sh, &sc), SHRINK_STOP);
	KUNIT_EXPECT_EQ(test, sc.nr_scanned, 0UL);

	/* Commit 3 dirty buffers (all busy on checkpoint list). */
	for (i = 0; i < 3; i++)
		KUNIT_ASSERT_EQ(test,
				jbd2_test_journal_block(fx, 10 + i,
							(u8)(0x50 + i)),
				0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));

	/* Fold all CPUs' deltas into fbc->count so count_objects is exact on SMP. */
	percpu_counter_set(&fx->journal->j_checkpoint_jh_count,
			   percpu_counter_sum(&fx->journal->j_checkpoint_jh_count));
	KUNIT_EXPECT_EQ(test, sh->count_objects(sh, &sc), 3UL);

	/* Non-empty list with all buffers busy returns 0, NOT SHRINK_STOP. */
	cond_resched();
	sc.nr_to_scan = 16;
	sc.nr_scanned = 0;
	ret = sh->scan_objects(sh, &sc);
	KUNIT_EXPECT_EQ(test, ret, 0UL);
	KUNIT_EXPECT_NE(test, ret, SHRINK_STOP);
	KUNIT_EXPECT_EQ(test, sc.nr_scanned, 3UL);

	/* After writeback cleans buffers, scan reclaims all 3 and stops next. */
	sync_blockdev(fx->fs_disk->bdev);
	cond_resched();
	sc.nr_to_scan = 16;
	sc.nr_scanned = 0;
	KUNIT_EXPECT_EQ(test, sh->scan_objects(sh, &sc), 3UL);
	KUNIT_EXPECT_EQ(test, sc.nr_scanned, 3UL);

	percpu_counter_set(&fx->journal->j_checkpoint_jh_count,
			   percpu_counter_sum(&fx->journal->j_checkpoint_jh_count));
	KUNIT_EXPECT_EQ(test, sh->count_objects(sh, &sc), 0UL);

	sc.nr_to_scan = 16;
	sc.nr_scanned = 0;
	KUNIT_EXPECT_EQ(test, sh->scan_objects(sh, &sc), SHRINK_STOP);
	KUNIT_EXPECT_EQ(test, sc.nr_scanned, 0UL);
}

static void test_procfs_info_stats_branches(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	char *buf;
	ssize_t n;
	tid_t tid;

	if (!IS_ENABLED(CONFIG_PROC_FS))
		kunit_skip(test, "CONFIG_PROC_FS is disabled");

	fx = jbd2_test_fx_create(test, 1024, false, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	/* 1. ts_tid == 0: header line only, no averages block. */
	n = jbd2_test_read_proc_info(test, fx->journal->j_devname, buf, 1024);
	KUNIT_EXPECT_GT(test, n, (ssize_t)0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "0 transactions (0 requested)"));
	KUNIT_EXPECT_NULL(test, strstr(buf, "average:"));

	/*
	 * 2. ts_tid > 0 with ts_requested == 0 (no divide-by-zero): drive a
	 * timer-style commit without setting t_requested.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x11), 0);
	write_lock(&fx->journal->j_state_lock);
	tid = fx->journal->j_running_transaction->t_tid;
	fx->journal->j_commit_request = tid;
	write_unlock(&fx->journal->j_state_lock);
	wake_up(&fx->journal->j_wait_commit);
	KUNIT_ASSERT_EQ(test, jbd2_log_wait_commit(fx->journal, tid), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));

	memset(buf, 0, 1024);
	n = jbd2_test_read_proc_info(test, fx->journal->j_devname, buf, 1024);
	KUNIT_EXPECT_GT(test, n, (ssize_t)0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "1 transactions (0 requested)"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "average:"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "0ms request delay"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "1 handles per transaction"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "1 blocks per transaction"));

	/* 3. ts_tid > 0 with ts_requested > 0: explicit requested commit. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x22), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 2));

	memset(buf, 0, 1024);
	n = jbd2_test_read_proc_info(test, fx->journal->j_devname, buf, 1024);
	KUNIT_EXPECT_GT(test, n, (ssize_t)0);
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "2 transactions (1 requested)"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "request delay"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "average transaction commit time"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "logged blocks per transaction"));
}

/* Phase 8: concurrency ([2nd-thread], [pause-gate]) and [anon-sb] tests. */

static const struct address_space_operations j_p8_empty_aops = {
};

static int j_p8_worker_force_commit_fn(void *arg)
{
	return jbd2_journal_force_commit(arg);
}

struct j_p8_nested_ctx {
	journal_t *journal;
	tid_t running_tid;
	tid_t commit_seq_after;
	bool running_still_alive;
};

static int j_p8_worker_force_commit_nested_fn(void *arg)
{
	struct j_p8_nested_ctx *ctx = arg;
	journal_t *j = ctx->journal;
	handle_t *h;
	int ret;

	h = jbd2_journal_start(j, 1);
	if (IS_ERR(h))
		return PTR_ERR(h);

	ctx->running_tid = h->h_transaction->t_tid;

	/*
	 * With current->journal_info active, force_commit_nested() skips
	 * j_running_transaction (avoiding deadlock) and waits for the
	 * already-committing transaction instead.
	 */
	ret = jbd2_journal_force_commit_nested(j);

	read_lock(&j->j_state_lock);
	ctx->commit_seq_after = j->j_commit_sequence;
	ctx->running_still_alive = j->j_running_transaction &&
				   j->j_running_transaction->t_tid ==
				   ctx->running_tid;
	read_unlock(&j->j_state_lock);

	jbd2_journal_stop(h);
	return ret;
}

struct j_p8_fc_begin_ctx {
	journal_t *journal;
	tid_t tid;
};

static int j_p8_worker_fc_begin_fn(void *arg)
{
	struct j_p8_fc_begin_ctx *ctx = arg;

	return jbd2_fc_begin_commit(ctx->journal, ctx->tid);
}

static void test_init_inode_errors_and_devname_iput(struct kunit *test)
{
	struct jbd2_test_disk *disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *nobmap_inode, *hole_inode, *valid_inode;
	journal_t *bad_j;
	char expected_name[64];
	int icount_before, open_err;

	/* Register disk -> anon_sb -> fx so LIFO cleanup destroys journal first. */
	disk = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE,
				     JBD2_TEST_DEFAULT_DISK_BLOCKS,
				     JBD2_TEST_DISK_SLASH_NAME);
	asb = jbd2_test_anon_sb_create(test, disk);
	asb->bmap_cfg.phys_base = 64;

	/* 1. a_ops->bmap == NULL -> ERR_PTR(-EINVAL). */
	nobmap_inode = jbd2_test_create_journal_inode(test, asb, 1536, false);
	bad_j = jbd2_journal_init_inode(nobmap_inode);
	KUNIT_EXPECT_TRUE(test, IS_ERR(bad_j));
	if (IS_ERR(bad_j))
		KUNIT_EXPECT_EQ(test, PTR_ERR(bad_j), -EINVAL);

	/* 2. bmap() returning block 0 for logical block 0 -> ERR_PTR(-EINVAL). */
	asb->bmap_cfg.hole_lblk = 0;
	hole_inode = jbd2_test_create_journal_inode(test, asb, 1536, true);
	bad_j = jbd2_journal_init_inode(hole_inode);
	KUNIT_EXPECT_TRUE(test, IS_ERR(bad_j));
	if (IS_ERR(bad_j))
		KUNIT_EXPECT_EQ(test, PTR_ERR(bad_j), -EINVAL);
	asb->bmap_cfg.hole_lblk = ~0ULL;

	/* 3. Valid inode: sets j_inode, formats j_devname ('/'->'!'), iput(). */
	valid_inode = jbd2_test_create_journal_inode(test, asb, 1536, true);
	valid_inode->i_ino = 4242;

	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 64, 1536);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.sb_blk = 64;
	p.s_first = 1;
	p.s_maxlen = 1536;
	p.s_head = 1;
	jbd2_test_format(disk, &p);

	icount_before = atomic_read(&valid_inode->i_count);
	open_err = jbd2_test_open_inode(fx, valid_inode);

	KUNIT_ASSERT_EQ(test, open_err, 0);
	KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_inode, valid_inode);
	KUNIT_EXPECT_EQ(test, atomic_read(&valid_inode->i_count),
			icount_before + 1);

	snprintf(expected_name, sizeof(expected_name), "jbd2!kunit%d-4242",
		 disk->ida_id);
	KUNIT_EXPECT_STREQ(test, fx->journal->j_devname, expected_name);
	KUNIT_EXPECT_NULL(test, strchr(fx->journal->j_devname, '/'));

	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_close(fx), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&valid_inode->i_count),
			icount_before);
}

static void test_bmap_inode_journal_extents_and_errors(struct kunit *test)
{
	struct jbd2_test_disk *disk, *disk2;
	struct jbd2_test_anon_sb *asb, *asb2;
	struct jbd2_test_fx *fx, *fx_err;
	struct jbd2_test_sb_params p;
	struct inode *j_inode, *err_inode;
	const struct address_space_operations *saved_aops;
	unsigned long long phys = 0;

	disk = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE, 2560, 0);
	asb = jbd2_test_anon_sb_create(test, disk);
	asb->bmap_cfg.phys_base = 64;
	asb->bmap_cfg.split_extents = true;
	asb->bmap_cfg.split_at = 512;
	asb->bmap_cfg.second_phys_base = 1200;
	asb->bmap_cfg.hole_lblk = 10;

	j_inode = jbd2_test_create_journal_inode(test, asb, 1280, true);
	fx = jbd2_test_fx_create_with_disks(test, disk, disk, 64, 1280);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.sb_blk = 64;
	p.s_first = 1;
	p.s_maxlen = 1280;
	p.s_head = 1;
	jbd2_test_format(disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open_inode(fx, j_inode), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* First extent: linear mapping from phys_base (64). */
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 0, &phys), 0);
	KUNIT_EXPECT_EQ(test, phys, 64ULL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 5, &phys), 0);
	KUNIT_EXPECT_EQ(test, phys, 69ULL);

	/* Second discontiguous extent starting at logical block 512 -> 1200. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 512, &phys), 0);
	KUNIT_EXPECT_EQ(test, phys, 1200ULL);
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 520, &phys), 0);
	KUNIT_EXPECT_EQ(test, phys, 1208ULL);

	/* Hole (bmap returns 0) aborts journal (-EFSCORRUPTED) and returns -EIO. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx->journal, 10, &phys), -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);

	/* bmap() returning negative error aborts journal (-EINVAL) and returns -EIO. */
	disk2 = jbd2_test_disk_create(test, JBD2_TEST_DEFAULT_BLKSIZE, 2048, 0);
	asb2 = jbd2_test_anon_sb_create(test, disk2);
	asb2->bmap_cfg.phys_base = 64;
	err_inode = jbd2_test_create_journal_inode(test, asb2, 1280, true);
	fx_err = jbd2_test_fx_create_with_disks(test, disk2, disk2, 64, 1280);
	fx_err->anon_sb = asb2;
	jbd2_test_format(disk2, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open_inode(fx_err, err_inode), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx_err), 0);

	saved_aops = err_inode->i_mapping->a_ops;
	err_inode->i_mapping->a_ops = &j_p8_empty_aops;
	KUNIT_EXPECT_EQ(test, jbd2_journal_bmap(fx_err->journal, 5, &phys),
			-EIO);
	err_inode->i_mapping->a_ops = saved_aops;

	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx_err->journal));
	KUNIT_EXPECT_EQ(test, fx_err->journal->j_errno, -EINVAL);
}

static void test_start_commit_committing_only(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	tid_t expected_tid = 0, got_tid = 0;
	bool running_null = false, committing_present = false;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x31), 0);
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_running_transaction)
		expected_tid = fx->journal->j_running_transaction->t_tid;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_NE(test, expected_tid, 0U);

	/* Pause commit in T_COMMIT_JFLUSH on the synchronous commit record. */
	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);
	w = jbd2_test_worker_start(test, fx, j_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	read_lock(&fx->journal->j_state_lock);
	running_null = (fx->journal->j_running_transaction == NULL);
	committing_present = (fx->journal->j_committing_transaction != NULL);
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_TRUE(test, running_null);
	KUNIT_EXPECT_TRUE(test, committing_present);

	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, &got_tid),
			1);
	KUNIT_EXPECT_EQ(test, got_tid, expected_tid);
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, NULL), 1);

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);
}

static void test_force_commit_nested_active_handle_waits_committing(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w_nested;
	struct j_p8_nested_ctx *ctx;
	handle_t *h;
	tid_t tid1 = 0;
	int ret;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	ctx = jbd2_test_fx_zalloc(fx, sizeof(*ctx));
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/*
	 * Subcase 1: active handle with only a running txn and no committing
	 * txn returns 0 immediately without deadlocking on our own handle.
	 */
	h = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	ret = jbd2_journal_force_commit_nested(fx->journal);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	/*
	 * Subcase 2: trigger T1 asynchronously via jbd2_journal_start_commit()
	 * and pause T1 in T_COMMIT_JFLUSH so nobody else sleeps on
	 * j_wait_done_commit. A worker holding an open handle on T2 calling
	 * jbd2_journal_force_commit_nested() must skip T2 and be the sole
	 * waiter sleeping on j_wait_done_commit until T1 finishes.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 12, 0x45), 0);

	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);
	KUNIT_EXPECT_EQ(test, jbd2_journal_start_commit(fx->journal, &tid1), 1);
	KUNIT_EXPECT_NE(test, tid1, 0U);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	ctx->journal = fx->journal;
	w_nested = jbd2_test_worker_start(test, fx,
					  j_p8_worker_force_commit_nested_fn,
					  ctx);

	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_worker_wait_wq(w_nested,
						   &fx->journal->j_wait_done_commit,
						   2 * HZ));
	KUNIT_EXPECT_FALSE(test, completion_done(&w_nested->done));

	jbd2_test_gate_release(fx->j_disk);

	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w_nested, 2 * HZ));
	KUNIT_EXPECT_EQ(test, jbd2_log_wait_commit(fx->journal, tid1), 0);
	KUNIT_EXPECT_EQ(test, w_nested->ret, 1);
	KUNIT_EXPECT_EQ(test, ctx->running_tid, tid1 + 1);
	KUNIT_EXPECT_TRUE(test, tid_geq(ctx->commit_seq_after, tid1));
	KUNIT_EXPECT_TRUE(test, ctx->running_still_alive);
}

static void test_trans_will_send_data_barrier_external_committing(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	tid_t tid = 0;
	unsigned long desc_blk;
	int state = -1;

	/* Separate j_disk != fs_disk (external journal) with JBD2_BARRIER. */
	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/*
	 * Case A: committing external txn with t_need_data_flush == 0 returns 0
	 * even before T_COMMIT_DFLUSH.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 8, 0x11), 0);
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_running_transaction)
		tid = fx->journal->j_running_transaction->t_tid;
	desc_blk = fx->journal->j_head;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_NE(test, tid, 0U);

	/* Match first descriptor block at j_head (T_COMMIT state). */
	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, true, desc_blk, 0);
	w = jbd2_test_worker_start(test, fx, j_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_committing_transaction)
		state = fx->journal->j_committing_transaction->t_state;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test, state, T_COMMIT);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, tid), 0);

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/*
	 * Case B: committing external txn with t_need_data_flush == 1 returns 1
	 * in T_COMMIT (< T_COMMIT_DFLUSH) and 0 once in T_COMMIT_DFLUSH.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 9, 0x22), 0);
	tid = 0;
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_running_transaction)
		tid = fx->journal->j_running_transaction->t_tid;
	desc_blk = fx->journal->j_head;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_NE(test, tid, 0U);

	/* Query while running sets t_need_data_flush = 1 and returns 1. */
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, tid), 1);

	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, true, desc_blk, 0);
	w = jbd2_test_worker_start(test, fx, j_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	state = -1;
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_committing_transaction)
		state = fx->journal->j_committing_transaction->t_state;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test, state, T_COMMIT);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, tid), 1);

	/*
	 * Arm gate on the distinct fs_disk FLUSH (T_COMMIT_DFLUSH) before
	 * releasing j_disk so commit stops cleanly at the DFLUSH boundary.
	 */
	jbd2_test_gate_arm(fx->fs_disk, JBD2_IO_FLUSH, false, 0, 0);
	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->fs_disk, 2 * HZ));

	state = -1;
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_committing_transaction)
		state = fx->journal->j_committing_transaction->t_state;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test, state, T_COMMIT_DFLUSH);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, tid), 0);

	jbd2_test_gate_release(fx->fs_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);
}

static void test_trans_will_send_data_barrier_internal_committing(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w;
	tid_t tid = 0;
	unsigned long desc_blk;
	int state = -1;

	/* Single disk (internal journal: j_fs_dev == j_dev) with JBD2_BARRIER. */
	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/*
	 * Case A: committing internal txn in T_COMMIT (< T_COMMIT_JFLUSH)
	 * returns 1 even when t_need_data_flush is 0.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x33), 0);
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_running_transaction)
		tid = fx->journal->j_running_transaction->t_tid;
	desc_blk = fx->journal->j_head;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_NE(test, tid, 0U);

	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, true, desc_blk, 0);
	w = jbd2_test_worker_start(test, fx, j_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_committing_transaction)
		state = fx->journal->j_committing_transaction->t_state;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test, state, T_COMMIT);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, tid), 1);

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/*
	 * Case B: committing internal txn in T_COMMIT_JFLUSH (sync commit
	 * record carrying REQ_PREFLUSH | REQ_FUA) returns 0.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x44), 0);
	tid = 0;
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_running_transaction)
		tid = fx->journal->j_running_transaction->t_tid;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_NE(test, tid, 0U);

	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);
	w = jbd2_test_worker_start(test, fx, j_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	state = -1;
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_committing_transaction)
		state = fx->journal->j_committing_transaction->t_state;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_EQ(test, state, T_COMMIT_JFLUSH);
	KUNIT_EXPECT_EQ(test,
			jbd2_trans_will_send_data_barrier(fx->journal, tid), 0);

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);
}

static void test_fc_begin_commit_waits_ongoing_fast_and_full(
		struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_worker *w_fc, *w_full;
	struct j_p8_fc_begin_ctx *fc_ctx1, *fc_ctx2;
	tid_t future_tid, running_tid = 0;
	unsigned long jflags;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	fc_ctx1 = jbd2_test_fx_zalloc(fx, sizeof(*fc_ctx1));
	fc_ctx2 = jbd2_test_fx_zalloc(fx, sizeof(*fc_ctx2));
	KUNIT_ASSERT_NOT_NULL(test, fc_ctx1);
	KUNIT_ASSERT_NOT_NULL(test, fc_ctx2);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_num_fc_blks = 16;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_features(fx->journal, 0, 0,
						  JBD2_FEATURE_INCOMPAT_FAST_COMMIT),
			1);

	/* Perform one full commit so ts_tid > 0 and JBD2_FLUSHED is clear. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x11), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_TRUE(test, wait_for_stats_tid(fx->journal, 1));

	/*
	 * Subcase 1: worker blocks on j_fc_wait while JBD2_FAST_COMMIT_ONGOING
	 * is set and wakes with -EALREADY once jbd2_fc_end_commit() clears it.
	 */
	future_tid = READ_ONCE(fx->journal->j_commit_sequence) + 1;
	KUNIT_ASSERT_EQ(test, jbd2_fc_begin_commit(fx->journal, future_tid), 0);
	KUNIT_EXPECT_NE(test,
			fx->journal->j_flags & JBD2_FAST_COMMIT_ONGOING, 0UL);

	fc_ctx1->journal = fx->journal;
	fc_ctx1->tid = future_tid;
	w_fc = jbd2_test_worker_start(test, fx, j_p8_worker_fc_begin_fn,
				      fc_ctx1);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_worker_wait_wq(w_fc,
						   &fx->journal->j_fc_wait,
						   2 * HZ));
	KUNIT_EXPECT_FALSE(test, completion_done(&w_fc->done));

	KUNIT_EXPECT_EQ(test, jbd2_fc_end_commit(fx->journal), 0);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w_fc, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w_fc->ret, -EALREADY);

	/*
	 * Subcase 2: worker blocks on j_fc_wait while JBD2_FULL_COMMIT_ONGOING
	 * is set (paused at T_COMMIT_JFLUSH before j_commit_sequence advances)
	 * and wakes with -EALREADY once the full commit completes.
	 */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x22), 0);
	read_lock(&fx->journal->j_state_lock);
	if (fx->journal->j_running_transaction)
		running_tid = fx->journal->j_running_transaction->t_tid;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_NE(test, running_tid, 0U);

	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, false, 0,
			   REQ_PREFLUSH | REQ_FUA);
	w_full = jbd2_test_worker_start(test, fx, j_p8_worker_force_commit_fn,
					fx->journal);
	KUNIT_EXPECT_TRUE(test, jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ));

	read_lock(&fx->journal->j_state_lock);
	jflags = fx->journal->j_flags;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_NE(test, jflags & JBD2_FULL_COMMIT_ONGOING, 0UL);

	fc_ctx2->journal = fx->journal;
	fc_ctx2->tid = running_tid;
	w_fc = jbd2_test_worker_start(test, fx, j_p8_worker_fc_begin_fn,
				      fc_ctx2);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_worker_wait_wq(w_fc,
						   &fx->journal->j_fc_wait,
						   2 * HZ));
	KUNIT_EXPECT_FALSE(test, completion_done(&w_fc->done));

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w_full, 2 * HZ));
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w_fc, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w_full->ret, 0);
	KUNIT_EXPECT_EQ(test, w_fc->ret, -EALREADY);
}

static struct kunit_case jbd2_journal_test_cases[] = {
	KUNIT_CASE_PARAM(test_smoke_load_commit_destroy,
			 jbd2_blksize_gen_params),
	KUNIT_CASE(test_smoke_crash_snapshot_and_recover),
	KUNIT_CASE(test_smoke_write_fault_aborts_commit),
	KUNIT_CASE(test_smoke_sparse_64bit_block),
	KUNIT_CASE(test_smoke_discard_and_zeroout),
	KUNIT_CASE(test_smoke_image_builder_recovery),
	KUNIT_CASE(test_smoke_inode_journal_lifecycle),
	KUNIT_CASE(test_smoke_anon_sb_folio_invalidate),
	KUNIT_CASE(test_smoke_worker_blocked_and_released),
	KUNIT_CASE(test_smoke_procfs_info_read),
	KUNIT_CASE(test_smoke_pause_gates_bio_and_callback),
	KUNIT_CASE(test_fc_enable_after_cycle_record_clean),
	KUNIT_CASE(test_fc_enable_after_cycle_record_post_recovery),
	KUNIT_CASE(test_fc_enable_after_cycle_record_sb_err),
	/* Phase 1: inline helpers, SB validation, geometry, limits, features. */
	KUNIT_CASE_PARAM(test_tid_ordering_and_wrap, jbd2_tid_gen_params),
	KUNIT_CASE(test_time_diff_forward),
	KUNIT_CASE(test_time_diff_wrap),
	KUNIT_CASE(test_num_fc_blks_helper),
	KUNIT_CASE(test_log_space_left_helper),
	KUNIT_CASE(test_handle_buffer_credits_helper),
	KUNIT_CASE(test_has_feature_predicates_v1_vs_v2),
	KUNIT_CASE(test_blocks_per_folio),
	KUNIT_CASE(test_sb_reject_bad_magic),
	KUNIT_CASE(test_sb_reject_blocksize_mismatch),
	KUNIT_CASE(test_sb_reject_bad_blocktype),
	KUNIT_CASE(test_sb_maxlen_boundaries),
	KUNIT_CASE(test_sb_reject_bad_s_first),
	KUNIT_CASE(test_sb_reject_s_first_ge_s_maxlen),
	KUNIT_CASE(test_sb_v1_accepts_unknown_features),
	KUNIT_CASE(test_sb_v2_feature_masks),
	KUNIT_CASE(test_sb_min_length_and_fc_boundaries),
	KUNIT_CASE(test_sb_reject_fc_ignores_s_first),
	KUNIT_CASE(test_sb_reject_mutually_exclusive_csums),
	KUNIT_CASE(test_sb_reject_bad_csum_type),
	KUNIT_CASE(test_sb_reject_bad_checksum),
	KUNIT_CASE(test_sb_read_io_error),
	KUNIT_CASE(test_init_dev_geometry_fields),
	KUNIT_CASE(test_load_clean_and_dirty_reset),
	KUNIT_CASE(test_load_rejects_short_reset_range),
	KUNIT_CASE(test_destroy_after_short_reset_with_fs_err),
	KUNIT_CASE(test_load_cycle_record_head),
	KUNIT_CASE(test_load_failed_commit_returns_efscorrupted),
	KUNIT_CASE(test_load_failed_commit_tid_zero),
	KUNIT_CASE(test_fc_enable_after_load_bounds),
	KUNIT_CASE(test_fc_enable_after_load_ignores_s_first),
	KUNIT_CASE_PARAM(test_journal_tag_bytes_all_formats,
			 jbd2_tag_bytes_gen_params),
	KUNIT_CASE(test_transaction_limits_literals),
	KUNIT_CASE(test_max_txn_bufs_ignores_s_first),
	KUNIT_CASE(test_feature_check_used_and_available),
	KUNIT_CASE(test_feature_set_and_clear),
	KUNIT_CASE(test_feature_set_csum_v3_on_v2_clears_v2),
	KUNIT_CASE(test_feature_clear_and_reenable_fc),
	/*
	 * Phase 7: log alloc, tail, commit requests, abort, flush/erase/wipe,
	 * fast-commit APIs, metadata shadowing, shrinker, and procfs.
	 */
	KUNIT_CASE(test_next_log_block_advance_wrap_and_full_lap),
	KUNIT_CASE(test_journal_bmap_identity_and_custom_cb),
	KUNIT_CASE(test_get_descriptor_buffer_and_bmap_failure),
	KUNIT_CASE(test_descriptor_block_csum_set),
	KUNIT_CASE(test_get_log_tail_priority_and_wrap),
	KUNIT_CASE(test_update_log_tail_forward_wrap_nomove_and_err),
	KUNIT_CASE(test_mark_journal_empty_fields_and_fc_preservation),
	KUNIT_CASE(test_mark_empty_flush_sb_write_error),
	KUNIT_CASE(test_log_start_commit_paths_and_wrap),
	KUNIT_CASE(test_journal_start_commit_running_idle_and_null_ptid),
	KUNIT_CASE(test_force_commit_and_nested),
	KUNIT_CASE(test_log_wait_commit_committed_and_aborted),
	KUNIT_CASE(test_complete_transaction_and_committed_wrap),
	KUNIT_CASE(test_trans_will_send_data_barrier_non_committing),
	KUNIT_CASE(test_abort_precedence_and_sb_errno),
	KUNIT_CASE(test_errno_ack_clear_and_reopen_persistence),
	KUNIT_CASE(test_write_superblock_paths),
	KUNIT_CASE(test_flush_basic_and_aborted),
	KUNIT_CASE(test_erase_flag_validation_and_nodiscard),
	KUNIT_CASE(test_erase_contiguous_and_discontiguous_extents),
	KUNIT_CASE(test_erase_error_propagation),
	KUNIT_CASE(test_erase_skips_after_sb_write_error),
	KUNIT_CASE(test_wipe_clean_and_dirty_modes),
	KUNIT_CASE(test_wipe_nowrite_then_load_no_sb_write),
	KUNIT_CASE(test_wipe_then_load_preserves_next_tid),
	KUNIT_CASE(test_wipe_corrupt_commit_then_load_succeeds),
	KUNIT_CASE(test_destroy_normal_aborted_and_checkpoint_err),
	KUNIT_CASE(test_destroy_sb_write_error_mark_empty),
	KUNIT_CASE(test_fc_begin_commit_states),
	KUNIT_CASE(test_fc_end_commit_and_fallback),
	KUNIT_CASE(test_fc_end_commit_fallback_no_running_txn),
	KUNIT_CASE(test_fc_get_buf_allocation_full_and_bmap_err),
	KUNIT_CASE(test_fc_wait_and_release_bufs_and_older_err),
	KUNIT_CASE(test_write_metadata_buffer_direct_folio_reuse),
	KUNIT_CASE(test_write_metadata_buffer_escape_copy_and_trigger),
	KUNIT_CASE(test_write_metadata_buffer_reuses_frozen_data),
	KUNIT_CASE(test_journal_head_add_grab_put_lifecycle),
	KUNIT_CASE(test_jbd_inode_init_and_release),
	KUNIT_CASE(test_shrinker_count_and_scan_objects),
	KUNIT_CASE(test_procfs_info_stats_branches),
	/* Phase 8: concurrency and anon-sb tests. */
	KUNIT_CASE(test_init_inode_errors_and_devname_iput),
	KUNIT_CASE(test_bmap_inode_journal_extents_and_errors),
	KUNIT_CASE(test_start_commit_committing_only),
	KUNIT_CASE(test_force_commit_nested_active_handle_waits_committing),
	KUNIT_CASE(test_trans_will_send_data_barrier_external_committing),
	KUNIT_CASE(test_trans_will_send_data_barrier_internal_committing),
	KUNIT_CASE(test_fc_begin_commit_waits_ongoing_fast_and_full),
	{}
};

static struct kunit_suite jbd2_journal_test_suite = {
	.name = "jbd2_journal_test",
	.test_cases = jbd2_journal_test_cases,
};

kunit_test_suites(&jbd2_journal_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/journal.c");
MODULE_LICENSE("GPL");
