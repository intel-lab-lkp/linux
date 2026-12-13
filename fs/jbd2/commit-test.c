// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/commit.c.
 */

#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/container_of.h>
#include <linux/crc32.h>
#include <linux/fs.h>
#include <linux/jbd2.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/percpu_counter.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/wordpart.h>

#include "jbd2-test-lib.h"

/* -------------------------------------------------------------------------
 * Local helpers (DAMP: explicit parameters at every call site)
 */

/*
 * jbd2_journal_commit_transaction() wakes j_wait_done_commit before taking
 * j_history_lock to update j_stats; wait for kjournald2 to publish ts_tid.
 */
static bool wait_for_commit_stats(journal_t *j, unsigned long expected_tid)
{
	unsigned long deadline = jiffies + 2 * HZ;
	unsigned long cur;

	if (!jbd2_test_wait_commit_idle(j, 2 * HZ))
		return false;

	while (time_before(jiffies, deadline)) {
		spin_lock(&j->j_history_lock);
		cur = j->j_stats.ts_tid;
		spin_unlock(&j->j_history_lock);
		if (cur >= expected_tid)
			return true;
		cond_resched();
		schedule_timeout_uninterruptible(1);
	}
	spin_lock(&j->j_history_lock);
	cur = j->j_stats.ts_tid;
	spin_unlock(&j->j_history_lock);
	return cur >= expected_tid;
}

static int journal_dirty_buf(struct jbd2_test_fx *fx, handle_t *handle, u64 blk,
			     const void *data, struct buffer_head **bh_out)
{
	struct buffer_head *bh;
	int err;

	bh = __getblk(fx->fs_disk->bdev, blk, fx->blocksize);
	if (!bh)
		return -ENOMEM;

	err = jbd2_journal_get_write_access(handle, bh);
	if (err) {
		brelse(bh);
		return err;
	}

	memcpy(bh->b_data, data, fx->blocksize);
	set_buffer_uptodate(bh);
	err = jbd2_journal_dirty_metadata(handle, bh);
	if (err) {
		brelse(bh);
		return err;
	}

	if (bh_out)
		*bh_out = bh;
	else
		brelse(bh);
	return 0;
}

static int commit_n_blocks(struct jbd2_test_fx *fx, u64 start_blk,
			   unsigned int count, u8 fill_base)
{
	handle_t *handle;
	unsigned int i;
	int err = 0, stop_err;

	handle = jbd2_journal_start(fx->journal, count);
	if (IS_ERR(handle))
		return PTR_ERR(handle);

	for (i = 0; i < count; i++) {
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
		memset(bh->b_data, (u8)(fill_base + (i & 0x3f)), fx->blocksize);
		set_buffer_uptodate(bh);
		err = jbd2_journal_dirty_metadata(handle, bh);
		brelse(bh);
		if (err)
			break;
	}

	stop_err = jbd2_journal_stop(handle);
	if (err)
		return err;
	if (stop_err)
		return stop_err;
	return jbd2_journal_force_commit(fx->journal);
}

static void read_tag_fields(const u8 *tagp, size_t tag_bytes, bool is_64bit,
			    bool is_v3, u64 *blocknr_out, u32 *flags_out,
			    u32 *csum_out)
{
	if (is_v3) {
		journal_block_tag3_t t3;
		u64 blk;

		memcpy(&t3, tagp, sizeof(t3));
		blk = be32_to_cpu(t3.t_blocknr);
		if (is_64bit)
			blk |= (u64)be32_to_cpu(t3.t_blocknr_high) << 32;
		*blocknr_out = blk;
		*flags_out = be32_to_cpu(t3.t_flags);
		*csum_out = be32_to_cpu(t3.t_checksum);
	} else {
		journal_block_tag_t t;
		u64 blk;

		memset(&t, 0, sizeof(t));
		memcpy(&t, tagp, min_t(size_t, sizeof(t), tag_bytes));
		blk = be32_to_cpu(t.t_blocknr);
		if (is_64bit)
			blk |= (u64)be32_to_cpu(t.t_blocknr_high) << 32;
		*blocknr_out = blk;
		*flags_out = be16_to_cpu(t.t_flags);
		*csum_out = be16_to_cpu(t.t_checksum);
	}
}

static bool ev_is_tracked_locked(struct jbd2_test_disk *d,
				 struct task_struct *task)
{
	unsigned int i;

	if (task == d->owner)
		return true;
	if (d->journal_task && d->journal_task == task)
		return true;
	for (i = 0; i < d->nr_tracked_tasks; i++) {
		if (d->tracked_tasks[i] == task)
			return true;
	}
	return false;
}

KUNIT_DEFINE_ACTION_WRAPPER(kvfree_action, kvfree, const void *);

static void collect_tracked_io(struct kunit *test, struct jbd2_test_disk *d,
			       struct jbd2_io_event **out_evs,
			       unsigned int *out_cnt)
{
	struct jbd2_io_event *evs;
	unsigned long flags;
	unsigned int i, n = 0;

	evs = kvcalloc(JBD2_TEST_IO_LOG_CAP, sizeof(*evs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, evs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, kvfree_action, evs),
			0);

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < d->io_log_count; i++) {
		if (ev_is_tracked_locked(d, d->io_log[i].task))
			evs[n++] = d->io_log[i];
	}
	spin_unlock_irqrestore(&d->io_lock, flags);

	*out_evs = evs;
	*out_cnt = n;
}

/* -------------------------------------------------------------------------
 * 1. On-disk layout & checksum formats
 */

static void test_commit_single_buffer_layout(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct commit_header *ch;
	journal_header_t *hdr;
	journal_block_tag3_t t3;
	u8 *payload, *desc_blk, *data_blk, *commit_blk;
	handle_t *handle;
	int err, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 11U);

	payload = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	memset(payload, 0x41, 512);
	memset(payload + 512, 0x42, 512);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = journal_dirty_buf(fx, handle, 10, payload, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 11U);

	/* Block 65: descriptor block. */
	desc_blk = jbd2_test_block(fx->j_disk, 65);
	hdr = (journal_header_t *)desc_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_magic), JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 11U);

	memcpy(&t3, desc_blk + 12, sizeof(t3));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t3.t_blocknr), 10U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t3.t_blocknr_high), 0U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t3.t_flags), (u32)JBD2_FLAG_LAST_TAG);
	KUNIT_EXPECT_EQ(test, memcmp(desc_blk + 28, p.uuid, 16), 0);

	/* Block 66: data block. */
	data_blk = jbd2_test_block(fx->j_disk, 66);
	KUNIT_EXPECT_EQ(test, memcmp(data_blk, payload, 1024), 0);

	/* Block 67: commit block. */
	commit_blk = jbd2_test_block(fx->j_disk, 67);
	ch = (struct commit_header *)commit_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_magic), JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_sequence), 11U);
	KUNIT_EXPECT_LT(test, be32_to_cpu(ch->h_commit_nsec),
			(u32)NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_chksum[0]),
			be32_to_cpu(jbd2_test_commit_csum(p.uuid, commit_blk,
							  1024)));
}

static void test_commit_multi_buffer_tags(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_header_t *hdr;
	journal_block_tag3_t t0, t1, t2;
	u8 *buf, *desc_blk;
	handle_t *handle;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 20;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	handle = jbd2_journal_start(fx->journal, 3);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));

	memset(buf, 0x11, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err) {
		memset(buf, 0x22, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, NULL);
	}
	if (!err) {
		memset(buf, 0x33, 1024);
		err = journal_dirty_buf(fx, handle, 12, buf, NULL);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* 1 desc (65) + 3 data (66..68) + 1 commit (69) -> j_head == 70. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 70UL);

	desc_blk = jbd2_test_block(fx->j_disk, 65);
	hdr = (journal_header_t *)desc_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 21U);

	/* Tag 0 at offset 12, followed by 16-byte UUID at offset 28. */
	memcpy(&t0, desc_blk + 12, sizeof(t0));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t0.t_blocknr), 10U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t0.t_flags), 0U);
	KUNIT_EXPECT_EQ(test, memcmp(desc_blk + 28, p.uuid, 16), 0);

	/* Tag 1 at offset 44: SAME_UUID set, LAST_TAG clear. */
	memcpy(&t1, desc_blk + 44, sizeof(t1));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t1.t_blocknr), 11U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t1.t_flags),
			(u32)JBD2_FLAG_SAME_UUID);

	/* Tag 2 at offset 60: SAME_UUID | LAST_TAG. */
	memcpy(&t2, desc_blk + 60, sizeof(t2));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t2.t_blocknr), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t2.t_flags),
			(u32)(JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG));

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 66)[0], (u8)0x11);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 67)[0], (u8)0x22);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 68)[0], (u8)0x33);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 69);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 21U);
}

struct magic_frozen_trigger {
	struct jbd2_buffer_trigger_type trig;
	unsigned int calls;
};

static void magic_frozen_cb(struct jbd2_buffer_trigger_type *type,
			    struct buffer_head *bh, void *mapped_data,
			    size_t size)
{
	struct magic_frozen_trigger *mt =
		container_of(type, struct magic_frozen_trigger, trig);

	mt->calls++;
	*((__be32 *)mapped_data) = cpu_to_be32(JBD2_MAGIC_NUMBER);
}

static void test_commit_escaped_magic_block(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct magic_frozen_trigger *mt;
	struct buffer_head *bh_direct = NULL, *bh_trig = NULL;
	journal_block_tag3_t t0, t1;
	u8 *buf, *desc_blk, *log_direct, *log_trig;
	handle_t *handle;
	int err = 0, stop_err;

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	mt = kunit_kzalloc(test, sizeof(*mt), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, mt);
	mt->trig.t_frozen = magic_frozen_cb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));

	/* Buffer A: starts directly with JBD2_MAGIC_NUMBER. */
	memset(buf, 0x55, 1024);
	*((__be32 *)buf) = cpu_to_be32(JBD2_MAGIC_NUMBER);
	err = journal_dirty_buf(fx, handle, 10, buf, &bh_direct);

	/* Buffer B: non-magic initially; t_frozen mutates offset 0 to magic. */
	if (!err) {
		memset(buf, 0x66, 1024);
		*((__be32 *)buf) = cpu_to_be32(0x12345678U);
		err = journal_dirty_buf(fx, handle, 11, buf, &bh_trig);
		if (!err)
			jbd2_journal_set_triggers(bh_trig, &mt->trig);
	}

	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	if (!err && !stop_err)
		err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_EQ(test, err, 0);

	if (!err && bh_direct && bh_trig) {
		desc_blk = jbd2_test_block(fx->j_disk, 65);
		memcpy(&t0, desc_blk + 12, sizeof(t0));
		memcpy(&t1, desc_blk + 44, sizeof(t1));

		KUNIT_EXPECT_EQ(test, be32_to_cpu(t0.t_flags),
				(u32)JBD2_FLAG_ESCAPE);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(t1.t_flags),
				(u32)(JBD2_FLAG_ESCAPE | JBD2_FLAG_SAME_UUID |
				      JBD2_FLAG_LAST_TAG));
		KUNIT_EXPECT_EQ(test, mt->calls, 1U);

		/* Log copies have first 4 bytes zeroed; tail payload intact. */
		log_direct = jbd2_test_block(fx->j_disk, 66);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(*((__be32 *)log_direct)), 0U);
		KUNIT_EXPECT_EQ(test, log_direct[4], (u8)0x55);
		KUNIT_EXPECT_EQ(test, log_direct[1023], (u8)0x55);

		log_trig = jbd2_test_block(fx->j_disk, 67);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(*((__be32 *)log_trig)), 0U);
		KUNIT_EXPECT_EQ(test, log_trig[4], (u8)0x66);
		KUNIT_EXPECT_EQ(test, log_trig[1023], (u8)0x66);

		/* Original bh->b_data must retain magic untouched. */
		KUNIT_EXPECT_EQ(test,
				be32_to_cpu(*((__be32 *)bh_direct->b_data)),
				JBD2_MAGIC_NUMBER);
		KUNIT_EXPECT_EQ(test,
				be32_to_cpu(*((__be32 *)bh_trig->b_data)),
				JBD2_MAGIC_NUMBER);
	}

	if (bh_trig) {
		if (buffer_jbd(bh_trig))
			jbd2_journal_set_triggers(bh_trig, NULL);
		brelse(bh_trig);
	}
	if (bh_direct)
		brelse(bh_direct);
}

struct desc_cap_case {
	const char *name;
	u32 incompat;
	size_t tag_bytes;
	bool is_v3;
	unsigned int max_tags_per_desc;
	unsigned long blocks_for_n;
	unsigned long blocks_for_n_plus_1;
};

static const struct desc_cap_case desc_cap_cases[] = {
	{
		.name = "no_csum_1024b_122_tags",
		.incompat = 0,
		.tag_bytes = 8,
		.is_v3 = false,
		.max_tags_per_desc = 122,
		.blocks_for_n = 124,
		.blocks_for_n_plus_1 = 126,
	},
	{
		.name = "csum_v3_1024b_61_tags",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.tag_bytes = 16,
		.is_v3 = true,
		.max_tags_per_desc = 61,
		.blocks_for_n = 63,
		.blocks_for_n_plus_1 = 65,
	},
};

static void desc_cap_case_desc(const struct desc_cap_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_desc_cap, desc_cap_cases, desc_cap_case_desc);

static void test_commit_descriptor_capacity_boundary(struct kunit *test)
{
	const struct desc_cap_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	unsigned long start_head, desc2_blk;
	journal_header_t *hdr;
	u8 *desc1, *desc2;
	u64 tag_blk;
	u32 tag_flags, tag_csum;
	size_t last_tag_off;

	/* Separate disks give 2048 FS blocks and 2047 log blocks. */
	fx = jbd2_test_fx_create(test, 1024, true, 0, 0);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Exactly N tags fit into a single descriptor block. */
	start_head = fx->journal->j_head;
	KUNIT_ASSERT_EQ(test, start_head, 1UL);
	KUNIT_ASSERT_EQ(test,
			commit_n_blocks(fx, 10, c->max_tags_per_desc, 0x20), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head - start_head,
			c->blocks_for_n);

	desc1 = jbd2_test_block(fx->j_disk, start_head);
	hdr = (journal_header_t *)desc1;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);

	last_tag_off = 12 + 16 + (c->max_tags_per_desc - 1) * c->tag_bytes;
	read_tag_fields(desc1 + last_tag_off, c->tag_bytes, false, c->is_v3,
			&tag_blk, &tag_flags, &tag_csum);
	KUNIT_EXPECT_EQ(test, tag_blk, (u64)(10 + c->max_tags_per_desc - 1));
	KUNIT_EXPECT_EQ(test, tag_flags,
			(u32)(JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG));

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk,
						  start_head +
						  c->max_tags_per_desc + 1);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);

	/* N + 1 tags spill into a second descriptor block. */
	start_head = fx->journal->j_head;
	KUNIT_ASSERT_EQ(test,
			commit_n_blocks(fx, 300, c->max_tags_per_desc + 1,
					0x60),
			0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head - start_head,
			c->blocks_for_n_plus_1);

	/* First descriptor ends with LAST_TAG on tag N - 1. */
	desc1 = jbd2_test_block(fx->j_disk, start_head);
	read_tag_fields(desc1 + last_tag_off, c->tag_bytes, false, c->is_v3,
			&tag_blk, &tag_flags, &tag_csum);
	KUNIT_EXPECT_EQ(test, tag_blk, (u64)(300 + c->max_tags_per_desc - 1));
	KUNIT_EXPECT_EQ(test, tag_flags,
			(u32)(JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG));

	/* Second descriptor carries the (N+1)-th tag with LAST_TAG and UUID. */
	desc2_blk = start_head + 1 + c->max_tags_per_desc;
	desc2 = jbd2_test_block(fx->j_disk, desc2_blk);
	hdr = (journal_header_t *)desc2;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	read_tag_fields(desc2 + 12, c->tag_bytes, false, c->is_v3,
			&tag_blk, &tag_flags, &tag_csum);
	KUNIT_EXPECT_EQ(test, tag_blk, (u64)(300 + c->max_tags_per_desc));
	KUNIT_EXPECT_EQ(test, tag_flags, (u32)JBD2_FLAG_LAST_TAG);
	KUNIT_EXPECT_EQ(test, memcmp(desc2 + 12 + c->tag_bytes, p.uuid, 16), 0);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, desc2_blk + 2);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
}

static void test_commit_wbufsize_batch_split(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_header_t *hdr;
	journal_block_tag3_t t;
	u8 *desc1, *desc2;
	int orig_wbufsize;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/*
	 * With j_wbufsize == 4 (1 descriptor + 3 data blocks), 3 blocks fit
	 * in one batch while 4 blocks split across two descriptors.
	 */
	orig_wbufsize = fx->journal->j_wbufsize;
	KUNIT_EXPECT_EQ(test, orig_wbufsize, 128);
	fx->journal->j_wbufsize = 4;

	KUNIT_EXPECT_EQ(test, commit_n_blocks(fx, 10, 3, 0x10), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 70UL);

	desc1 = jbd2_test_block(fx->j_disk, 65);
	memcpy(&t, desc1 + 60, sizeof(t));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t.t_blocknr), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t.t_flags),
			(u32)(JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG));

	KUNIT_EXPECT_EQ(test, commit_n_blocks(fx, 20, 4, 0x40), 0);
	/* 70: desc1, 71..73: 3 data, 74: desc2, 75: 1 data, 76: commit -> 77 */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 77UL);

	desc1 = jbd2_test_block(fx->j_disk, 70);
	memcpy(&t, desc1 + 60, sizeof(t));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t.t_blocknr), 22U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t.t_flags),
			(u32)(JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG));

	desc2 = jbd2_test_block(fx->j_disk, 74);
	hdr = (journal_header_t *)desc2;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	memcpy(&t, desc2 + 12, sizeof(t));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t.t_blocknr), 23U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t.t_flags), (u32)JBD2_FLAG_LAST_TAG);
	KUNIT_EXPECT_EQ(test, memcmp(desc2 + 28, p.uuid, 16), 0);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 76);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);

	fx->journal->j_wbufsize = orig_wbufsize;
}

struct sparse_64bit_case {
	const char *name;
	u32 incompat;
	size_t tag_bytes;
	bool is_v3;
};

static const struct sparse_64bit_case sparse_64bit_cases[] = {
	{
		.name = "64bit_no_csum",
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT,
		.tag_bytes = 12,
		.is_v3 = false,
	},
	{
		.name = "64bit_csum_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.tag_bytes = 16,
		.is_v3 = true,
	},
};

static void sparse_64bit_case_desc(const struct sparse_64bit_case *c,
				   char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_sparse_64bit, sparse_64bit_cases,
		  sparse_64bit_case_desc);

static void test_commit_64bit_sparse_tag(struct kunit *test)
{
	const struct sparse_64bit_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	u8 *desc_blk, *data_blk;
	u64 tag_blk;
	u32 tag_flags, tag_csum;

	/* Dense journal disk + sparse 64-bit FS disk on 1 KiB blocks. */
	fx = jbd2_test_fx_create(test, 1024, true, 0, JBD2_TEST_DISK_SPARSE);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_sequence = 30;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test,
			jbd2_test_journal_block(fx, JBD2_TEST_SPARSE_HIGH_BLK,
						0x7d),
			0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	desc_blk = jbd2_test_block(fx->j_disk, 1);
	data_blk = jbd2_test_block(fx->j_disk, 2);

	read_tag_fields(desc_blk + 12, c->tag_bytes, true, c->is_v3,
			&tag_blk, &tag_flags, &tag_csum);
	KUNIT_EXPECT_EQ(test, tag_blk, JBD2_TEST_SPARSE_HIGH_BLK);
	KUNIT_EXPECT_EQ(test, lower_32_bits(tag_blk), 0x0000002aU);
	KUNIT_EXPECT_EQ(test, upper_32_bits(tag_blk), 0x00000001U);
	KUNIT_EXPECT_EQ(test, tag_flags, (u32)JBD2_FLAG_LAST_TAG);
	if (c->is_v3)
		KUNIT_EXPECT_EQ(test, tag_csum,
				jbd2_test_tag_csum(p.uuid, 31, data_blk, 1024));
	KUNIT_EXPECT_EQ(test, data_blk[0], (u8)0x7d);
	KUNIT_EXPECT_EQ(test, data_blk[1023], (u8)0x7d);
}

static void test_commit_revoke_before_metadata_and_revoke_only(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	jbd2_journal_revoke_header_t *rh;
	journal_header_t *hdr;
	struct jbd2_journal_block_tail *tail;
	transaction_t *cp_txn;
	handle_t *handle;
	u8 *buf, *rev_blk;
	tid_t cp_tid = 0;
	bool cp_sole = false;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 0xaa, 1024);

	/* Part 1: revoke + metadata -> revoke block precedes descriptor. */
	handle = jbd2__journal_start(fx->journal, 1, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err)
		err = jbd2_journal_revoke(handle, 20, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* 65: revoke, 66: descriptor, 67: data, 68: commit -> j_head == 69. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 69UL);

	rev_blk = jbd2_test_block(fx->j_disk, 65);
	rh = (jbd2_journal_revoke_header_t *)rev_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_magic),
			JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 2U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), 20U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(*((__be32 *)(rev_blk + 16))), 20U);
	tail = (struct jbd2_journal_block_tail *)(rev_blk + 1024 -
						  sizeof(*tail));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
			be32_to_cpu(jbd2_test_block_tail_csum(p.uuid, rev_blk,
							      1024)));

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 66);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 2U);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, 67)[0], (u8)0xaa);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 68);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 2U);

	/* Part 2: revoke-only transaction writes revoke + commit, no desc. */
	handle = jbd2__journal_start(fx->journal, 0, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = jbd2_journal_revoke(handle, 21, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* 69: revoke, 70: commit -> j_head == 71. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 71UL);

	rev_blk = jbd2_test_block(fx->j_disk, 69);
	rh = (jbd2_journal_revoke_header_t *)rev_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 3U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), 20U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(*((__be32 *)(rev_blk + 16))), 21U);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 70);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 3U);

	/* Revoke-only transaction has no checkpoint buffers and was dropped. */
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_wait_commit_idle(fx->journal, 2 * HZ));
	spin_lock(&fx->journal->j_list_lock);
	cp_txn = fx->journal->j_checkpoint_transactions;
	if (cp_txn) {
		cp_tid = cp_txn->t_tid;
		cp_sole = (cp_txn->t_cpnext == cp_txn);
	}
	spin_unlock(&fx->journal->j_list_lock);

	KUNIT_EXPECT_NOT_NULL(test, cp_txn);
	KUNIT_EXPECT_EQ(test, cp_tid, 2U);
	KUNIT_EXPECT_TRUE(test, cp_sole);
}

static void test_commit_empty_transaction(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_header_t *hdr;
	handle_t *handle;
	transaction_t *cp_txn;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_ASSERT_EQ(test, jbd2_journal_stop(handle), 0);

	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Only a single commit block written at 65; txn dropped at phase 7. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 66UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 2U);
	KUNIT_EXPECT_TRUE(test, wait_for_commit_stats(fx->journal, 1UL));

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 65);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_magic), JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 2U);

	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_wait_commit_idle(fx->journal, 2 * HZ));
	spin_lock(&fx->journal->j_list_lock);
	cp_txn = fx->journal->j_checkpoint_transactions;
	spin_unlock(&fx->journal->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp_txn);
}

struct log_wrap_case {
	const char *name;
	u32 start_head;
	u64 rev_blk;
	u64 desc_blk;
	u64 data0_blk;
	u64 data1_blk;
	u64 commit_blk;
	unsigned long end_head;
};

static const struct log_wrap_case log_wrap_cases[] = {
	{
		.name = "wrap_after_revoke",
		.start_head = 2047,
		.rev_blk = 2047,
		.desc_blk = 65,
		.data0_blk = 66,
		.data1_blk = 67,
		.commit_blk = 68,
		.end_head = 69,
	},
	{
		.name = "wrap_after_descriptor",
		.start_head = 2046,
		.rev_blk = 2046,
		.desc_blk = 2047,
		.data0_blk = 65,
		.data1_blk = 66,
		.commit_blk = 67,
		.end_head = 68,
	},
	{
		.name = "wrap_mid_data",
		.start_head = 2045,
		.rev_blk = 2045,
		.desc_blk = 2046,
		.data0_blk = 2047,
		.data1_blk = 65,
		.commit_blk = 66,
		.end_head = 67,
	},
	{
		.name = "wrap_before_commit",
		.start_head = 2044,
		.rev_blk = 2044,
		.desc_blk = 2045,
		.data0_blk = 2046,
		.data1_blk = 2047,
		.commit_blk = 65,
		.end_head = 66,
	},
	{
		.name = "wrap_after_commit",
		.start_head = 2043,
		.rev_blk = 2043,
		.desc_blk = 2044,
		.data0_blk = 2045,
		.data1_blk = 2046,
		.commit_blk = 2047,
		.end_head = 65,
	},
};

static void log_wrap_case_desc(const struct log_wrap_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_log_wrap, log_wrap_cases, log_wrap_case_desc);

static void test_commit_log_wraparound_boundaries(struct kunit *test)
{
	const struct log_wrap_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_header_t *hdr;
	handle_t *handle;
	u8 *buf, *snap;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 40;
	p.s_head = c->start_head;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, (unsigned long)c->start_head);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	handle = jbd2__journal_start(fx->journal, 2, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	memset(buf, 0xa1, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err) {
		memset(buf, 0xb2, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, NULL);
	}
	if (!err)
		err = jbd2_journal_revoke(handle, 30, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_head, c->end_head);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, c->rev_blk);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 41U);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, c->desc_blk);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 41U);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, c->data0_blk)[0],
			(u8)0xa1);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->j_disk, c->data1_blk)[0],
			(u8)0xb2);

	hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, c->commit_blk);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 41U);

	/* Wrapped transaction must also recover cleanly after a crash. */
	snap = jbd2_test_snapshot(test, fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xa1);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0xb2);
}

static void test_commit_tid_wraparound(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_header_t *hdr;
	journal_block_tag3_t t3;
	u8 *desc_blk, *data_blk, *commit_blk;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 0xfffffffeU;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 0xffffffffU);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 0xfffffffeU);

	/* Commit TID 0xffffffff. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0xa1), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 0xffffffffU);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 0U);

	desc_blk = jbd2_test_block(fx->j_disk, 65);
	data_blk = jbd2_test_block(fx->j_disk, 66);
	commit_blk = jbd2_test_block(fx->j_disk, 67);
	hdr = (journal_header_t *)desc_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 0xffffffffU);
	memcpy(&t3, desc_blk + 12, sizeof(t3));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t3.t_checksum),
			jbd2_test_tag_csum(p.uuid, 0xffffffffU, data_blk,
					   1024));
	hdr = (journal_header_t *)commit_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 0xffffffffU);

	/* Commit TID 0 across wraparound. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0xb2), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 0U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 1U);

	desc_blk = jbd2_test_block(fx->j_disk, 68);
	data_blk = jbd2_test_block(fx->j_disk, 69);
	commit_blk = jbd2_test_block(fx->j_disk, 70);
	hdr = (journal_header_t *)desc_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 0U);
	memcpy(&t3, desc_blk + 12, sizeof(t3));
	KUNIT_EXPECT_EQ(test, be32_to_cpu(t3.t_checksum),
			jbd2_test_tag_csum(p.uuid, 0U, data_blk, 1024));
	hdr = (journal_header_t *)commit_blk;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 0U);

	/* Commit TID 1 after wraparound. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 12, 0xc3), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 1U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 2U);

	KUNIT_EXPECT_EQ(test,
			jbd2_transaction_committed(fx->journal, 0xffffffffU),
			1);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 0U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 1U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_transaction_committed(fx->journal, 2U), 0);
}

struct csum_format_case {
	const char *name;
	u32 compat;
	u32 incompat;
	size_t tag_bytes;
	bool is_64bit;
	bool is_v1;
	bool is_v2;
	bool is_v3;
};

static const struct csum_format_case csum_format_cases[] = {
	{
		.name = "none_32bit",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 8,
	},
	{
		.name = "none_64bit",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 12,
		.is_64bit = true,
	},
	{
		.name = "v1_32bit",
		.compat = JBD2_FEATURE_COMPAT_CHECKSUM,
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 8,
		.is_v1 = true,
	},
	{
		.name = "v1_64bit",
		.compat = JBD2_FEATURE_COMPAT_CHECKSUM,
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 12,
		.is_64bit = true,
		.is_v1 = true,
	},
	{
		.name = "v2_32bit",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 10,
		.is_v2 = true,
	},
	{
		.name = "v2_64bit",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 14,
		.is_64bit = true,
		.is_v2 = true,
	},
	{
		.name = "v3_32bit",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 16,
		.is_v3 = true,
	},
	{
		.name = "v3_64bit",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.tag_bytes = 16,
		.is_64bit = true,
		.is_v3 = true,
	},
};

static void csum_format_case_desc(const struct csum_format_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_csum_format, csum_format_cases, csum_format_case_desc);

static void test_commit_checksum_formats(struct kunit *test)
{
	const struct csum_format_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_journal_block_tail *tail;
	struct commit_header *ch;
	handle_t *handle;
	u8 *buf, *rev_blk, *desc_blk, *data0_blk, *data1_blk, *commit_blk;
	u64 blk0, blk1;
	u32 flags0, flags1, csum0, csum1, exp0, exp1;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 50;
	p.s_feature_compat = c->compat;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	/* Commit 1 revoke + 1 normal block + 1 escaped magic block (TID 51). */
	handle = jbd2__journal_start(fx->journal, 2, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));

	memset(buf, 0x3a, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err) {
		memset(buf, 0x4b, 1024);
		*((__be32 *)buf) = cpu_to_be32(JBD2_MAGIC_NUMBER);
		err = journal_dirty_buf(fx, handle, 11, buf, NULL);
	}
	if (!err)
		err = jbd2_journal_revoke(handle, 25, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* 65: revoke, 66: desc, 67: data0, 68: data1 (escaped), 69: commit */
	rev_blk = jbd2_test_block(fx->j_disk, 65);
	desc_blk = jbd2_test_block(fx->j_disk, 66);
	data0_blk = jbd2_test_block(fx->j_disk, 67);
	data1_blk = jbd2_test_block(fx->j_disk, 68);
	commit_blk = jbd2_test_block(fx->j_disk, 69);

	read_tag_fields(desc_blk + 12, c->tag_bytes, c->is_64bit, c->is_v3,
			&blk0, &flags0, &csum0);
	KUNIT_EXPECT_EQ(test, memcmp(desc_blk + 12 + c->tag_bytes, p.uuid, 16),
			0);
	read_tag_fields(desc_blk + 12 + c->tag_bytes + 16, c->tag_bytes,
			c->is_64bit, c->is_v3, &blk1, &flags1, &csum1);

	KUNIT_EXPECT_EQ(test, blk0, 10ULL);
	KUNIT_EXPECT_EQ(test, flags0, 0U);
	KUNIT_EXPECT_EQ(test, blk1, 11ULL);
	KUNIT_EXPECT_EQ(test, flags1,
			(u32)(JBD2_FLAG_ESCAPE | JBD2_FLAG_SAME_UUID |
			      JBD2_FLAG_LAST_TAG));

	exp0 = jbd2_test_tag_csum(p.uuid, 51, data0_blk, 1024);
	exp1 = jbd2_test_tag_csum(p.uuid, 51, data1_blk, 1024);

	if (c->is_v3) {
		KUNIT_EXPECT_EQ(test, csum0, exp0);
		KUNIT_EXPECT_EQ(test, csum1, exp1);
	} else if (c->is_v2) {
		KUNIT_EXPECT_EQ(test, csum0, (u32)(u16)exp0);
		KUNIT_EXPECT_EQ(test, csum1, (u32)(u16)exp1);
		KUNIT_EXPECT_EQ(test, desc_blk[12 + c->tag_bytes - 2], (u8)0);
		KUNIT_EXPECT_EQ(test, desc_blk[12 + c->tag_bytes - 1], (u8)0);
	} else {
		KUNIT_EXPECT_EQ(test, csum0, 0U);
		KUNIT_EXPECT_EQ(test, csum1, 0U);
	}

	/* Descriptor and revoke block tails. */
	tail = (struct jbd2_journal_block_tail *)(desc_blk + 1024 -
						  sizeof(*tail));
	if (c->is_v2 || c->is_v3)
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
				be32_to_cpu(jbd2_test_block_tail_csum(p.uuid,
								      desc_blk,
								      1024)));
	else
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum), 0U);

	tail = (struct jbd2_journal_block_tail *)(rev_blk + 1024 -
						  sizeof(*tail));
	if (c->is_v2 || c->is_v3)
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
				be32_to_cpu(jbd2_test_block_tail_csum(p.uuid,
								      rev_blk,
								      1024)));
	else
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum), 0U);

	/* Commit block checksums: none vs v1 cumulative CRC32 vs v2/v3 CRC32C. */
	ch = (struct commit_header *)commit_blk;
	if (c->is_v1) {
		u32 crc = ~0U;

		crc = crc32_be(crc, desc_blk, 1024);
		crc = crc32_be(crc, data0_blk, 1024);
		crc = crc32_be(crc, data1_blk, 1024);
		KUNIT_EXPECT_EQ(test, ch->h_chksum_type,
				(unsigned char)JBD2_CRC32_CHKSUM);
		KUNIT_EXPECT_EQ(test, ch->h_chksum_size,
				(unsigned char)JBD2_CRC32_CHKSUM_SIZE);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_chksum[0]), crc);
	} else if (c->is_v2 || c->is_v3) {
		KUNIT_EXPECT_EQ(test, ch->h_chksum_type, (unsigned char)0);
		KUNIT_EXPECT_EQ(test, ch->h_chksum_size, (unsigned char)0);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_chksum[0]),
				be32_to_cpu(jbd2_test_commit_csum(p.uuid,
								  commit_blk,
								  1024)));
	} else {
		KUNIT_EXPECT_EQ(test, ch->h_chksum_type, (unsigned char)0);
		KUNIT_EXPECT_EQ(test, ch->h_chksum_size, (unsigned char)0);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(ch->h_chksum[0]), 0U);
	}
}

static void test_commit_checksum_depends_on_uuid(struct kunit *test)
{
	static const u8 uuid_a[16] = {
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
	};
	static const u8 uuid_b[16] = {
		0xf1, 0xe2, 0xd3, 0xc4, 0xb5, 0xa6, 0x97, 0x88,
		0x79, 0x6a, 0x5b, 0x4c, 0x3d, 0x2e, 0x1f, 0x00,
	};
	struct jbd2_test_fx *fx_a, *fx_b;
	struct jbd2_test_sb_params pa, pb;
	struct jbd2_journal_block_tail *tail_a, *tail_b;
	struct commit_header *ch_a;
	journal_block_tag3_t ta, tb;
	handle_t *handle;
	u8 *buf, *rev_a, *rev_b, *desc_a, *desc_b, *commit_a;
	int err, stop_err;

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 0x5a, 1024);

	fx_a = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&pa, JBD2_TEST_DEFAULT_BLKSIZE, false);
	pa.s_sequence = 10;
	pa.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
				JBD2_FEATURE_INCOMPAT_REVOKE;
	memcpy(pa.uuid, uuid_a, 16);
	jbd2_test_format(fx_a->j_disk, &pa);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_a), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx_a), 0);

	fx_b = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&pb, JBD2_TEST_DEFAULT_BLKSIZE, false);
	pb.s_sequence = 10;
	pb.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
				JBD2_FEATURE_INCOMPAT_REVOKE;
	memcpy(pb.uuid, uuid_b, 16);
	jbd2_test_format(fx_b->j_disk, &pb);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_b), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx_b), 0);

	handle = jbd2__journal_start(fx_a->journal, 1, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = journal_dirty_buf(fx_a, handle, 10, buf, NULL);
	if (!err)
		err = jbd2_journal_revoke(handle, 20, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx_a->journal), 0);

	handle = jbd2__journal_start(fx_b->journal, 1, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = journal_dirty_buf(fx_b, handle, 10, buf, NULL);
	if (!err)
		err = jbd2_journal_revoke(handle, 20, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx_b->journal), 0);

	rev_a = jbd2_test_block(fx_a->j_disk, 65);
	rev_b = jbd2_test_block(fx_b->j_disk, 65);
	desc_a = jbd2_test_block(fx_a->j_disk, 66);
	desc_b = jbd2_test_block(fx_b->j_disk, 66);
	commit_a = jbd2_test_block(fx_a->j_disk, 68);

	memcpy(&ta, desc_a + 12, sizeof(ta));
	memcpy(&tb, desc_b + 12, sizeof(tb));
	KUNIT_EXPECT_NE(test, be32_to_cpu(ta.t_checksum),
			be32_to_cpu(tb.t_checksum));

	tail_a = (struct jbd2_journal_block_tail *)(desc_a + 1020);
	tail_b = (struct jbd2_journal_block_tail *)(desc_b + 1020);
	KUNIT_EXPECT_NE(test, be32_to_cpu(tail_a->t_checksum),
			be32_to_cpu(tail_b->t_checksum));

	tail_a = (struct jbd2_journal_block_tail *)(rev_a + 1020);
	tail_b = (struct jbd2_journal_block_tail *)(rev_b + 1020);
	KUNIT_EXPECT_NE(test, be32_to_cpu(tail_a->t_checksum),
			be32_to_cpu(tail_b->t_checksum));

	ch_a = (struct commit_header *)commit_a;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(ch_a->h_chksum[0]),
			be32_to_cpu(jbd2_test_commit_csum(uuid_a, commit_a,
							  1024)));
	KUNIT_EXPECT_NE(test, be32_to_cpu(ch_a->h_chksum[0]),
			be32_to_cpu(jbd2_test_commit_csum(uuid_b, commit_a,
							  1024)));
}

/* -------------------------------------------------------------------------
 * 2. Commit record & barrier ordering
 */

static void test_commit_barrier_sync(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_io_event *evs;
	unsigned int i, n;
	unsigned long start_head;
	u64 commit_blk;
	int commit_idx = -1, last_other_idx = -1;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Warm-up commit clears JBD2_FLUSHED so next commit writes only log. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	start_head = fx->journal->j_head;
	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 10, 2, 0x20), 0);

	commit_blk = start_head + 3;
	collect_tracked_io(test, fx->j_disk, &evs, &n);
	KUNIT_EXPECT_EQ(test, n, 4U);

	for (i = 0; i < n; i++) {
		KUNIT_EXPECT_NE(test, evs[i].op, JBD2_IO_FLUSH);
		if (evs[i].op == JBD2_IO_WRITE &&
		    evs[i].blocknr == commit_blk) {
			commit_idx = i;
			KUNIT_EXPECT_TRUE(test,
					  (evs[i].opf & (REQ_PREFLUSH | REQ_FUA)) ==
					  (REQ_PREFLUSH | REQ_FUA));
		} else if (evs[i].op == JBD2_IO_WRITE) {
			last_other_idx = i;
			KUNIT_EXPECT_FALSE(test,
					   !!(evs[i].opf & (REQ_PREFLUSH | REQ_FUA)));
		}
	}

	KUNIT_EXPECT_GE(test, commit_idx, 0);
	KUNIT_EXPECT_GE(test, last_other_idx, 0);
	KUNIT_EXPECT_GT(test, commit_idx, last_other_idx);
}

static void test_commit_barrier_async(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_io_event *evs;
	unsigned int i, n;
	unsigned long start_head;
	u64 commit_blk;
	int commit_idx = -1, flush_idx = -1, last_write_idx = -1;
	unsigned int flush_cnt = 0;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	start_head = fx->journal->j_head;
	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 10, 2, 0x30), 0);

	commit_blk = start_head + 3;
	collect_tracked_io(test, fx->j_disk, &evs, &n);
	KUNIT_EXPECT_EQ(test, n, 5U);

	for (i = 0; i < n; i++) {
		if (evs[i].op == JBD2_IO_WRITE) {
			/* Async commit never sets PREFLUSH or FUA on writes. */
			KUNIT_EXPECT_FALSE(test,
					   !!(evs[i].opf & (REQ_PREFLUSH | REQ_FUA)));
			last_write_idx = i;
			if (evs[i].blocknr == commit_blk)
				commit_idx = i;
		} else if (evs[i].op == JBD2_IO_FLUSH) {
			flush_cnt++;
			flush_idx = i;
		}
	}

	KUNIT_EXPECT_GE(test, commit_idx, 0);
	KUNIT_EXPECT_EQ(test, flush_cnt, 1U);
	KUNIT_EXPECT_GT(test, flush_idx, commit_idx);
	KUNIT_EXPECT_GT(test, flush_idx, last_write_idx);
}

struct no_barrier_case {
	const char *name;
	u32 incompat;
	bool separate_disk;
	bool set_need_data_flush;
};

static const struct no_barrier_case no_barrier_cases[] = {
	{
		.name = "sync",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.separate_disk = false,
		.set_need_data_flush = false,
	},
	{
		.name = "async",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT,
		.separate_disk = false,
		.set_need_data_flush = false,
	},
	{
		.name = "external_data_flush",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.separate_disk = true,
		.set_need_data_flush = true,
	},
};

static void no_barrier_case_desc(const struct no_barrier_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_no_barrier, no_barrier_cases, no_barrier_case_desc);

static void test_commit_no_barrier(struct kunit *test)
{
	const struct no_barrier_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_io_event *evs;
	unsigned int i, n;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE,
				 c->separate_disk, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE,
				    c->separate_disk);
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	/* Explicitly ensure JBD2_BARRIER is cleared. */
	fx->journal->j_flags &= ~JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	if (c->separate_disk)
		jbd2_test_io_log_reset(fx->fs_disk);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x55), 0);
	if (c->set_need_data_flush) {
		read_lock(&fx->journal->j_state_lock);
		if (fx->journal->j_running_transaction)
			fx->journal->j_running_transaction->t_need_data_flush = 1;
		read_unlock(&fx->journal->j_state_lock);
	}
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	collect_tracked_io(test, fx->j_disk, &evs, &n);
	KUNIT_EXPECT_GT(test, n, 0U);
	for (i = 0; i < n; i++) {
		KUNIT_EXPECT_NE(test, evs[i].op, JBD2_IO_FLUSH);
		KUNIT_EXPECT_FALSE(test,
				   !!(evs[i].opf & (REQ_PREFLUSH | REQ_FUA)));
	}

	if (c->separate_disk) {
		KUNIT_EXPECT_EQ(test,
				jbd2_test_io_log_count(fx->fs_disk,
						       JBD2_IO_FLUSH, true),
				0U);
	}
}

static void drain_clean_checkpoints(journal_t *j)
{
	unsigned int tries = 0;

	/*
	 * Under CONFIG_PREEMPT, a single __jbd2_journal_clean_checkpoint_list()
	 * pass inside commit can break early on need_resched() over hundreds of
	 * buffers. Releasing already-synced checkpoints via the shrinker leaves
	 * j_tail untouched so the next commit's update_tail path is deterministic.
	 */
	while (percpu_counter_sum(&j->j_checkpoint_jh_count) > 0 &&
	       tries++ < 32) {
		unsigned long budget = 512;

		cond_resched();
		jbd2_journal_shrink_checkpoint_list(j, &budget);
	}
}

static void test_commit_external_journal_fs_dev_flush(struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	tid_t tid;
	unsigned int i;
	bool has_running;

	/*
	 * Separate 1024-block journal (j_max_transaction_buffers == 341) and
	 * 2048-block FS disk so we can test both t_need_data_flush and
	 * update_tail triggering blkdev_issue_flush(j_fs_dev).
	 */
	fs_disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	j_disk = jbd2_test_disk_create(test, 1024, 1024, 0);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk, 0, 1024);

	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1024;
	jbd2_test_format(j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_max_transaction_buffers, 341);

	/* Warm-up T1 pins j_tail == 1 and clears JBD2_FLUSHED. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x11), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Case 1: neither t_need_data_flush nor update_tail -> no fs flush. */
	jbd2_test_io_log_reset(fs_disk);
	jbd2_test_io_log_reset(j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 2, 0x22), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fs_disk, JBD2_IO_FLUSH, true),
			0U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(j_disk, JBD2_IO_WRITE, true, 6,
					       REQ_PREFLUSH | REQ_FUA, true));

	/* Case 2: t_need_data_flush set (update_tail == 0) -> 1 fs flush. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 3, 0x33), 0);
	read_lock(&fx->journal->j_state_lock);
	has_running = !!fx->journal->j_running_transaction;
	tid = has_running ? fx->journal->j_running_transaction->t_tid : 0;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_EXPECT_TRUE(test, has_running);
	KUNIT_EXPECT_EQ(test, jbd2_trans_will_send_data_barrier(fx->journal,
								tid),
			1);

	jbd2_test_io_log_reset(fs_disk);
	jbd2_test_io_log_reset(j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fs_disk, JBD2_IO_FLUSH, true),
			1U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(j_disk, JBD2_IO_WRITE, true, 9,
					       REQ_PREFLUSH | REQ_FUA, true));

	/*
	 * Case 3: t_need_data_flush == 0, update_tail == 1 -> 1 fs flush.
	 * Advance j_head by 6 * 62 = 372 blocks (>= 341) while T1 pins j_tail,
	 * then sync fs_disk so the next commit cleans checkpoints and updates
	 * the tail.
	 */
	for (i = 0; i < 6; i++)
		KUNIT_ASSERT_EQ(test,
				commit_n_blocks(fx, 10 + i * 60, 60,
						(u8)(0x40 + i)),
				0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 1UL);
	sync_blockdev(fs_disk->bdev);
	drain_clean_checkpoints(fx->journal);

	jbd2_test_io_log_reset(fs_disk);
	jbd2_test_io_log_reset(j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 500, 0x77), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fs_disk, JBD2_IO_FLUSH, true),
			1U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 382UL);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(j_disk, JBD2_IO_WRITE, true, 0,
					       REQ_FUA, true));
}

/* -------------------------------------------------------------------------
 * 3. Phase transitions & buffer lists
 */

static void test_commit_clears_flushed_and_updates_sb(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_io_event *evs;
	journal_superblock_t *disk_sb;
	unsigned int n;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 0;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 0U);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x44), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* JBD2_FLUSHED cleared, superblock updated first before log writes. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 65U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 11U);

	collect_tracked_io(test, fx->j_disk, &evs, &n);
	KUNIT_ASSERT_GE(test, n, 4U);
	KUNIT_EXPECT_EQ(test, evs[0].op, JBD2_IO_WRITE);
	KUNIT_EXPECT_EQ(test, evs[0].blocknr, JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_FALSE(test,
			   !!(evs[0].opf & (REQ_FUA | REQ_PREFLUSH)));

	/* Second commit must not rewrite the superblock while !JBD2_FLUSHED. */
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0x55), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
						JBD2_TEST_SINGLE_SB_BLK, 0,
						true));
}

static void test_commit_discards_reserved_buffers_and_unused_undo(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh_w = NULL, *bh_u = NULL, *bh_cp = NULL;
	struct journal_head *jh;
	handle_t *handle;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Commit block 12 in T1 so it sits on T1's checkpoint list. */
	bh_cp = __getblk(fx->fs_disk->bdev, 12, 1024);
	KUNIT_ASSERT_NOT_NULL(test, bh_cp);
	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		brelse(bh_cp);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed");
	}
	err = jbd2_journal_get_write_access(handle, bh_cp);
	if (!err) {
		memset(bh_cp->b_data, 0x12, 1024);
		set_buffer_uptodate(bh_cp);
		err = jbd2_journal_dirty_metadata(handle, bh_cp);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	if (!err && !stop_err)
		err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);

	/*
	 * In T2: acquire write access on bh_w, undo access on fresh bh_u,
	 * and undo access on checkpointed bh_cp, without dirtying any of them.
	 */
	bh_w = __getblk(fx->fs_disk->bdev, 10, 1024);
	bh_u = __getblk(fx->fs_disk->bdev, 11, 1024);
	if (!bh_w || !bh_u) {
		brelse(bh_w);
		brelse(bh_u);
		brelse(bh_cp);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}

	handle = jbd2_journal_start(fx->journal, 3);
	if (IS_ERR(handle)) {
		brelse(bh_w);
		brelse(bh_u);
		brelse(bh_cp);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed");
	}

	err = jbd2_journal_get_write_access(handle, bh_w);
	if (!err)
		err = jbd2_journal_get_undo_access(handle, bh_u);
	if (!err)
		err = jbd2_journal_get_undo_access(handle, bh_cp);

	if (!err) {
		jh = jbd2_journal_grab_journal_head(bh_u);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			unsigned int jlist;
			char *committed;

			spin_lock(&jh->b_state_lock);
			jlist = jh->b_jlist;
			committed = jh->b_committed_data;
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);

			KUNIT_EXPECT_EQ(test, jlist,
					(unsigned int)BJ_Reserved);
			KUNIT_EXPECT_NOT_NULL(test, committed);
		}
	}

	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);

	if (!err && !stop_err) {
		KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal),
				0);
		/* None of the BJ_Reserved buffers written: only 1 commit blk. */
		KUNIT_EXPECT_EQ(test, fx->journal->j_head, 69UL);
		KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_w));
		KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_u));

		/* Checkpointed bh_cp retains its jh, with b_committed_data freed. */
		jh = jbd2_journal_grab_journal_head(bh_cp);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			transaction_t *tx, *cp_tx;
			char *committed;
			unsigned int jlist;

			spin_lock(&jh->b_state_lock);
			tx = jh->b_transaction;
			committed = jh->b_committed_data;
			jlist = jh->b_jlist;
			cp_tx = jh->b_cp_transaction;
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);

			KUNIT_EXPECT_NULL(test, tx);
			KUNIT_EXPECT_NULL(test, committed);
			KUNIT_EXPECT_EQ(test, jlist, (unsigned int)BJ_None);
			KUNIT_EXPECT_NOT_NULL(test, cp_tx);
		}
	}

	brelse(bh_w);
	brelse(bh_u);
	brelse(bh_cp);
}

static void test_commit_checkpoint_dirty_and_clean_release(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh;
	struct journal_head *jh;
	transaction_t *cp_txn;
	handle_t *handle;
	int err, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	bh = __getblk(fx->fs_disk->bdev, 10, 1024);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	/* T1: dirty buffer has BH_JBDDirty (not BH_Dirty) before commit. */
	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed");
	}
	err = jbd2_journal_get_write_access(handle, bh);
	if (!err) {
		memset(bh->b_data, 0xab, 1024);
		set_buffer_uptodate(bh);
		err = jbd2_journal_dirty_metadata(handle, bh);
	}
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh));
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* After T1 commit: BH_Dirty exposed to VM, on T1 checkpoint list. */
	KUNIT_EXPECT_TRUE(test, buffer_dirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh));

	jh = jbd2_journal_grab_journal_head(bh);
	KUNIT_EXPECT_NOT_NULL(test, jh);
	if (jh) {
		transaction_t *tx, *cp_tx, *head_cp;
		struct journal_head *cp_list = NULL;
		unsigned int jlist;

		spin_lock(&jh->b_state_lock);
		spin_lock(&fx->journal->j_list_lock);
		tx = jh->b_transaction;
		jlist = jh->b_jlist;
		cp_tx = jh->b_cp_transaction;
		head_cp = fx->journal->j_checkpoint_transactions;
		if (cp_tx)
			cp_list = cp_tx->t_checkpoint_list;
		spin_unlock(&fx->journal->j_list_lock);
		spin_unlock(&jh->b_state_lock);
		jbd2_journal_put_journal_head(jh);

		KUNIT_EXPECT_NULL(test, tx);
		KUNIT_EXPECT_EQ(test, jlist, (unsigned int)BJ_None);
		KUNIT_EXPECT_NOT_NULL(test, cp_tx);
		KUNIT_EXPECT_PTR_EQ(test, cp_tx, head_cp);
		KUNIT_EXPECT_PTR_EQ(test, cp_list, jh);
	}
	KUNIT_EXPECT_EQ(test,
			percpu_counter_sum(&fx->journal->j_checkpoint_jh_count),
			(s64)1);

	/*
	 * T2: forget the dirty checkpointed buffer so it sits clean on T2's
	 * BJ_Forget list. Committing T2 removes it from T1 (dropping T1),
	 * releases bh's journal_head, and frees T2 immediately (0 cp buffers).
	 */
	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed");
	}
	get_bh(bh);
	err = jbd2_journal_forget(handle, bh);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh));

	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_wait_commit_idle(fx->journal, 2 * HZ));
	spin_lock(&fx->journal->j_list_lock);
	cp_txn = fx->journal->j_checkpoint_transactions;
	spin_unlock(&fx->journal->j_list_lock);
	KUNIT_EXPECT_NULL(test, cp_txn);
	KUNIT_EXPECT_EQ(test,
			percpu_counter_sum(&fx->journal->j_checkpoint_jh_count),
			(s64)0);

	brelse(bh);
}

static void test_commit_frozen_and_committed_data_rotation(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_buffer_trigger_type *trig;
	struct buffer_head *bh_undo = NULL, *bh_esc = NULL, *bh_rot = NULL;
	struct journal_head *jh;
	handle_t *handle;
	char *frozen;
	u8 committed_byte = 0;
	int err = 0, stop_err;

	trig = kunit_kzalloc(test, sizeof(*trig), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trig);

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	bh_undo = __getblk(fx->fs_disk->bdev, 10, 1024);
	bh_esc = __getblk(fx->fs_disk->bdev, 11, 1024);
	bh_rot = __getblk(fx->fs_disk->bdev, 12, 1024);
	if (!bh_undo || !bh_esc || !bh_rot) {
		brelse(bh_undo);
		brelse(bh_esc);
		brelse(bh_rot);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}

	/* Seed initial pre-undo contents. */
	memset(bh_undo->b_data, 0x11, 1024);
	set_buffer_uptodate(bh_undo);
	memset(bh_rot->b_data, 0x11, 1024);
	set_buffer_uptodate(bh_rot);

	/*
	 * T1 exercises all three b_committed_data / b_frozen_data branches:
	 *  - bh_undo: b_committed_data != NULL, b_frozen_data == NULL
	 *  - bh_esc:  b_committed_data == NULL, b_frozen_data != NULL (escape)
	 *  - bh_rot:  b_committed_data != NULL, b_frozen_data != NULL (rotate)
	 */
	handle = jbd2_journal_start(fx->journal, 3);
	if (IS_ERR(handle)) {
		brelse(bh_undo);
		brelse(bh_esc);
		brelse(bh_rot);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed");
	}

	err = jbd2_journal_get_undo_access(handle, bh_undo);
	if (!err) {
		memset(bh_undo->b_data, 0x22, 1024);
		err = jbd2_journal_dirty_metadata(handle, bh_undo);
	}
	if (!err)
		err = jbd2_journal_get_write_access(handle, bh_esc);
	if (!err) {
		memset(bh_esc->b_data, 0x55, 1024);
		*((__be32 *)bh_esc->b_data) = cpu_to_be32(JBD2_MAGIC_NUMBER);
		set_buffer_uptodate(bh_esc);
		jbd2_journal_set_triggers(bh_esc, trig);
		err = jbd2_journal_dirty_metadata(handle, bh_esc);
	}
	if (!err)
		err = jbd2_journal_get_undo_access(handle, bh_rot);
	if (!err) {
		memset(bh_rot->b_data, 0x44, 1024);
		err = jbd2_journal_dirty_metadata(handle, bh_rot);
	}

	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);

	/* Attach frozen copy + frozen triggers to bh_rot to test rotation. */
	frozen = kmalloc(1024, GFP_KERNEL);
	KUNIT_EXPECT_NOT_NULL(test, frozen);
	if (!err && !stop_err && frozen) {
		memset(frozen, 0x44, 1024);
		jh = jbd2_journal_grab_journal_head(bh_rot);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			spin_lock(&jh->b_state_lock);
			jh->b_frozen_data = frozen;
			jh->b_frozen_triggers = trig;
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);
			frozen = NULL;
		}
	}
	kfree(frozen);

	if (!err && !stop_err) {
		KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal),
				0);

		/* bh_undo: b_committed_data freed and cleared. */
		jh = jbd2_journal_grab_journal_head(bh_undo);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			char *c_data, *f_data;

			spin_lock(&jh->b_state_lock);
			c_data = jh->b_committed_data;
			f_data = jh->b_frozen_data;
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);

			KUNIT_EXPECT_NULL(test, c_data);
			KUNIT_EXPECT_NULL(test, f_data);
		}

		/* bh_esc: b_frozen_data freed, b_frozen_triggers cleared. */
		jh = jbd2_journal_grab_journal_head(bh_esc);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			char *c_data, *f_data;
			struct jbd2_buffer_trigger_type *f_trig, *b_trig;

			spin_lock(&jh->b_state_lock);
			c_data = jh->b_committed_data;
			f_data = jh->b_frozen_data;
			f_trig = jh->b_frozen_triggers;
			b_trig = jh->b_triggers;
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);

			KUNIT_EXPECT_NULL(test, c_data);
			KUNIT_EXPECT_NULL(test, f_data);
			KUNIT_EXPECT_NULL(test, f_trig);
			KUNIT_EXPECT_PTR_EQ(test, b_trig, trig);
		}

		/* bh_rot: b_frozen_data rotated to b_committed_data. */
		jh = jbd2_journal_grab_journal_head(bh_rot);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			char *c_data, *f_data;
			struct jbd2_buffer_trigger_type *f_trig;

			spin_lock(&jh->b_state_lock);
			f_data = jh->b_frozen_data;
			f_trig = jh->b_frozen_triggers;
			c_data = jh->b_committed_data;
			if (c_data)
				committed_byte = ((u8 *)c_data)[0];
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);

			KUNIT_EXPECT_NULL(test, f_data);
			KUNIT_EXPECT_NULL(test, f_trig);
			KUNIT_EXPECT_NOT_NULL(test, c_data);
		}
		KUNIT_EXPECT_EQ(test, committed_byte, (u8)0x44);

		/*
		 * T2: re-dirty bh_undo (takes fresh snapshot 0x22) and bh_rot
		 * (reuses rotated b_committed_data 0x44); commit frees both.
		 */
		handle = jbd2_journal_start(fx->journal, 2);
		KUNIT_EXPECT_FALSE(test, IS_ERR(handle));
		if (!IS_ERR(handle)) {
			err = jbd2_journal_get_undo_access(handle, bh_undo);
			if (!err) {
				jh = jbd2_journal_grab_journal_head(bh_undo);
				if (jh) {
					char *c_data;
					u8 snap_byte = 0;

					spin_lock(&jh->b_state_lock);
					c_data = jh->b_committed_data;
					if (c_data)
						snap_byte = ((u8 *)c_data)[0];
					spin_unlock(&jh->b_state_lock);
					jbd2_journal_put_journal_head(jh);

					KUNIT_EXPECT_NOT_NULL(test, c_data);
					KUNIT_EXPECT_EQ(test, snap_byte,
							(u8)0x22);
				}
				memset(bh_undo->b_data, 0x33, 1024);
				err = jbd2_journal_dirty_metadata(handle,
								  bh_undo);
			}
			if (!err)
				err = jbd2_journal_get_undo_access(handle,
								   bh_rot);
			if (!err) {
				memset(bh_rot->b_data, 0x66, 1024);
				err = jbd2_journal_dirty_metadata(handle,
								  bh_rot);
			}
			stop_err = jbd2_journal_stop(handle);
			KUNIT_EXPECT_EQ(test, err, 0);
			KUNIT_EXPECT_EQ(test, stop_err, 0);
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_force_commit(fx->journal),
					0);

			jh = jbd2_journal_grab_journal_head(bh_rot);
			if (jh) {
				char *c_data, *f_data;

				spin_lock(&jh->b_state_lock);
				c_data = jh->b_committed_data;
				f_data = jh->b_frozen_data;
				spin_unlock(&jh->b_state_lock);
				jbd2_journal_put_journal_head(jh);

				KUNIT_EXPECT_NULL(test, c_data);
				KUNIT_EXPECT_NULL(test, f_data);
			}
		}
	}

	if (buffer_jbd(bh_esc))
		jbd2_journal_set_triggers(bh_esc, NULL);
	brelse(bh_undo);
	brelse(bh_esc);
	brelse(bh_rot);
}

static void test_commit_undo_escaped_magic_no_stale_committed_data(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh;
	struct journal_head *jh;
	handle_t *handle;
	char *committed_after = NULL;
	int err, stop_err;

	jbd2_test_known_bug(test,
			    "escaping an undo buffer rotates zeroed b_frozen_data into stale b_committed_data");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	bh = __getblk(fx->fs_disk->bdev, 10, 1024);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	memset(bh->b_data, 0x11, 1024);
	set_buffer_uptodate(bh);

	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed");
	}

	err = jbd2_journal_get_undo_access(handle, bh);
	if (!err) {
		memset(bh->b_data, 0x77, 1024);
		*((__be32 *)bh->b_data) = cpu_to_be32(JBD2_MAGIC_NUMBER);
		err = jbd2_journal_dirty_metadata(handle, bh);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);

	if (!err && !stop_err) {
		KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal),
				0);

		/*
		 * With no next transaction touching bh, b_committed_data must
		 * be freed after commit rather than holding the escaped copy.
		 */
		jh = jbd2_journal_grab_journal_head(bh);
		KUNIT_EXPECT_NOT_NULL(test, jh);
		if (jh) {
			transaction_t *next_tx;

			spin_lock(&jh->b_state_lock);
			committed_after = jh->b_committed_data;
			next_tx = jh->b_next_transaction;
			spin_unlock(&jh->b_state_lock);
			jbd2_journal_put_journal_head(jh);

			KUNIT_EXPECT_NULL(test, next_tx);
		}
		KUNIT_EXPECT_NULL(test, committed_after);
	}

	brelse(bh);
}

static void test_commit_recommit_moves_checkpoint_and_drops_empty_old_txn(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh_a = NULL, *bh_b = NULL;
	struct journal_head *jh_a, *jh_b;
	transaction_t *t1 = NULL, *t2 = NULL, *t3 = NULL, *head_cp = NULL;
	tid_t t1_tid = 0;
	u32 t1_dropped = 0;
	handle_t *handle;
	u8 *buf;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	/* T1 (TID 2): commit both bh_a (blk 10) and bh_b (blk 11). */
	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	memset(buf, 0x11, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, &bh_a);
	if (!err) {
		memset(buf, 0x22, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, &bh_b);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	if (err || stop_err || !bh_a || !bh_b)
		goto out_put;
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	spin_lock(&fx->journal->j_list_lock);
	t1 = fx->journal->j_checkpoint_transactions;
	if (t1)
		t1_tid = t1->t_tid;
	spin_unlock(&fx->journal->j_list_lock);
	KUNIT_EXPECT_NOT_NULL(test, t1);
	if (!t1)
		goto out_put;
	KUNIT_EXPECT_EQ(test, t1_tid, 2U);
	KUNIT_EXPECT_EQ(test,
			percpu_counter_sum(&fx->journal->j_checkpoint_jh_count),
			(s64)2);

	/* T2 (TID 3): re-commit bh_a -> T1 cs_dropped++, bh_a moves T1 -> T2. */
	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		KUNIT_FAIL(test, "T2 jbd2_journal_start failed");
		goto out_put;
	}
	err = jbd2_journal_get_write_access(handle, bh_a);
	if (!err) {
		memset(bh_a->b_data, 0x33, 1024);
		err = jbd2_journal_dirty_metadata(handle, bh_a);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	if (err || stop_err)
		goto out_put;
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	jh_a = jbd2_journal_grab_journal_head(bh_a);
	jh_b = jbd2_journal_grab_journal_head(bh_b);
	KUNIT_EXPECT_NOT_NULL(test, jh_a);
	KUNIT_EXPECT_NOT_NULL(test, jh_b);

	if (jh_a && jh_b) {
		transaction_t *a_cp, *b_cp;
		struct journal_head *t1_list = NULL;
		tid_t t2_tid = 0;

		spin_lock(&fx->journal->j_list_lock);
		head_cp = fx->journal->j_checkpoint_transactions;
		if (head_cp == t1) {
			t2 = t1->t_cpnext;
			t2_tid = t2->t_tid;
			t1_dropped = t1->t_chp_stats.cs_dropped;
			t1_list = t1->t_checkpoint_list;
		} else {
			t2 = NULL;
		}
		a_cp = jh_a->b_cp_transaction;
		b_cp = jh_b->b_cp_transaction;
		spin_unlock(&fx->journal->j_list_lock);

		KUNIT_EXPECT_PTR_EQ(test, head_cp, t1);
		if (head_cp == t1) {
			KUNIT_EXPECT_PTR_NE(test, t2, t1);
			KUNIT_EXPECT_EQ(test, t2_tid, 3U);
			KUNIT_EXPECT_PTR_EQ(test, a_cp, t2);
			KUNIT_EXPECT_PTR_EQ(test, b_cp, t1);
			KUNIT_EXPECT_PTR_EQ(test, t1_list, jh_b);
			KUNIT_EXPECT_EQ(test, t1_dropped, 1U);
		}
	} else {
		t2 = NULL;
	}

	if (jh_a)
		jbd2_journal_put_journal_head(jh_a);
	if (jh_b)
		jbd2_journal_put_journal_head(jh_b);

	/* T3 (TID 4): re-commit bh_b -> T1 becomes empty and is dropped. */
	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		KUNIT_FAIL(test, "T3 jbd2_journal_start failed");
		goto out_put;
	}
	err = jbd2_journal_get_write_access(handle, bh_b);
	if (!err) {
		memset(bh_b->b_data, 0x44, 1024);
		err = jbd2_journal_dirty_metadata(handle, bh_b);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);
	if (err || stop_err)
		goto out_put;
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	jh_b = jbd2_journal_grab_journal_head(bh_b);
	if (jh_b) {
		transaction_t *b_cp, *t3_next = NULL;
		tid_t t3_tid = 0;

		spin_lock(&fx->journal->j_list_lock);
		head_cp = fx->journal->j_checkpoint_transactions;
		t3 = head_cp ? head_cp->t_cpnext : NULL;
		if (t3) {
			t3_tid = t3->t_tid;
			t3_next = t3->t_cpnext;
		}
		b_cp = jh_b->b_cp_transaction;
		spin_unlock(&fx->journal->j_list_lock);
		jbd2_journal_put_journal_head(jh_b);

		KUNIT_EXPECT_PTR_EQ(test, head_cp, t2);
		KUNIT_EXPECT_NOT_NULL(test, t3);
		KUNIT_EXPECT_EQ(test, t3_tid, 4U);
		KUNIT_EXPECT_PTR_EQ(test, t3_next, t2);
		KUNIT_EXPECT_PTR_EQ(test, b_cp, t3);
	}
	KUNIT_EXPECT_EQ(test,
			percpu_counter_sum(&fx->journal->j_checkpoint_jh_count),
			(s64)2);

out_put:
	brelse(bh_a);
	brelse(bh_b);
}

static void test_commit_tail_update_threshold_and_wrap(struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	handle_t *handle;
	unsigned int i;

	/*
	 * Subcase 1 (linear): 1024-block journal (j_first=1, j_last=1024,
	 * j_max_transaction_buffers=341). Verify freed == 340 does NOT update
	 * j_tail, while freed == 341 DOES update j_tail and writes SB with FUA.
	 */
	fs_disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	j_disk = jbd2_test_disk_create(test, 1024, 1024, 0);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk, 0, 1024);

	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1024;
	jbd2_test_format(j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_max_transaction_buffers, 341);

	/* T1 (1 blk -> 3 log blks: 1..3), 5x61 (315 blks), 1x20 (22 blks) -> 340. */
	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 1, 1, 0x10), 0);
	for (i = 0; i < 5; i++)
		KUNIT_ASSERT_EQ(test,
				commit_n_blocks(fx, 10 + i * 61, 61,
						(u8)(0x20 + i)),
				0);
	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 400, 20, 0x50), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 341UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 1UL);

	sync_blockdev(fs_disk->bdev);
	drain_clean_checkpoints(fx->journal);
	disk_sb = (journal_superblock_t *)jbd2_test_block(j_disk, 0);

	/* Empty txn at t_log_start == 341: freed == 340 < 341 -> no update. */
	handle = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_ASSERT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 342UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 1UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 2U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 1U);

	/* Next txn at t_log_start == 342: freed == 341 >= 341 -> tail updated. */
	jbd2_test_io_log_reset(j_disk);
	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 500, 1, 0x60), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 345UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 342UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 10U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1020UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 342U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 10U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(j_disk, JBD2_IO_WRITE, true, 0,
					       REQ_FUA, true));

	/*
	 * Subcase 2 (wrapped first_block < j_tail): start at s_head == 900
	 * (ring size 1023). Consume 3 + 5*63 + 23 = 341 blocks so j_head wraps
	 * to 218 (< 900), then commit -> freed == (218 - 900) + 1023 == 341.
	 */
	fs_disk = jbd2_test_disk_create(test, 1024, 2048, 0);
	j_disk = jbd2_test_disk_create(test, 1024, 1024, 0);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk, 0, 1024);

	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_maxlen = 1024;
	p.s_head = 900;
	jbd2_test_format(j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, 900UL);
	KUNIT_ASSERT_EQ(test, fx->journal->j_tail, 900UL);

	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 1, 1, 0x10), 0);
	for (i = 0; i < 5; i++)
		KUNIT_ASSERT_EQ(test,
				commit_n_blocks(fx, 10 + i * 61, 61,
						(u8)(0x20 + i)),
				0);
	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 400, 21, 0x50), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 218UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 900UL);

	sync_blockdev(fs_disk->bdev);
	drain_clean_checkpoints(fx->journal);
	disk_sb = (journal_superblock_t *)jbd2_test_block(j_disk, 0);

	KUNIT_ASSERT_EQ(test, commit_n_blocks(fx, 500, 1, 0x70), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 221UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 218UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail_sequence, 9U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_free, 1020UL);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 218U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 9U);
}

struct commit_cb_rec {
	unsigned int commit_calls;
	journal_t *last_commit_journal;
	tid_t last_commit_tid;
	int last_commit_state;
	bool saw_null_committing;
	tid_t seq_in_commit_cb;

	unsigned int fc_cleanup_calls;
	journal_t *last_fc_journal;
	int last_fc_full;
	tid_t last_fc_tid;
};

static void record_commit_cb(journal_t *journal, transaction_t *txn)
{
	struct commit_cb_rec *rec = journal->j_private;

	rec->commit_calls++;
	rec->last_commit_journal = journal;
	rec->last_commit_tid = txn->t_tid;
	rec->last_commit_state = txn->t_state;
	rec->saw_null_committing = !journal->j_committing_transaction;
	rec->seq_in_commit_cb = journal->j_commit_sequence;
}

static void record_fc_cleanup_cb(journal_t *journal, int full, tid_t tid)
{
	struct commit_cb_rec *rec = journal->j_private;

	rec->fc_cleanup_calls++;
	rec->last_fc_journal = journal;
	rec->last_fc_full = full;
	rec->last_fc_tid = tid;
}

static void test_commit_callbacks_stats_and_fc_off_reset(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct commit_cb_rec *rec;
	struct transaction_stats_s stats;
	void *orig_priv;
	void (*orig_commit_cb)(journal_t *journal, transaction_t *txn);
	int err1, err2;

	rec = kunit_kzalloc(test, sizeof(*rec), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rec);

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	orig_priv = fx->journal->j_private;
	orig_commit_cb = fx->journal->j_commit_callback;
	fx->journal->j_private = rec;
	fx->journal->j_commit_callback = record_commit_cb;
	fx->journal->j_fc_cleanup_callback = record_fc_cleanup_cb;

	/* Commit #1 (TID 11, 2 dirty blocks): verify j_fc_off reset & callbacks. */
	fx->journal->j_fc_off = 5;
	err1 = commit_n_blocks(fx, 10, 2, 0x10);
	KUNIT_ASSERT_TRUE(test,
			  jbd2_test_wait_commit_idle(fx->journal, 2 * HZ));

	KUNIT_EXPECT_EQ(test, err1, 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 11U);
	KUNIT_EXPECT_TRUE(test, wait_for_commit_stats(fx->journal, 1UL));
	spin_lock(&fx->journal->j_history_lock);
	stats = fx->journal->j_stats;
	spin_unlock(&fx->journal->j_history_lock);
	KUNIT_EXPECT_EQ(test, stats.ts_tid, 1UL);
	KUNIT_EXPECT_EQ(test, stats.run.rs_handle_count, 1U);
	KUNIT_EXPECT_EQ(test, stats.run.rs_blocks, 2U);
	KUNIT_EXPECT_EQ(test, stats.run.rs_blocks_logged, 4U);

	KUNIT_EXPECT_EQ(test, rec->commit_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, rec->last_commit_journal, fx->journal);
	KUNIT_EXPECT_EQ(test, rec->last_commit_tid, 11U);
	KUNIT_EXPECT_EQ(test, rec->last_commit_state, T_COMMIT_CALLBACK);
	KUNIT_EXPECT_TRUE(test, rec->saw_null_committing);
	KUNIT_EXPECT_EQ(test, rec->seq_in_commit_cb, 11U);

	KUNIT_EXPECT_EQ(test, rec->fc_cleanup_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, rec->last_fc_journal, fx->journal);
	KUNIT_EXPECT_EQ(test, rec->last_fc_full, 1);
	KUNIT_EXPECT_EQ(test, rec->last_fc_tid, 11U);

	/*
	 * Commit #2 (TID 12, 1 dirty block): seed j_average_commit_time to
	 * 40 s so the 3:1 EWMA update ((commit_time + 3 * avg) / 4) lands
	 * deterministically in [30 s, 40 s).
	 */
	write_lock(&fx->journal->j_state_lock);
	fx->journal->j_average_commit_time = 40000000000ULL;
	write_unlock(&fx->journal->j_state_lock);
	fx->journal->j_fc_off = 3;

	err2 = commit_n_blocks(fx, 12, 1, 0x20);
	KUNIT_ASSERT_TRUE(test,
			  jbd2_test_wait_commit_idle(fx->journal, 2 * HZ));

	/* Restore fixture callbacks before any assertions could exit. */
	fx->journal->j_commit_callback = orig_commit_cb;
	fx->journal->j_fc_cleanup_callback = NULL;
	fx->journal->j_private = orig_priv;

	KUNIT_EXPECT_EQ(test, err2, 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_off, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 12U);
	KUNIT_EXPECT_TRUE(test, wait_for_commit_stats(fx->journal, 2UL));
	spin_lock(&fx->journal->j_history_lock);
	stats = fx->journal->j_stats;
	spin_unlock(&fx->journal->j_history_lock);
	KUNIT_EXPECT_EQ(test, stats.ts_tid, 2UL);
	KUNIT_EXPECT_EQ(test, stats.run.rs_handle_count, 2U);
	KUNIT_EXPECT_EQ(test, stats.run.rs_blocks, 3U);
	KUNIT_EXPECT_EQ(test, stats.run.rs_blocks_logged, 7U);
	KUNIT_EXPECT_GE(test, fx->journal->j_average_commit_time,
			30000000000ULL);
	KUNIT_EXPECT_LT(test, fx->journal->j_average_commit_time,
			40000000000ULL);

	KUNIT_EXPECT_EQ(test, rec->commit_calls, 2U);
	KUNIT_EXPECT_EQ(test, rec->last_commit_tid, 12U);
	KUNIT_EXPECT_EQ(test, rec->fc_cleanup_calls, 2U);
	KUNIT_EXPECT_EQ(test, rec->last_fc_full, 1);
	KUNIT_EXPECT_EQ(test, rec->last_fc_tid, 12U);
}

/* -------------------------------------------------------------------------
 * 4. Error propagation & abort triggers
 */

struct write_err_case {
	const char *name;
	u64 fault_blk;
	bool expect_commit_written;
};

/*
 * After warm-up commit (65..67), the test transaction (1 revoke + 1 dirty
 * metadata block) uses blocks: 68=revoke, 69=descriptor, 70=shadow, 71=commit.
 */
static const struct write_err_case write_err_cases[] = {
	{ .name = "revoke_block", .fault_blk = 68, .expect_commit_written = false },
	{ .name = "descriptor_block", .fault_blk = 69, .expect_commit_written = false },
	{ .name = "metadata_shadow_block", .fault_blk = 70, .expect_commit_written = false },
	{ .name = "commit_block", .fault_blk = 71, .expect_commit_written = true },
};

static void write_err_case_desc(const struct write_err_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_write_err, write_err_cases, write_err_case_desc);

static void test_commit_write_error_aborts_journal(struct kunit *test)
{
	const struct write_err_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	handle_t *handle;
	u8 *buf;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Warm-up commit clears JBD2_FLUSHED and advances j_head to 68. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, 68UL);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 0xaa, 1024);

	handle = jbd2__journal_start(fx->journal, 1, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err)
		err = jbd2_journal_revoke(handle, 20, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_WRITE,
						  true, c->fault_blk,
						  c->fault_blk, 0,
						  BLK_STS_IOERR),
			0);

	err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, 3U);
	KUNIT_EXPECT_NULL(test, fx->journal->j_committing_transaction);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);

	/*
	 * Fixture teardown destroys the aborted journal and asserts
	 * bd_mapping->nrpages == 0, catching any leaked temporary bh ref.
	 */
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					     71, 0, true),
			c->expect_commit_written);
}

static void test_commit_flush_error_external_fs_dev(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	unsigned long start_head;
	tid_t tid;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	start_head = fx->journal->j_head;
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x55), 0);
	read_lock(&fx->journal->j_state_lock);
	tid = fx->journal->j_running_transaction ?
	      fx->journal->j_running_transaction->t_tid : 0;
	read_unlock(&fx->journal->j_state_lock);
	KUNIT_ASSERT_EQ(test, jbd2_trans_will_send_data_barrier(fx->journal,
								tid),
			1);

	jbd2_test_io_log_reset(fx->fs_disk);
	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_FLUSH,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);

	err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk, 0);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);

	/*
	 * Failing fs_dev FLUSH aborts in T_COMMIT_DFLUSH before submitting the
	 * commit block on j_dev, proving fs_dev FLUSH precedes the commit blk.
	 */
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
					       true),
			1U);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       start_head, 0, true));
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
						start_head + 2, 0, true));
}

static void test_commit_flush_error_async_j_dev(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	unsigned long start_head;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	start_head = fx->journal->j_head;
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x66), 0);

	jbd2_test_io_log_reset(fx->j_disk);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->j_disk, JBD2_IO_FLUSH,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);

	err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);

	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       start_head + 2, 0, true));
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_FLUSH, true),
			1U);
}

struct abort_trig_rec {
	struct jbd2_buffer_trigger_type trig;
	unsigned int calls;
	struct buffer_head *bhs[4];
};

static void record_abort_cb(struct jbd2_buffer_trigger_type *type,
			    struct buffer_head *bh)
{
	struct abort_trig_rec *rec =
		container_of(type, struct abort_trig_rec, trig);

	if (rec->calls < ARRAY_SIZE(rec->bhs))
		rec->bhs[rec->calls] = bh;
	rec->calls++;
}

static void test_commit_bmap_failure_descriptor_and_mid_descriptor(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_bmap_remap *remap;
	struct abort_trig_rec *trig_rec;
	struct buffer_head *bh0 = NULL, *bh1 = NULL;
	journal_superblock_t *disk_sb;
	handle_t *handle;
	u8 *buf;
	int err = 0, stop_err;

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	/* Subcase 1: j_bmap fails on the descriptor block (68). */
	trig_rec = kunit_kzalloc(test, sizeof(*trig_rec), GFP_KERNEL);
	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trig_rec);
	KUNIT_ASSERT_NOT_NULL(test, remap);
	trig_rec->trig.t_abort = record_abort_cb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, 68UL);

	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	memset(buf, 0x11, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, &bh0);
	if (!err)
		jbd2_journal_set_triggers(bh0, &trig_rec->trig);
	if (!err) {
		memset(buf, 0x22, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, &bh1);
		if (!err)
			jbd2_journal_set_triggers(bh1, &trig_rec->trig);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);

	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, 68, 1, 0, -EIO);
	jbd2_test_bmap_remap_install(fx, remap);

	jbd2_test_io_log_reset(fx->j_disk);
	err = jbd2_journal_force_commit(fx->journal);
	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;

	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, (int)be32_to_cpu(disk_sb->s_errno), -EIO);
	KUNIT_EXPECT_EQ(test, trig_rec->calls, 2U);
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
						68, 0, true));
	if (bh0 && buffer_jbd(bh0))
		jbd2_journal_set_triggers(bh0, NULL);
	if (bh1 && buffer_jbd(bh1))
		jbd2_journal_set_triggers(bh1, NULL);
	brelse(bh0);
	brelse(bh1);
	bh0 = NULL;
	bh1 = NULL;

	/*
	 * Subcase 2: j_bmap fails mid-descriptor on the 2nd metadata block
	 * (68=desc ok, 69=data0 ok, 70=data1 fails).
	 */
	trig_rec = kunit_kzalloc(test, sizeof(*trig_rec), GFP_KERNEL);
	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trig_rec);
	KUNIT_ASSERT_NOT_NULL(test, remap);
	trig_rec->trig.t_abort = record_abort_cb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_format(fx->j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, 68UL);

	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	memset(buf, 0x33, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, &bh0);
	if (!err)
		jbd2_journal_set_triggers(bh0, &trig_rec->trig);
	if (!err) {
		memset(buf, 0x44, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, &bh1);
		if (!err)
			jbd2_journal_set_triggers(bh1, &trig_rec->trig);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);

	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, 70, 1, 0, -EIO);
	jbd2_test_bmap_remap_install(fx, remap);

	jbd2_test_io_log_reset(fx->j_disk);
	err = jbd2_journal_force_commit(fx->journal);
	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;

	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);

	/* bh0 was already shadowed (68+69 written); only bh1 fired t_abort. */
	KUNIT_EXPECT_EQ(test, trig_rec->calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, trig_rec->bhs[0], bh1);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       68, 0, true));
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       69, 0, true));
	KUNIT_EXPECT_FALSE(test,
			   jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
						71, 0, true));

	if (bh0 && buffer_jbd(bh0))
		jbd2_journal_set_triggers(bh0, NULL);
	if (bh1 && buffer_jbd(bh1))
		jbd2_journal_set_triggers(bh1, NULL);
	brelse(bh0);
	brelse(bh1);
}

struct commit_bmap_fail_case {
	const char *name;
	u32 incompat;
};

static const struct commit_bmap_fail_case commit_bmap_fail_cases[] = {
	{
		.name = "sync",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
	},
	{
		.name = "async",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT,
	},
};

static void commit_bmap_fail_case_desc(const struct commit_bmap_fail_case *c,
				       char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_commit_bmap_fail, commit_bmap_fail_cases,
		  commit_bmap_fail_case_desc);

static void test_commit_bmap_failure_commit_block_negative_errno(struct kunit *test)
{
	const struct commit_bmap_fail_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_bmap_remap *remap;
	journal_superblock_t *disk_sb;
	int err;

	jbd2_test_known_bug(test,
			    "commit-block allocation failure aborts journal with errno +1 instead of negative errno");

	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap);

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Warm-up commit clears JBD2_FLUSHED and advances j_head to 68. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, 68UL);

	/* Next txn: 68=desc, 69=data, 70=commit -> fail j_bmap on block 70. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0xaa), 0);
	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, 70, 1, 0, -EIO);
	jbd2_test_bmap_remap_install(fx, remap);

	err = jbd2_journal_force_commit(fx->journal);
	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;

	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_LT(test, fx->journal->j_errno, 0);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_LT(test, (int)be32_to_cpu(disk_sb->s_errno), 0);
}

static void test_commit_abort_triggers_and_callback_completion(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct abort_trig_rec *live_rec, *frozen_rec;
	struct commit_cb_rec *cb_rec;
	struct jbd2_io_event *evs;
	struct buffer_head *bh0 = NULL, *bh1 = NULL, *bh2 = NULL;
	struct journal_head *jh2;
	void *orig_priv;
	void (*orig_commit_cb)(journal_t *journal, transaction_t *txn);
	handle_t *handle;
	char *frozen;
	u8 *buf;
	tid_t tid;
	unsigned int i, n;
	int err = 0, stop_err, wait_err;

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	live_rec = kunit_kzalloc(test, sizeof(*live_rec), GFP_KERNEL);
	frozen_rec = kunit_kzalloc(test, sizeof(*frozen_rec), GFP_KERNEL);
	cb_rec = kunit_kzalloc(test, sizeof(*cb_rec), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, live_rec);
	KUNIT_ASSERT_NOT_NULL(test, frozen_rec);
	KUNIT_ASSERT_NOT_NULL(test, cb_rec);

	live_rec->trig.t_abort = record_abort_cb;
	frozen_rec->trig.t_abort = record_abort_cb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Warm-up commit (TID 2) clears JBD2_FLUSHED and advances head to 68. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 1, 0x01), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_ASSERT_EQ(test, fx->journal->j_head, 68UL);

	/* Dirty 3 buffers in TID 3 with triggers attached. */
	handle = jbd2_journal_start(fx->journal, 3);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = handle->h_transaction->t_tid;

	memset(buf, 0x10, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, &bh0);
	if (!err)
		jbd2_journal_set_triggers(bh0, &live_rec->trig);
	if (!err) {
		memset(buf, 0x20, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, &bh1);
		if (!err)
			jbd2_journal_set_triggers(bh1, &live_rec->trig);
	}
	if (!err) {
		memset(buf, 0x30, 1024);
		err = journal_dirty_buf(fx, handle, 12, buf, &bh2);
		if (!err)
			jbd2_journal_set_triggers(bh2, &live_rec->trig);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, stop_err, 0);

	/* Give bh2 frozen data + frozen triggers before aborting. */
	frozen = kmalloc(1024, GFP_KERNEL);
	KUNIT_EXPECT_NOT_NULL(test, frozen);
	if (!err && !stop_err && bh2 && frozen) {
		memcpy(frozen, bh2->b_data, 1024);
		jh2 = jbd2_journal_grab_journal_head(bh2);
		KUNIT_EXPECT_NOT_NULL(test, jh2);
		if (jh2) {
			spin_lock(&jh2->b_state_lock);
			jh2->b_frozen_data = frozen;
			jh2->b_frozen_triggers = &frozen_rec->trig;
			spin_unlock(&jh2->b_state_lock);
			jbd2_journal_put_journal_head(jh2);
			frozen = NULL;
		}
	}
	kfree(frozen);

	orig_priv = fx->journal->j_private;
	orig_commit_cb = fx->journal->j_commit_callback;
	fx->journal->j_private = cb_rec;
	fx->journal->j_commit_callback = record_commit_cb;
	fx->journal->j_fc_cleanup_callback = record_fc_cleanup_cb;

	jbd2_test_io_log_reset(fx->j_disk);
	jbd2_journal_abort(fx->journal, -EIO);
	wait_err = jbd2_log_wait_commit(fx->journal, tid);
	if (!jbd2_test_wait_commit_idle(fx->journal, 2 * HZ)) {
		brelse(bh0);
		brelse(bh1);
		brelse(bh2);
		KUNIT_FAIL_AND_ABORT(test,
				     "commit did not reach idle after abort");
	}

	fx->journal->j_commit_callback = orig_commit_cb;
	fx->journal->j_fc_cleanup_callback = NULL;
	fx->journal->j_private = orig_priv;

	/* Waiters get -EIO; j_commit_sequence advances and callbacks run. */
	KUNIT_EXPECT_EQ(test, wait_err, -EIO);
	KUNIT_EXPECT_EQ(test, fx->journal->j_commit_sequence, tid);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);

	/* bh0 and bh1 ran live_rec->trig; bh2 ran frozen_rec->trig. */
	KUNIT_EXPECT_EQ(test, live_rec->calls, 2U);
	KUNIT_EXPECT_EQ(test, frozen_rec->calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, frozen_rec->bhs[0], bh2);

	KUNIT_EXPECT_EQ(test, cb_rec->commit_calls, 1U);
	KUNIT_EXPECT_EQ(test, cb_rec->last_commit_tid, tid);
	KUNIT_EXPECT_EQ(test, cb_rec->fc_cleanup_calls, 1U);
	KUNIT_EXPECT_EQ(test, cb_rec->last_fc_full, 1);
	KUNIT_EXPECT_EQ(test, cb_rec->last_fc_tid, tid);

	if (bh0) {
		KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh0));
		KUNIT_EXPECT_FALSE(test, buffer_jbd(bh0));
		if (buffer_jbd(bh0))
			jbd2_journal_set_triggers(bh0, NULL);
		brelse(bh0);
	}
	if (bh1) {
		KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh1));
		KUNIT_EXPECT_FALSE(test, buffer_jbd(bh1));
		if (buffer_jbd(bh1))
			jbd2_journal_set_triggers(bh1, NULL);
		brelse(bh1);
	}
	if (bh2) {
		KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh2));
		KUNIT_EXPECT_FALSE(test, buffer_jbd(bh2));
		if (buffer_jbd(bh2))
			jbd2_journal_set_triggers(bh2, NULL);
		brelse(bh2);
	}

	/* No descriptor, data, or commit block written into the log area. */
	collect_tracked_io(test, fx->j_disk, &evs, &n);
	for (i = 0; i < n; i++) {
		if (evs[i].op == JBD2_IO_WRITE)
			KUNIT_EXPECT_LT(test, evs[i].blocknr,
					(u64)JBD2_TEST_SINGLE_JFIRST);
	}
}

/* -------------------------------------------------------------------------
 * 5. Commit-then-recover integration
 */

struct commit_recover_case {
	const char *name;
	u32 compat;
	u32 incompat;
};

static const struct commit_recover_case commit_recover_cases[] = {
	{
		.name = "none",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE,
	},
	{
		.name = "v1",
		.compat = JBD2_FEATURE_COMPAT_CHECKSUM,
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE,
	},
	{
		.name = "v2",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
	},
	{
		.name = "v3",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
	},
	{
		.name = "v1_async",
		.compat = JBD2_FEATURE_COMPAT_CHECKSUM,
		.incompat = JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
	},
	{
		.name = "v2_async",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
	},
	{
		.name = "v3_async",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
	},
};

static void commit_recover_case_desc(const struct commit_recover_case *c,
				     char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_commit_recover, commit_recover_cases,
		  commit_recover_case_desc);

static void test_commit_then_recover_single_txn(struct kunit *test)
{
	const struct commit_recover_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	handle_t *handle;
	u8 *normal_buf, *magic_buf, *snap, *blk;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_feature_compat = c->compat;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	normal_buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	magic_buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, normal_buf);
	KUNIT_ASSERT_NOT_NULL(test, magic_buf);

	memset(normal_buf, 0x5a, 1024);
	normal_buf[0] = 0x12;
	normal_buf[1] = 0x34;
	normal_buf[1023] = 0x9a;

	memset(magic_buf, 0x6b, 1024);
	*((__be32 *)magic_buf) = cpu_to_be32(JBD2_MAGIC_NUMBER);

	handle = jbd2_journal_start(fx->journal, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	err = journal_dirty_buf(fx, handle, 10, normal_buf, NULL);
	if (!err)
		err = journal_dirty_buf(fx, handle, 11, magic_buf, NULL);
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Snapshot before checkpointing: home FS blocks are still zeroed. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	snap = jbd2_test_snapshot(test, fx->j_disk);

	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	blk = jbd2_test_block(fx->fs_disk, 10);
	KUNIT_EXPECT_EQ(test, memcmp(blk, normal_buf, 1024), 0);

	blk = jbd2_test_block(fx->fs_disk, 11);
	KUNIT_EXPECT_EQ(test, memcmp(blk, magic_buf, 1024), 0);

	/* Committed TID 11 -> end_transaction 12 -> next sequence 13. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
}

static void test_commit_then_recover_multi_txn_with_escape_and_revoke(struct kunit *test)
{
	const struct commit_recover_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct buffer_head *bh_rev11 = NULL, *bh_rev13 = NULL;
	handle_t *handle;
	u8 *buf, *magic_buf, *snap, *blk;
	int err = 0, stop_err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 20;
	p.s_feature_compat = c->compat;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	memcpy(fx->journal->j_uuid, p.uuid, sizeof(fx->journal->j_uuid));
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	magic_buf = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, magic_buf);

	memset(magic_buf, 0x33, 1024);
	*((__be32 *)magic_buf) = cpu_to_be32(JBD2_MAGIC_NUMBER);

	/*
	 * Tx 21:
	 *  - blk 10: 0x11 (overwritten in Tx 22)
	 *  - blk 11: 0x22 (revoked in Tx 22 -> must stay 0x00)
	 *  - blk 12: escaped magic block (recovered intact)
	 *  - blk 13: 0x55 (revoked in Tx 22, re-logged in Tx 23 -> 0x66)
	 */
	handle = jbd2_journal_start(fx->journal, 4);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	memset(buf, 0x11, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err) {
		memset(buf, 0x22, 1024);
		err = journal_dirty_buf(fx, handle, 11, buf, NULL);
	}
	if (!err)
		err = journal_dirty_buf(fx, handle, 12, magic_buf, NULL);
	if (!err) {
		memset(buf, 0x55, 1024);
		err = journal_dirty_buf(fx, handle, 13, buf, NULL);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Tx 22: overwrite blk 10 -> 0x44, revoke blk 11 and blk 13. */
	handle = jbd2__journal_start(fx->journal, 1, 0, 2, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	memset(buf, 0x44, 1024);
	err = journal_dirty_buf(fx, handle, 10, buf, NULL);
	if (!err) {
		bh_rev11 = __getblk(fx->fs_disk->bdev, 11, 1024);
		if (!bh_rev11)
			err = -ENOMEM;
		else
			err = jbd2_journal_revoke(handle, 11, bh_rev11);
	}
	if (!err) {
		bh_rev13 = __getblk(fx->fs_disk->bdev, 13, 1024);
		if (!bh_rev13)
			err = -ENOMEM;
		else
			err = jbd2_journal_revoke(handle, 13, bh_rev13);
	}
	stop_err = jbd2_journal_stop(handle);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, stop_err, 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Tx 23: re-log blk 13 -> 0x66 (newer than Tx 22 revoke). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 13, 0x66), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Snapshot before checkpointing and replay on crash recovery. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x00);
	snap = jbd2_test_snapshot(test, fx->j_disk);

	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	blk = jbd2_test_block(fx->fs_disk, 10);
	KUNIT_EXPECT_EQ(test, blk[0], (u8)0x44);
	KUNIT_EXPECT_EQ(test, blk[1023], (u8)0x44);

	blk = jbd2_test_block(fx->fs_disk, 11);
	KUNIT_EXPECT_EQ(test, blk[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, blk[1023], (u8)0x00);

	blk = jbd2_test_block(fx->fs_disk, 12);
	KUNIT_EXPECT_EQ(test, memcmp(blk, magic_buf, 1024), 0);

	blk = jbd2_test_block(fx->fs_disk, 13);
	KUNIT_EXPECT_EQ(test, blk[0], (u8)0x66);
	KUNIT_EXPECT_EQ(test, blk[1023], (u8)0x66);

	/* Last committed TID 23 -> end_transaction 24 -> next sequence 25. */
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 25U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
}

/* Phase 8: concurrency ([2nd-thread], [pause-gate]) and [anon-sb] tests. */

static int c_p8_worker_force_commit_fn(void *arg)
{
	return jbd2_journal_force_commit(arg);
}

struct c_p8_ordered_inode {
	struct jbd2_inode jinode;
	unsigned int submit_calls;
	unsigned int finish_calls;
	bool submit_saw_commit_running;
	bool finish_saw_commit_running;
	int submit_ret;
	int finish_ret;
};

static int c_p8_submit_cb(struct jbd2_inode *jinode)
{
	struct c_p8_ordered_inode *oi =
		container_of(jinode, struct c_p8_ordered_inode, jinode);

	oi->submit_calls++;
	if (READ_ONCE(jinode->i_flags) & JI_COMMIT_RUNNING)
		oi->submit_saw_commit_running = true;
	return oi->submit_ret;
}

static int c_p8_finish_cb(struct jbd2_inode *jinode)
{
	struct c_p8_ordered_inode *oi =
		container_of(jinode, struct c_p8_ordered_inode, jinode);

	oi->finish_calls++;
	if (READ_ONCE(jinode->i_flags) & JI_COMMIT_RUNNING)
		oi->finish_saw_commit_running = true;
	return oi->finish_ret;
}

static void test_commit_freed_file_mapping_vs_blockdev_buffer(
		struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *data_inode, *gate_inode;
	struct jbd2_inode *gate_ji;
	struct folio *folio;
	struct buffer_head *file_bh, *bdev_bh;
	struct jbd2_test_worker *w;
	handle_t *h;
	u64 bdev_blk;

	fs_disk = jbd2_test_disk_create(test, 1024,
					JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	j_disk = jbd2_test_disk_create(test, 1024,
				       JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	asb = jbd2_test_anon_sb_create(test, fs_disk);
	data_inode = jbd2_test_create_data_inode(test, asb, PAGE_SIZE);
	gate_inode = jbd2_test_create_data_inode(test, asb, PAGE_SIZE);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk,
					    JBD2_TEST_SEP_SB_BLK,
					    JBD2_TEST_SEP_JMAXLEN);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	gate_ji = jbd2_test_fx_zalloc(fx, sizeof(*gate_ji));
	jbd2_journal_init_jbd_inode(gate_ji, gate_inode);

	/* File-mapping buffer (!sb_is_blkdev_sb) with Mapped, New, and Req set. */
	folio = jbd2_test_folio_create(test, data_inode, 0, 0, 1024,
				       fs_disk->bdev);
	bdev_blk = folio_size(folio) / 1024 + 8;
	file_bh = folio_buffers(folio);
	set_buffer_new(file_bh);
	set_buffer_req(file_bh);
	folio_unlock(folio);

	/* Blockdev buffer (sb_is_blkdev_sb) at a distinct block on fs_disk. */
	bdev_bh = __getblk(fs_disk->bdev, bdev_blk, 1024);
	if (!bdev_bh) {
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}
	set_buffer_uptodate(bdev_bh);
	set_buffer_new(bdev_bh);
	set_buffer_req(bdev_bh);

	/* Dirty both in T1 and pause T1 in T_FLUSH. */
	h = jbd2_journal_start(fx->journal, 2);
	if (IS_ERR(h)) {
		KUNIT_FAIL(test, "jbd2_journal_start(T1) failed: %ld",
			   PTR_ERR(h));
		goto out_put;
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, file_bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, file_bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, bdev_bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, bdev_bh), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_write(h, gate_ji, 0,
							PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	jbd2_test_cb_gate_arm(&fx->submit_data_gate);
	w = jbd2_test_worker_start(test, fx, c_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx->submit_data_gate,
						     2 * HZ));

	/*
	 * While j_running_transaction == NULL, full-invalidate folio so file_bh
	 * gets BH_Freed with b_next_transaction == NULL.
	 */
	folio_lock(folio);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_invalidate_folio(fx->journal, folio, 0,
						      folio_size(folio)),
			0);
	folio_unlock(folio);

	/*
	 * Forget bdev_bh in T2: sets BH_Freed and b_next_transaction = T2.
	 * T1 refiles bdev_bh to T2's BJ_Forget with BH_Freed still set, then
	 * committing T2 runs commit phase 6 with BH_Freed && !b_next_transaction.
	 */
	h = jbd2_journal_start(fx->journal, 1);
	if (!IS_ERR(h)) {
		get_bh(bdev_bh);
		KUNIT_EXPECT_EQ(test, jbd2_journal_forget(h, bdev_bh), 0);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	} else {
		KUNIT_FAIL(test, "jbd2_journal_start(T2) failed: %ld",
			   PTR_ERR(h));
	}

	jbd2_test_cb_gate_release(&fx->submit_data_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/* File-mapping buffer had Mapped/New/Req/Freed cleared and b_bdev = NULL. */
	KUNIT_EXPECT_FALSE(test, buffer_freed(file_bh));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(file_bh));
	KUNIT_EXPECT_FALSE(test, buffer_mapped(file_bh));
	KUNIT_EXPECT_FALSE(test, buffer_new(file_bh));
	KUNIT_EXPECT_FALSE(test, buffer_req(file_bh));
	KUNIT_EXPECT_NULL(test, file_bh->b_bdev);

	/* Commit T2 so bdev_bh hits BH_Freed && !b_next_transaction on commit. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_FALSE(test, buffer_freed(bdev_bh));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bdev_bh));
	KUNIT_EXPECT_TRUE(test, buffer_mapped(bdev_bh));
	KUNIT_EXPECT_PTR_EQ(test, bdev_bh->b_bdev, fs_disk->bdev);

	jbd2_journal_release_jbd_inode(fx->journal, gate_ji);
out_put:
	brelse(bdev_bh);
	folio_put(folio);
}

static void test_commit_freed_truncated_folio_releases_buffers(
		struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *data_inode, *gate_inode;
	struct jbd2_inode *gate_ji;
	struct folio *folio;
	struct buffer_head *file_bh;
	struct jbd2_test_worker *w;
	handle_t *h;

	fs_disk = jbd2_test_disk_create(test, 1024,
					JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	j_disk = jbd2_test_disk_create(test, 1024,
				       JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	asb = jbd2_test_anon_sb_create(test, fs_disk);
	data_inode = jbd2_test_create_data_inode(test, asb, PAGE_SIZE);
	gate_inode = jbd2_test_create_data_inode(test, asb, PAGE_SIZE);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk,
					    JBD2_TEST_SEP_SB_BLK,
					    JBD2_TEST_SEP_JMAXLEN);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	gate_ji = jbd2_test_fx_zalloc(fx, sizeof(*gate_ji));
	jbd2_journal_init_jbd_inode(gate_ji, gate_inode);

	folio = jbd2_test_folio_create(test, data_inode, 0, 0, 1024,
				       fs_disk->bdev);
	file_bh = folio_buffers(folio);
	folio_unlock(folio);

	h = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(h)) {
		KUNIT_FAIL(test, "jbd2_journal_start(T1) failed: %ld",
			   PTR_ERR(h));
		goto out_put;
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(h, file_bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(h, file_bh), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_write(h, gate_ji, 0,
							PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	jbd2_test_cb_gate_arm(&fx->submit_data_gate);
	w = jbd2_test_worker_start(test, fx, c_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx->submit_data_gate,
						     2 * HZ));

	/*
	 * Invalidate folio while committing (sets BH_Freed, keeps buffers
	 * pinned), then detach folio from the page cache via truncate so
	 * folio->mapping == NULL when commit phase 6 calls release_buffer_page().
	 */
	folio_lock(folio);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_invalidate_folio(fx->journal, folio, 0,
						      folio_size(folio)),
			0);
	folio_unlock(folio);
	truncate_inode_pages(data_inode->i_mapping, 0);

	KUNIT_EXPECT_NULL(test, folio->mapping);
	KUNIT_EXPECT_NOT_NULL(test, folio_buffers(folio));

	jbd2_test_cb_gate_release(&fx->submit_data_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/* release_buffer_page() stripped all buffers from the truncated folio. */
	KUNIT_EXPECT_NULL(test, folio_buffers(folio));

	jbd2_journal_release_jbd_inode(fx->journal, gate_ji);
out_put:
	folio_put(folio);
}

static void test_commit_ordered_data_helpers(struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *inode;
	struct folio *folio;
	struct jbd2_inode ji;
	unsigned long flags;
	unsigned int calls;
	loff_t last_start, last_end;

	fs_disk = jbd2_test_disk_create(test, 1024,
					JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	j_disk = jbd2_test_disk_create(test, 1024,
				       JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	asb = jbd2_test_anon_sb_create(test, fs_disk);
	inode = jbd2_test_create_data_inode(test, asb, 8 * PAGE_SIZE);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk,
					    JBD2_TEST_SEP_SB_BLK,
					    JBD2_TEST_SEP_JMAXLEN);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Mark a folio dirty inside [1, 4) so filemap_fdatawrite_range() runs. */
	folio = jbd2_test_folio_create(test, inode, 1, 0, 1024, fs_disk->bdev);
	folio_mark_dirty(folio);
	folio_unlock(folio);

	/* 1. jbd2_submit_inode_data() edge cases and exact byte-range writeout. */
	KUNIT_EXPECT_EQ(test, jbd2_submit_inode_data(fx->journal, NULL), 0);

	jbd2_journal_init_jbd_inode(&ji, inode);
	ji.i_flags = JI_WAIT_DATA;
	ji.i_dirty_start_page = 1;
	ji.i_dirty_end_page = 4;
	KUNIT_EXPECT_EQ(test, jbd2_submit_inode_data(fx->journal, &ji), 0);
	spin_lock_irqsave(&asb->wp_rec.lock, flags);
	calls = asb->wp_rec.calls;
	spin_unlock_irqrestore(&asb->wp_rec.lock, flags);
	KUNIT_EXPECT_EQ(test, calls, 0U);

	/* Empty range (start_page >= end_page) skips writepages. */
	ji.i_flags = JI_WRITE_DATA;
	ji.i_dirty_start_page = 3;
	ji.i_dirty_end_page = 3;
	KUNIT_EXPECT_EQ(test, jbd2_submit_inode_data(fx->journal, &ji), 0);
	spin_lock_irqsave(&asb->wp_rec.lock, flags);
	calls = asb->wp_rec.calls;
	spin_unlock_irqrestore(&asb->wp_rec.lock, flags);
	KUNIT_EXPECT_EQ(test, calls, 0U);

	/* Valid range [1, 4) -> bytes [1 << PAGE_SHIFT, (4 << PAGE_SHIFT) - 1]. */
	ji.i_dirty_start_page = 1;
	ji.i_dirty_end_page = 4;
	KUNIT_EXPECT_EQ(test, jbd2_submit_inode_data(fx->journal, &ji), 0);
	spin_lock_irqsave(&asb->wp_rec.lock, flags);
	calls = asb->wp_rec.calls;
	last_start = asb->wp_rec.last_start;
	last_end = asb->wp_rec.last_end;
	spin_unlock_irqrestore(&asb->wp_rec.lock, flags);
	KUNIT_EXPECT_EQ(test, calls, 1U);
	KUNIT_EXPECT_EQ(test, last_start, (loff_t)1 << PAGE_SHIFT);
	KUNIT_EXPECT_EQ(test, last_end, ((loff_t)4 << PAGE_SHIFT) - 1);

	/* 2. jbd2_wait_inode_data() and jbd2_journal_finish_inode_data_buffers(). */
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, NULL), 0);

	/* Clean mapping with valid range returns 0. */
	ji.i_flags = JI_WAIT_DATA;
	ji.i_dirty_start_page = 1;
	ji.i_dirty_end_page = 4;
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_finish_inode_data_buffers(&ji), 0);

	/* Record AS_EIO on the mapping to distinguish early returns from wait. */
	mapping_set_error(inode->i_mapping, -EIO);

	/* Missing JI_WAIT_DATA returns 0 even with AS_EIO set. */
	ji.i_flags = JI_WRITE_DATA;
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), 0);

	/* NULL i_vfs_inode returns 0. */
	ji.i_flags = JI_WAIT_DATA;
	ji.i_vfs_inode = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), 0);
	ji.i_vfs_inode = inode;

	/* Empty range (start_page == end_page and start_page > end_page) -> 0. */
	ji.i_dirty_start_page = 2;
	ji.i_dirty_end_page = 2;
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_finish_inode_data_buffers(&ji), 0);

	ji.i_dirty_start_page = 5;
	ji.i_dirty_end_page = 2;
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_finish_inode_data_buffers(&ji), 0);

	/* Non-empty range propagates AS_EIO and keeps error for subsequent waits. */
	ji.i_dirty_start_page = 0;
	ji.i_dirty_end_page = 2;
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_journal_finish_inode_data_buffers(&ji),
			-EIO);
	KUNIT_EXPECT_EQ(test, jbd2_wait_inode_data(fx->journal, &ji), -EIO);

	folio_put(folio);
}

static void test_commit_ordered_data_callbacks_refile_and_errors(
		struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *inode_a, *inode_b, *err_inode;
	struct folio *folio_err;
	struct c_p8_ordered_inode *oi_both, *oi_wait;
	struct jbd2_inode *ji_refile, *ji_detach, *ji_err;
	struct jbd2_test_worker *w;
	transaction_t *t2 = NULL;
	handle_t *h;
	unsigned long flags;

	fs_disk = jbd2_test_disk_create(test, 1024,
					JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	j_disk = jbd2_test_disk_create(test, 1024,
				       JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	asb = jbd2_test_anon_sb_create(test, fs_disk);
	inode_a = jbd2_test_create_data_inode(test, asb, 4 * PAGE_SIZE);
	inode_b = jbd2_test_create_data_inode(test, asb, 4 * PAGE_SIZE);
	err_inode = jbd2_test_create_data_inode(test, asb, 4 * PAGE_SIZE);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk,
					    JBD2_TEST_SEP_SB_BLK,
					    JBD2_TEST_SEP_JMAXLEN);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/*
	 * 1. JI_COMMIT_RUNNING is set during submit and finish callbacks and
	 * cleared afterwards; JI_WAIT_DATA-only inode skips submit callback.
	 */
	oi_both = jbd2_test_fx_zalloc(fx, sizeof(*oi_both));
	oi_wait = jbd2_test_fx_zalloc(fx, sizeof(*oi_wait));
	ji_refile = jbd2_test_fx_zalloc(fx, sizeof(*ji_refile));
	ji_detach = jbd2_test_fx_zalloc(fx, sizeof(*ji_detach));
	ji_err = jbd2_test_fx_zalloc(fx, sizeof(*ji_err));
	jbd2_journal_init_jbd_inode(&oi_both->jinode, inode_a);
	jbd2_journal_init_jbd_inode(&oi_wait->jinode, inode_b);

	h = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	fx->journal->j_submit_inode_data_buffers = c_p8_submit_cb;
	fx->journal->j_finish_inode_data_buffers = c_p8_finish_cb;
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_write(h, &oi_both->jinode,
							0, PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_wait(h, &oi_wait->jinode,
						       0, PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, oi_both->submit_calls, 1U);
	KUNIT_EXPECT_TRUE(test, oi_both->submit_saw_commit_running);
	KUNIT_EXPECT_EQ(test, oi_both->finish_calls, 1U);
	KUNIT_EXPECT_TRUE(test, oi_both->finish_saw_commit_running);

	KUNIT_EXPECT_EQ(test, oi_wait->submit_calls, 0U);
	KUNIT_EXPECT_EQ(test, oi_wait->finish_calls, 1U);
	KUNIT_EXPECT_TRUE(test, oi_wait->finish_saw_commit_running);

	KUNIT_EXPECT_EQ(test, oi_both->jinode.i_flags & JI_COMMIT_RUNNING, 0UL);
	KUNIT_EXPECT_EQ(test, oi_wait->jinode.i_flags & JI_COMMIT_RUNNING, 0UL);
	KUNIT_EXPECT_NULL(test, oi_both->jinode.i_transaction);
	KUNIT_EXPECT_NULL(test, oi_wait->jinode.i_transaction);
	jbd2_journal_release_jbd_inode(fx->journal, &oi_both->jinode);
	jbd2_journal_release_jbd_inode(fx->journal, &oi_wait->jinode);

	/* Restore default callbacks for the remaining subcases. */
	fx->journal->j_submit_inode_data_buffers =
		jbd2_test_default_submit_inode_data;
	fx->journal->j_finish_inode_data_buffers =
		jbd2_journal_finish_inode_data_buffers;

	/*
	 * 2. During commit, inode with i_next_transaction refiles to T2 with
	 * dirty range intact, while detached inode clears its dirty range.
	 */
	jbd2_journal_init_jbd_inode(ji_refile, inode_a);
	jbd2_journal_init_jbd_inode(ji_detach, inode_b);

	h = jbd2_journal_start(fx->journal, 1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h));
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_write(h, ji_refile,
							PAGE_SIZE, PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_write(h, ji_detach,
							PAGE_SIZE, PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);

	jbd2_test_cb_gate_arm(&fx->submit_data_gate);
	w = jbd2_test_worker_start(test, fx, c_p8_worker_force_commit_fn,
				   fx->journal);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_cb_gate_wait_hit(&fx->submit_data_gate,
						     2 * HZ));

	h = jbd2_journal_start(fx->journal, 1);
	if (!IS_ERR(h)) {
		t2 = h->h_transaction;
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_inode_ranged_write(h, ji_refile,
								2 * PAGE_SIZE,
								PAGE_SIZE),
				0);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	} else {
		KUNIT_FAIL(test, "jbd2_journal_start(T2) failed: %ld",
			   PTR_ERR(h));
	}

	jbd2_test_cb_gate_release(&fx->submit_data_gate);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	KUNIT_EXPECT_PTR_EQ(test, ji_refile->i_transaction, t2);
	KUNIT_EXPECT_NULL(test, ji_refile->i_next_transaction);
	KUNIT_EXPECT_EQ(test, ji_refile->i_dirty_start_page, (pgoff_t)1);
	KUNIT_EXPECT_EQ(test, ji_refile->i_dirty_end_page, (pgoff_t)3);

	KUNIT_EXPECT_NULL(test, ji_detach->i_transaction);
	KUNIT_EXPECT_NULL(test, ji_detach->i_next_transaction);
	KUNIT_EXPECT_EQ(test, ji_detach->i_dirty_start_page, (pgoff_t)0);
	KUNIT_EXPECT_EQ(test, ji_detach->i_dirty_end_page, (pgoff_t)0);

	/* Finish T2 so ji_refile detaches cleanly. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_NULL(test, ji_refile->i_transaction);
	jbd2_journal_release_jbd_inode(fx->journal, ji_refile);
	jbd2_journal_release_jbd_inode(fx->journal, ji_detach);

	/*
	 * 3. Finish-data callback error (AS_EIO) logs a warning without
	 * aborting the journal.
	 */
	folio_err = jbd2_test_folio_create(test, err_inode, 0, 0, 1024,
					   fs_disk->bdev);
	folio_mark_dirty(folio_err);
	folio_unlock(folio_err);

	jbd2_journal_init_jbd_inode(ji_err, err_inode);
	mapping_set_error(err_inode->i_mapping, -EIO);

	h = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(h)) {
		folio_put(folio_err);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(h));
	}
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_inode_ranged_wait(h, ji_err, 0,
						       PAGE_SIZE),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, 0);

	/* 4. Submit-data callback error aborts the journal with -EIO. */
	spin_lock_irqsave(&asb->wp_rec.lock, flags);
	asb->wp_rec.inject_err = -EIO;
	spin_unlock_irqrestore(&asb->wp_rec.lock, flags);

	h = jbd2_journal_start(fx->journal, 1);
	if (!IS_ERR(h)) {
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_inode_ranged_write(h, ji_err, 0,
								PAGE_SIZE),
				0);
		KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
		KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal),
				-EIO);
	} else {
		KUNIT_FAIL(test, "jbd2_journal_start failed: %ld", PTR_ERR(h));
	}

	spin_lock_irqsave(&asb->wp_rec.lock, flags);
	asb->wp_rec.inject_err = 0;
	spin_unlock_irqrestore(&asb->wp_rec.lock, flags);

	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);

	jbd2_journal_release_jbd_inode(fx->journal, ji_err);
	folio_put(folio_err);
}

static struct kunit_case jbd2_commit_test_cases[] = {
	/* 1. On-disk layout & checksum formats */
	KUNIT_CASE(test_commit_single_buffer_layout),
	KUNIT_CASE(test_commit_multi_buffer_tags),
	KUNIT_CASE(test_commit_escaped_magic_block),
	KUNIT_CASE_PARAM(test_commit_descriptor_capacity_boundary,
			 jbd2_desc_cap_gen_params),
	KUNIT_CASE(test_commit_wbufsize_batch_split),
	KUNIT_CASE_PARAM(test_commit_64bit_sparse_tag,
			 jbd2_sparse_64bit_gen_params),
	KUNIT_CASE(test_commit_revoke_before_metadata_and_revoke_only),
	KUNIT_CASE(test_commit_empty_transaction),
	KUNIT_CASE_PARAM(test_commit_log_wraparound_boundaries,
			 jbd2_log_wrap_gen_params),
	KUNIT_CASE(test_commit_tid_wraparound),
	KUNIT_CASE_PARAM(test_commit_checksum_formats,
			 jbd2_csum_format_gen_params),
	KUNIT_CASE(test_commit_checksum_depends_on_uuid),

	/* 2. Commit record & barrier ordering */
	KUNIT_CASE(test_commit_barrier_sync),
	KUNIT_CASE(test_commit_barrier_async),
	KUNIT_CASE_PARAM(test_commit_no_barrier, jbd2_no_barrier_gen_params),
	KUNIT_CASE(test_commit_external_journal_fs_dev_flush),

	/* 3. Phase transitions & buffer lists */
	KUNIT_CASE(test_commit_clears_flushed_and_updates_sb),
	KUNIT_CASE(test_commit_discards_reserved_buffers_and_unused_undo),
	KUNIT_CASE(test_commit_checkpoint_dirty_and_clean_release),
	KUNIT_CASE(test_commit_frozen_and_committed_data_rotation),
	KUNIT_CASE(test_commit_undo_escaped_magic_no_stale_committed_data),
	KUNIT_CASE(test_commit_recommit_moves_checkpoint_and_drops_empty_old_txn),
	KUNIT_CASE(test_commit_tail_update_threshold_and_wrap),
	KUNIT_CASE(test_commit_callbacks_stats_and_fc_off_reset),

	/* 4. Error propagation & abort triggers */
	KUNIT_CASE_PARAM(test_commit_write_error_aborts_journal,
			 jbd2_write_err_gen_params),
	KUNIT_CASE(test_commit_flush_error_external_fs_dev),
	KUNIT_CASE(test_commit_flush_error_async_j_dev),
	KUNIT_CASE(test_commit_bmap_failure_descriptor_and_mid_descriptor),
	KUNIT_CASE_PARAM(test_commit_bmap_failure_commit_block_negative_errno,
			 jbd2_commit_bmap_fail_gen_params),
	KUNIT_CASE(test_commit_abort_triggers_and_callback_completion),

	/* 5. Commit-then-recover integration */
	KUNIT_CASE_PARAM(test_commit_then_recover_single_txn,
			 jbd2_commit_recover_gen_params),
	KUNIT_CASE_PARAM(test_commit_then_recover_multi_txn_with_escape_and_revoke,
			 jbd2_commit_recover_gen_params),
	/* Phase 8: concurrency and anon-sb tests. */
	KUNIT_CASE(test_commit_freed_file_mapping_vs_blockdev_buffer),
	KUNIT_CASE(test_commit_freed_truncated_folio_releases_buffers),
	KUNIT_CASE(test_commit_ordered_data_helpers),
	KUNIT_CASE(test_commit_ordered_data_callbacks_refile_and_errors),
	{}
};

static struct kunit_suite jbd2_commit_test_suite = {
	.name = "jbd2_commit_test",
	.test_cases = jbd2_commit_test_cases,
};

kunit_test_suites(&jbd2_commit_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/commit.c");
MODULE_LICENSE("GPL");
