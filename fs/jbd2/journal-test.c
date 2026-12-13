// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/journal.c and include/linux/jbd2.h.
 */

#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/jbd2.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/string.h>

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
	{}
};

static struct kunit_suite jbd2_journal_test_suite = {
	.name = "jbd2_journal_test",
	.test_cases = jbd2_journal_test_cases,
};

kunit_test_suites(&jbd2_journal_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/journal.c");
MODULE_LICENSE("GPL");
