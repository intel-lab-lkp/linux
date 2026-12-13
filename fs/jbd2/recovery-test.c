// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/recovery.c.
 */

#include <kunit/test.h>
#include <linux/jbd2.h>
#include <linux/module.h>
#include <linux/string.h>

#include "jbd2-test-lib.h"

struct csum_async_case {
	const char *name;
	u32 incompat;
};

static const struct csum_async_case csum_async_cases[] = {
	{
		.name = "csum_v2_async",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT,
	},
	{
		.name = "csum_v3_async",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT,
	},
};

static void csum_async_case_desc(const struct csum_async_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_csum_async, csum_async_cases, csum_async_case_desc);

/*
 * Under CSUM_V2/CSUM_V3 + ASYNC_COMMIT, a corrupt commit block on Tx N
 * followed by a valid commit block on Tx N+1 must report journal corruption
 * (-EFSCORRUPTED, j_failed_commit == N) and must not replay Tx N or Tx N+1.
 */
static void test_recovery_async_corrupt_then_valid(struct kunit *test)
{
	const struct csum_async_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	data10 = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	data11 = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data10);
	KUNIT_ASSERT_NOT_NULL(test, data11);
	memset(data10, 0xaa, JBD2_TEST_DEFAULT_BLKSIZE);
	memset(data11, 0xbb, JBD2_TEST_DEFAULT_BLKSIZE);

	tag10.blocknr = 10;
	tag10.flags = 0;
	tag10.data = data10;
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, true);

	tag11.blocknr = 11;
	tag11.flags = 0;
	tag11.data = data11;
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 10U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

/*
 * Under CSUM_V2/CSUM_V3 + ASYNC_COMMIT, two consecutive corrupt commit blocks
 * (Tx N and Tx N+1) must report corruption on Tx N (-EFSCORRUPTED,
 * j_failed_commit == N) and must not overwrite end_transaction and replay Tx N.
 */
static void test_recovery_async_two_corrupt_commits(struct kunit *test)
{
	const struct csum_async_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	data10 = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	data11 = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data10);
	KUNIT_ASSERT_NOT_NULL(test, data11);
	memset(data10, 0xaa, JBD2_TEST_DEFAULT_BLKSIZE);
	memset(data11, 0xbb, JBD2_TEST_DEFAULT_BLKSIZE);

	tag10.blocknr = 10;
	tag10.flags = 0;
	tag10.data = data10;
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, true);

	tag11.blocknr = 11;
	tag11.flags = 0;
	tag11.data = data11;
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 10U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

/*
 * Under CSUM_V2/CSUM_V3 + ASYNC_COMMIT, a single trailing corrupt commit block
 * with no following transaction is treated as an interrupted commit: earlier
 * valid transactions replay and recovery succeeds with j_failed_commit == 0.
 */
static void test_recovery_async_corrupt_last_is_interrupted(struct kunit *test)
{
	const struct csum_async_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	data10 = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	data11 = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data10);
	KUNIT_ASSERT_NOT_NULL(test, data11);
	memset(data10, 0x55, JBD2_TEST_DEFAULT_BLKSIZE);
	memset(data11, 0xcc, JBD2_TEST_DEFAULT_BLKSIZE);

	tag10.blocknr = 10;
	tag10.flags = 0;
	tag10.data = data10;
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	tag11.blocknr = 11;
	tag11.flags = 0;
	tag11.data = data11;
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x55);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

struct fc_replay_rec {
	unsigned int scan_calls;
	unsigned int revoke_calls;
	unsigned int replay_calls;
	int max_scan_off;
	int max_replay_off;
	bool bad_tid;
	bool bad_marker;
	tid_t expected_tid;
};

static int fc_replay_continue_all_cb(journal_t *journal, struct buffer_head *bh,
				     enum passtype pass, int off,
				     tid_t expected_commit_id)
{
	struct fc_replay_rec *rec = journal->j_private;

	if (expected_commit_id != rec->expected_tid)
		rec->bad_tid = true;
	if (((const u8 *)bh->b_data)[0] != (u8)(0x40 + off))
		rec->bad_marker = true;

	switch (pass) {
	case PASS_SCAN:
		rec->scan_calls++;
		if (off > rec->max_scan_off)
			rec->max_scan_off = off;
		break;
	case PASS_REVOKE:
		rec->revoke_calls++;
		break;
	case PASS_REPLAY:
		rec->replay_calls++;
		if (off > rec->max_replay_off)
			rec->max_replay_off = off;
		break;
	}

	return JBD2_FC_REPLAY_CONTINUE;
}

/*
 * Fast-commit replay must stop at j_fc_last (exclusive) rather than attempting
 * to read block j_fc_last == j_total_len when the entire fast-commit area is
 * filled and the callback returns JBD2_FC_REPLAY_CONTINUE on every block.
 */
static void test_recovery_fc_full_area_bounds(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	struct fc_replay_rec rec = {
		.max_scan_off = -1,
		.max_replay_off = -1,
		.expected_tid = 11,
	};
	u8 *payload;
	u8 *fc_blk;
	unsigned long blk;
	unsigned int nr_usable;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	payload = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	fc_blk = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	KUNIT_ASSERT_NOT_NULL(test, fc_blk);
	memset(payload, 0x77, JBD2_TEST_DEFAULT_BLKSIZE);

	tag.blocknr = 15;
	tag.flags = 0;
	tag.data = payload;
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/*
	 * With s_maxlen = 2048 and s_num_fc_blks = 16: j_last = 2032,
	 * j_fc_first = 2033, j_fc_last = 2048 -> 15 usable FC blocks.
	 */
	nr_usable = 15;
	for (blk = 0; blk < nr_usable; blk++) {
		memset(fc_blk, (u8)(0x40 + blk), JBD2_TEST_DEFAULT_BLKSIZE);
		jbd2_img_write_fc_block(fx->j_disk, 2033 + blk, fc_blk,
					JBD2_TEST_DEFAULT_BLKSIZE);
	}

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_first, 2033UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_last, 2048UL);
	fx->journal->j_private = &rec;
	fx->journal->j_fc_replay_callback = fc_replay_continue_all_cb;

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, rec.scan_calls, nr_usable);
	KUNIT_EXPECT_EQ(test, rec.revoke_calls, 0U);
	KUNIT_EXPECT_EQ(test, rec.replay_calls, nr_usable);
	KUNIT_EXPECT_EQ(test, rec.max_scan_off, (int)(nr_usable - 1));
	KUNIT_EXPECT_EQ(test, rec.max_replay_off, (int)(nr_usable - 1));
	KUNIT_EXPECT_FALSE(test, rec.bad_tid);
	KUNIT_EXPECT_FALSE(test, rec.bad_marker);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 15)[0], (u8)0x77);
}

static struct kunit_case jbd2_recovery_test_cases[] = {
	KUNIT_CASE_PARAM(test_recovery_async_corrupt_then_valid,
			 jbd2_csum_async_gen_params),
	KUNIT_CASE_PARAM(test_recovery_async_two_corrupt_commits,
			 jbd2_csum_async_gen_params),
	KUNIT_CASE_PARAM(test_recovery_async_corrupt_last_is_interrupted,
			 jbd2_csum_async_gen_params),
	KUNIT_CASE(test_recovery_fc_full_area_bounds),
	{}
};

static struct kunit_suite jbd2_recovery_test_suite = {
	.name = "jbd2_recovery_test",
	.test_cases = jbd2_recovery_test_cases,
};

kunit_test_suites(&jbd2_recovery_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/recovery.c");
MODULE_LICENSE("GPL");
