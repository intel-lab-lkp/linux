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
	{}
};

static struct kunit_suite jbd2_journal_test_suite = {
	.name = "jbd2_journal_test",
	.test_cases = jbd2_journal_test_cases,
};

kunit_test_suites(&jbd2_journal_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/journal.c");
MODULE_LICENSE("GPL");
