// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/recovery.c.
 */

#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/jbd2.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/string.h>

#include "jbd2-test-lib.h"

/* -------------------------------------------------------------------------
 * Local image-building helpers for custom descriptor flags and v1 CRC32
 */

struct custom_tag_spec {
	u64 blocknr;
	u32 flags;
	const void *data;
	bool corrupt_tag_csum;
};

/*
 * Write a descriptor block using exact caller-specified tag flags (without
 * forcing JBD2_FLAG_SAME_UUID or JBD2_FLAG_LAST_TAG) and optional per-tag
 * checksum corruption.
 */
static void write_custom_descriptor(struct kunit *test,
				    struct jbd2_test_disk *d, u64 blk, u32 tid,
				    u32 incompat_features, const u8 uuid[16],
				    const struct custom_tag_spec *tags,
				    unsigned int nr_tags,
				    bool corrupt_tail_csum)
{
	u8 *buf;
	journal_header_t *hdr;
	size_t tag_bytes = jbd2_test_tag_bytes(incompat_features);
	bool csum_v3 = !!(incompat_features & JBD2_FEATURE_INCOMPAT_CSUM_V3);
	bool csum_v2 = !!(incompat_features & JBD2_FEATURE_INCOMPAT_CSUM_V2);
	bool is_64bit = !!(incompat_features & JBD2_FEATURE_INCOMPAT_64BIT);
	size_t usable = d->blocksize - ((csum_v2 || csum_v3) ?
					sizeof(struct jbd2_journal_block_tail) :
					0);
	u8 *p;
	unsigned int i;

	buf = kunit_kzalloc(test, d->blocksize, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	hdr = (journal_header_t *)buf;
	hdr->h_magic = cpu_to_be32(JBD2_MAGIC_NUMBER);
	hdr->h_blocktype = cpu_to_be32(JBD2_DESCRIPTOR_BLOCK);
	hdr->h_sequence = cpu_to_be32(tid);

	p = buf + sizeof(*hdr);
	for (i = 0; i < nr_tags; i++) {
		u32 tflags = tags[i].flags;
		u32 tcsum = 0;
		u32 blk_lo = lower_32_bits(tags[i].blocknr);
		u32 blk_hi = upper_32_bits(tags[i].blocknr);

		KUNIT_ASSERT_LE(test, (size_t)(p - buf) + tag_bytes, usable);

		if ((csum_v2 || csum_v3) && tags[i].data)
			tcsum = jbd2_test_tag_csum(uuid, tid, tags[i].data,
						   d->blocksize);
		if (tags[i].corrupt_tag_csum)
			tcsum ^= csum_v3 ? 0x00010000U : 0x0001U;

		if (csum_v3) {
			journal_block_tag3_t t3 = {
				.t_blocknr = cpu_to_be32(blk_lo),
				.t_flags = cpu_to_be32(tflags),
				.t_blocknr_high = cpu_to_be32(blk_hi),
				.t_checksum = cpu_to_be32(tcsum),
			};

			memcpy(p, &t3, sizeof(t3));
		} else {
			journal_block_tag_t t = {
				.t_blocknr = cpu_to_be32(blk_lo),
				.t_checksum = cpu_to_be16((u16)tcsum),
				.t_flags = cpu_to_be16((u16)tflags),
				.t_blocknr_high = is_64bit ?
					cpu_to_be32(blk_hi) : 0,
			};

			memcpy(p, &t, min_t(size_t, sizeof(t), tag_bytes));
		}

		p += tag_bytes;
		if (!(tflags & JBD2_FLAG_SAME_UUID)) {
			KUNIT_ASSERT_LE(test, (size_t)(p - buf) + 16, usable);
			memcpy(p, uuid, 16);
			p += 16;
		}
	}

	if (csum_v2 || csum_v3) {
		struct jbd2_journal_block_tail *tail;

		tail = (struct jbd2_journal_block_tail *)(buf + d->blocksize -
							  sizeof(*tail));
		tail->t_checksum = jbd2_test_block_tail_csum(uuid, buf,
							     d->blocksize);
		if (corrupt_tail_csum)
			tail->t_checksum ^= cpu_to_be32(0x1);
	}

	jbd2_test_block_write(d, blk, buf);
	kunit_kfree(test, buf);
}

static u32 v1_blk_crc32(u32 crc, struct jbd2_test_disk *d, u64 blk)
{
	return crc32_be(crc, jbd2_test_block(d, blk), d->blocksize);
}

static u8 *alloc_pattern_block(struct kunit *test, u32 blocksize, u8 fill)
{
	u8 *buf = kunit_kzalloc(test, blocksize, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, fill, blocksize);
	return buf;
}

/* -------------------------------------------------------------------------
 * 1. Clean journals & end-of-log detection
 */

struct clean_seq_case {
	const char *name;
	u32 s_sequence;
	u32 expected_seq;
};

static const struct clean_seq_case clean_seq_cases[] = {
	{ .name = "normal", .s_sequence = 41U, .expected_seq = 42U },
	{ .name = "tid_wrap", .s_sequence = 0xffffffffU, .expected_seq = 0U },
};

static void clean_seq_case_desc(const struct clean_seq_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_clean_seq, clean_seq_cases, clean_seq_case_desc);

/*
 * When s_start == 0, jbd2_journal_recover() skips all passes with zero log
 * reads, sets j_transaction_sequence = s_sequence + 1 (wrapping 0xffffffff to
 * 0), and sets j_head = s_head (preserved by journal_reset under CYCLE_RECORD).
 */
static void test_recovery_clean_s_start_zero(struct kunit *test)
{
	const struct clean_seq_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = c->s_sequence;
	p.s_start = 0;
	p.s_head = 200;
	jbd2_test_format(fx->j_disk, &p);

	/* Write a valid decoy transaction that must be completely ignored. */
	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	tag.blocknr = 10;
	tag.flags = 0;
	tag.data = payload;
	jbd2_img_write_descriptor(fx->j_disk, 65, c->s_sequence,
				  p.s_feature_incompat, p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, c->s_sequence, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence,
			c->expected_seq);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 200UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 200UL);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_READ, true),
			0U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

static void test_recovery_empty_dirty_log(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 11U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 11U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 65U);
}

static void test_recovery_single_complete_txn(struct kunit *test)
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

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x3a);
	tag.blocknr = 10;
	tag.flags = 0;
	tag.data = payload;

	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x3a);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
}

static void test_recovery_three_complete_txns(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	journal_superblock_t *disk_sb;
	int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 3; i++) {
		u8 *payload = alloc_pattern_block(test,
						  JBD2_TEST_DEFAULT_BLKSIZE,
						  (u8)(0x10 + i));
		struct jbd2_img_tag tag = {
			.blocknr = 10 + i,
			.flags = 0,
			.data = payload,
		};
		u64 base = 65 + (u64)i * 3;

		jbd2_img_write_descriptor(fx->j_disk, base, 10 + i,
					  p.s_feature_incompat, p.uuid, &tag, 1,
					  false);
		jbd2_img_write_data(fx->j_disk, base + 1, payload,
				    JBD2_TEST_DEFAULT_BLKSIZE);
		jbd2_img_write_commit(fx->j_disk, base + 2, 10 + i, 0,
				      p.s_feature_incompat, p.uuid, 100 + i, 0,
				      0, false, false);
	}

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x11);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x12);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 74UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 14U);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 14U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 74U);
}

static void test_recovery_trailing_uncommitted_txn_ignored(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);

	tag10.blocknr = 10;
	tag10.flags = 0;
	tag10.data = data10;
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/* Tx 11 has descriptor + data but no commit block at blk 70. */
	tag11.blocknr = 11;
	tag11.flags = 0;
	tag11.data = data11;
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xaa);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

enum eol_stop_kind {
	EOL_NO_MAGIC,
	EOL_WRONG_SEQUENCE,
	EOL_UNKNOWN_BLOCKTYPE,
};

struct eol_stop_case {
	const char *name;
	enum eol_stop_kind kind;
};

static const struct eol_stop_case eol_stop_cases[] = {
	{ .name = "no_magic", .kind = EOL_NO_MAGIC },
	{ .name = "wrong_sequence", .kind = EOL_WRONG_SEQUENCE },
	{ .name = "unknown_blocktype", .kind = EOL_UNKNOWN_BLOCKTYPE },
};

static void eol_stop_case_desc(const struct eol_stop_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_eol_stop, eol_stop_cases, eol_stop_case_desc);

static void test_recovery_end_of_log_stop_conditions(struct kunit *test)
{
	const struct eol_stop_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	journal_header_t *hdr;
	u8 *data10, *data11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x21);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x99);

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
	switch (c->kind) {
	case EOL_NO_MAGIC:
		jbd2_img_write_descriptor(fx->j_disk, 68, 11,
					  p.s_feature_incompat, p.uuid, &tag11,
					  1, false);
		hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 68);
		hdr->h_magic = cpu_to_be32(0xdeadbeefU);
		jbd2_img_write_data(fx->j_disk, 69, data11,
				    JBD2_TEST_DEFAULT_BLKSIZE);
		jbd2_img_write_commit(fx->j_disk, 70, 11, 0,
				      p.s_feature_incompat, p.uuid, 101, 0, 0,
				      false, false);
		break;
	case EOL_WRONG_SEQUENCE:
		jbd2_img_write_descriptor(fx->j_disk, 68, 12,
					  p.s_feature_incompat, p.uuid, &tag11,
					  1, false);
		jbd2_img_write_data(fx->j_disk, 69, data11,
				    JBD2_TEST_DEFAULT_BLKSIZE);
		jbd2_img_write_commit(fx->j_disk, 70, 12, 0,
				      p.s_feature_incompat, p.uuid, 101, 0, 0,
				      false, false);
		break;
	case EOL_UNKNOWN_BLOCKTYPE:
		hdr = (journal_header_t *)jbd2_test_block(fx->j_disk, 68);
		hdr->h_magic = cpu_to_be32(JBD2_MAGIC_NUMBER);
		hdr->h_blocktype = cpu_to_be32(99);
		hdr->h_sequence = cpu_to_be32(11);
		break;
	}

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x21);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

static void test_recovery_revoke_only_txn(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[2];
	u64 revoked = 10;
	u8 *data10, *data11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x44);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x55);

	tags[0].blocknr = 10;
	tags[0].flags = 0;
	tags[0].data = data10;
	tags[1].blocknr = 11;
	tags[1].flags = 0;
	tags[1].data = data11;

	/* Tx 10: descriptor + 2 data blocks + commit (blks 65..68). */
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 68, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/* Tx 11: revoke block + commit only (blks 69..70). */
	jbd2_img_write_revoke(fx->j_disk, 69, 11, p.s_feature_incompat, p.uuid,
			      &revoked, 1, -1, false);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x55);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 71UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
}

static void test_recovery_multi_descriptor_txn(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag d1_tags[2], d2_tags[2];
	u8 *d[4];
	int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 4; i++)
		d[i] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x61 + i));

	d1_tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d[0] };
	d1_tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = d[1] };
	d2_tags[0] = (struct jbd2_img_tag){ .blocknr = 12, .data = d[2] };
	d2_tags[1] = (struct jbd2_img_tag){ .blocknr = 13, .data = d[3] };

	/* Tx 10: desc1(65), data(66,67), desc2(68), data(69,70), commit(71). */
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, d1_tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 66, d[0], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d[1], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_descriptor(fx->j_disk, 68, 10, p.s_feature_incompat,
				  p.uuid, d2_tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 69, d[2], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 70, d[3], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 71, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10 + i)[0],
				(u8)(0x61 + i));
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 72UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

/* -------------------------------------------------------------------------
 * 2. Log wrap, TID wrap, tags & replay content
 */

static void test_recovery_wrap_desc_in_last_block(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 2047;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x71);
	tag.blocknr = 10;
	tag.flags = 0;
	tag.data = payload;

	/* Descriptor in last usable block (2047), data wraps to j_first (65). */
	jbd2_img_write_descriptor(fx->j_disk, 2047, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 65, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 66, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x71);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 67UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

static void test_recovery_wrap_data_straddling_j_last(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[3];
	u8 *d[3];
	int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 2045;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 3; i++) {
		d[i] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x81 + i));
		tags[i].blocknr = 10 + i;
		tags[i].flags = 0;
		tags[i].data = d[i];
	}

	/* Desc at 2045; data at 2046, 2047, 65 (straddling j_last=2048). */
	jbd2_img_write_descriptor(fx->j_disk, 2045, 10, p.s_feature_incompat,
				  p.uuid, tags, 3, false);
	jbd2_img_write_data(fx->j_disk, 2046, d[0], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 2047, d[1], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 65, d[2], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 66, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10 + i)[0],
				(u8)(0x81 + i));
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 67UL);
}

static void test_recovery_wrap_commit_in_last_block(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 2045;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x91);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x92);

	/* Tx 10 commit sits in block 2047; Tx 11 begins at j_first (65). */
	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = data10 };
	jbd2_img_write_descriptor(fx->j_disk, 2045, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 2046, data10,
			    JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 2047, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = data11 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x91);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x92);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 68UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
}

static void test_recovery_wrap_fast_commit_at_j_last(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[2];
	u8 *d0, *d1, *poison;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 2030;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	/*
	 * With s_maxlen = 2048 and s_num_fc_blks = 16: j_last = 2032,
	 * j_fc_first = 2033, j_fc_last = 2048. Normal log wraps at 2032 -> 65.
	 */
	d0 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xa1);
	d1 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xa2);
	poison = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xff);

	tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d0 };
	tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = d1 };

	jbd2_img_write_descriptor(fx->j_disk, 2030, 10, p.s_feature_incompat,
				  p.uuid, tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 2031, d0, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 2032, poison,
			    JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 65, d1, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 66, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_last, 2032UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_last, 2048UL);
	fx->journal->j_flags |= JBD2_CYCLE_RECORD | JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xa1);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0xa2);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 67UL);
}

/*
 * Transactions 0xfffffffe, 0xffffffff, 0, and 1 must all replay across the
 * 32-bit TID wraparound, leaving j_transaction_sequence == 3 (end_transaction
 * becomes 2, then ++info.end_transaction == 3), and a revoke in Tx 1 must
 * suppress a block logged in Tx 0xfffffffe before the wrap.
 */
static void test_recovery_tid_wraparound_and_revoke(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tx0_tags[2], tag;
	u64 revoked = 14;
	u8 *d10, *d11, *d12, *d13, *d14;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 0xfffffffeU;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);
	d12 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x12);
	d13 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x13);
	d14 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xee);

	/* Tx 0xfffffffe: blks 65..68 (logs fs 10 and fs 14). */
	tx0_tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	tx0_tags[1] = (struct jbd2_img_tag){ .blocknr = 14, .data = d14 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 0xfffffffeU,
				  p.s_feature_incompat, p.uuid, tx0_tags, 2,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d14, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 68, 0xfffffffeU, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	/* Tx 0xffffffff: blks 69..71 (logs fs 11). */
	tag = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 69, 0xffffffffU,
				  p.s_feature_incompat, p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 70, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 71, 0xffffffffU, 0,
			      p.s_feature_incompat, p.uuid, 101, 0, 0, false,
			      false);

	/* Tx 0: blks 72..74 (logs fs 12). */
	tag = (struct jbd2_img_tag){ .blocknr = 12, .data = d12 };
	jbd2_img_write_descriptor(fx->j_disk, 72, 0U, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 73, d12, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 74, 0U, 0, p.s_feature_incompat,
			      p.uuid, 102, 0, 0, false, false);

	/* Tx 1: blks 75..78 (logs fs 13 and revokes fs 14 from pre-wrap). */
	tag = (struct jbd2_img_tag){ .blocknr = 13, .data = d13 };
	jbd2_img_write_descriptor(fx->j_disk, 75, 1U, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 76, d13, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_revoke(fx->j_disk, 77, 1U, p.s_feature_incompat, p.uuid,
			      &revoked, 1, -1, false);
	jbd2_img_write_commit(fx->j_disk, 78, 1U, 0, p.s_feature_incompat,
			      p.uuid, 103, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x11);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x12);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x13);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 14)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 3U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
}

struct tag_size_case {
	const char *name;
	u32 incompat;
	size_t expected_tag_bytes;
};

static const struct tag_size_case tag_size_cases[] = {
	{
		.name = "nocsum_32bit_8B",
		.incompat = 0,
		.expected_tag_bytes = 8,
	},
	{
		.name = "csum_v2_32bit_10B",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2,
		.expected_tag_bytes = 10,
	},
	{
		.name = "nocsum_64bit_12B",
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT,
		.expected_tag_bytes = 12,
	},
	{
		.name = "csum_v2_64bit_14B",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_64BIT,
		.expected_tag_bytes = 14,
	},
	{
		.name = "csum_v3_32bit_16B",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.expected_tag_bytes = 16,
	},
	{
		.name = "csum_v3_64bit_16B",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_64BIT,
		.expected_tag_bytes = 16,
	},
};

static void tag_size_case_desc(const struct tag_size_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_tag_size, tag_size_cases, tag_size_case_desc);

static void test_recovery_all_tag_sizes(struct kunit *test)
{
	const struct tag_size_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag single_tag;
	struct jbd2_img_tag multi_tags[4];
	u8 *d[5];
	int i;

	KUNIT_EXPECT_EQ(test, jbd2_test_tag_bytes(c->incompat),
			c->expected_tag_bytes);

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 5; i++)
		d[i] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x30 + i));

	/* Tx 10: single tag. */
	single_tag = (struct jbd2_img_tag){ .blocknr = 10, .data = d[0] };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, c->incompat, p.uuid,
				  &single_tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, d[0], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, c->incompat, p.uuid, 100,
			      0, 0, false, false);

	/* Tx 11: 4 tags in one descriptor. */
	for (i = 0; i < 4; i++)
		multi_tags[i] = (struct jbd2_img_tag){
			.blocknr = 11 + i,
			.data = d[1 + i],
		};
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, c->incompat, p.uuid,
				  multi_tags, 4, false);
	for (i = 0; i < 4; i++)
		jbd2_img_write_data(fx->j_disk, 69 + i, d[1 + i],
				    JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 73, 11, 0, c->incompat, p.uuid, 101,
			      0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < 5; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10 + i)[0],
				(u8)(0x30 + i));
}

/*
 * A descriptor block without JBD2_FLAG_LAST_TAG must stop at the usable block
 * size limit without overrunning into the checksum tail.
 *
 * For 1024-byte blocks with CSUM_V2 32-bit (tag_bytes = 10, usable = 1020):
 * header (12) + tag0 with UUID (10 + 16) + 98 SAME_UUID tags (980) = 1018
 * bytes, leaving 2 spare bytes (< 10) before the 4-byte tail.
 */
static void test_recovery_tags_missing_last_tag(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct custom_tag_spec *tags;
	unsigned int i;
	const unsigned int nr_tags = 99;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SEP_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2;
	jbd2_test_format(fx->j_disk, &p);

	tags = kunit_kcalloc(test, nr_tags, sizeof(*tags), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tags);

	for (i = 0; i < nr_tags; i++) {
		u8 *blk_data = alloc_pattern_block(test,
						   JBD2_TEST_DEFAULT_BLKSIZE,
						   (u8)(0x20 + i));

		tags[i].blocknr = 10 + i;
		tags[i].flags = (i == 0) ? 0 : JBD2_FLAG_SAME_UUID;
		tags[i].data = blk_data;
		jbd2_img_write_data(fx->j_disk, 2 + i, blk_data,
				    JBD2_TEST_DEFAULT_BLKSIZE);
	}

	write_custom_descriptor(test, fx->j_disk, 1, 10, p.s_feature_incompat,
				p.uuid, tags, nr_tags, false);
	jbd2_img_write_commit(fx->j_disk, 2 + nr_tags, 10, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < nr_tags; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10 + i)[0],
				(u8)(0x20 + i));
}

static void test_recovery_tags_every_tag_with_uuid(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct custom_tag_spec tags[5] = {};
	unsigned int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 5; i++) {
		u8 *blk_data = alloc_pattern_block(test,
						   JBD2_TEST_DEFAULT_BLKSIZE,
						   (u8)(0x50 + i));

		tags[i].blocknr = 10 + i;
		tags[i].flags = (i == 4) ? JBD2_FLAG_LAST_TAG : 0;
		tags[i].data = blk_data;
		jbd2_img_write_data(fx->j_disk, 66 + i, blk_data,
				    JBD2_TEST_DEFAULT_BLKSIZE);
	}

	write_custom_descriptor(test, fx->j_disk, 65, 10, p.s_feature_incompat,
				p.uuid, tags, 5, false);
	jbd2_img_write_commit(fx->j_disk, 71, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < 5; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10 + i)[0],
				(u8)(0x50 + i));
}

/*
 * Last tag ending at the exact usable limit (1024 - 4 = 1020 bytes for 1 KiB
 * CSUM_V3): header (12) + tag0 with UUID (32) + 61 SAME_UUID tags (976) = 1020.
 */
static void test_recovery_tags_exact_usable_limit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct custom_tag_spec *tags;
	unsigned int i;
	const unsigned int nr_tags = 62;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SEP_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3;
	jbd2_test_format(fx->j_disk, &p);

	tags = kunit_kcalloc(test, nr_tags, sizeof(*tags), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tags);

	for (i = 0; i < nr_tags; i++) {
		u8 *blk_data = alloc_pattern_block(test,
						   JBD2_TEST_DEFAULT_BLKSIZE,
						   (u8)(0x40 + i));

		tags[i].blocknr = 10 + i;
		tags[i].flags = (i == 0) ? 0 : JBD2_FLAG_SAME_UUID;
		if (i == nr_tags - 1)
			tags[i].flags |= JBD2_FLAG_LAST_TAG;
		tags[i].data = blk_data;
		jbd2_img_write_data(fx->j_disk, 2 + i, blk_data,
				    JBD2_TEST_DEFAULT_BLKSIZE);
	}

	write_custom_descriptor(test, fx->j_disk, 1, 10, p.s_feature_incompat,
				p.uuid, tags, nr_tags, false);
	jbd2_img_write_commit(fx->j_disk, 2 + nr_tags, 10, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	for (i = 0; i < nr_tags; i++)
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10 + i)[0],
				(u8)(0x40 + i));
}

static void test_recovery_tags_64bit_high_blocknr_sparse(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[3];
	u64 high_kept = JBD2_TEST_SPARSE_HIGH_BLK;
	u64 high_revoked = JBD2_TEST_SPARSE_HIGH_BLK + 1;
	u64 low_alias = lower_32_bits(JBD2_TEST_SPARSE_HIGH_BLK);
	u8 *d_kept, *d_revoked, *d_low, *readback;

	fx = jbd2_test_fx_create(test, 1024, true, 0, JBD2_TEST_DISK_SPARSE);
	jbd2_test_sb_params_default(&p, 1024, true);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SEP_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			       JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	d_kept = alloc_pattern_block(test, 1024, 0x5a);
	d_revoked = alloc_pattern_block(test, 1024, 0x6b);
	d_low = alloc_pattern_block(test, 1024, 0x3c);
	readback = kunit_kzalloc(test, 1024, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, readback);

	tags[0] = (struct jbd2_img_tag){ .blocknr = high_kept, .data = d_kept };
	tags[1] = (struct jbd2_img_tag){ .blocknr = high_revoked,
					 .data = d_revoked };
	tags[2] = (struct jbd2_img_tag){ .blocknr = low_alias, .data = d_low };

	jbd2_img_write_descriptor(fx->j_disk, 1, 10, p.s_feature_incompat,
				  p.uuid, tags, 3, false);
	jbd2_img_write_data(fx->j_disk, 2, d_kept, 1024);
	jbd2_img_write_data(fx->j_disk, 3, d_revoked, 1024);
	jbd2_img_write_data(fx->j_disk, 4, d_low, 1024);
	jbd2_img_write_commit(fx->j_disk, 5, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/* Tx 11 revokes only the upper 64-bit block high_revoked. */
	jbd2_img_write_revoke(fx->j_disk, 6, 11, p.s_feature_incompat, p.uuid,
			      &high_revoked, 1, -1, false);
	jbd2_img_write_commit(fx->j_disk, 7, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	jbd2_test_block_read(fx->fs_disk, high_kept, readback);
	KUNIT_EXPECT_EQ(test, readback[0], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, readback[1023], (u8)0x5a);

	jbd2_test_block_read(fx->fs_disk, high_revoked, readback);
	KUNIT_EXPECT_EQ(test, readback[0], (u8)0x00);

	jbd2_test_block_read(fx->fs_disk, low_alias, readback);
	KUNIT_EXPECT_EQ(test, readback[0], (u8)0x3c);
	KUNIT_EXPECT_EQ(test, readback[1023], (u8)0x3c);
}

static void test_recovery_replay_exact_bytes_and_overwrite(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tx10_tags[2], tag;
	u8 *pat_a, *pat_b, *pat_c, *pat_d;
	unsigned int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SEP_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	pat_a = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	pat_b = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	pat_c = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	pat_d = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pat_a);
	KUNIT_ASSERT_NOT_NULL(test, pat_b);
	KUNIT_ASSERT_NOT_NULL(test, pat_c);
	KUNIT_ASSERT_NOT_NULL(test, pat_d);

	for (i = 0; i < JBD2_TEST_DEFAULT_BLKSIZE; i++) {
		pat_a[i] = (u8)((i * 17 + 1) & 0xff);
		pat_b[i] = (u8)((i * 31 + 7) & 0xff);
		pat_c[i] = (u8)((i * 43 + 19) & 0xff);
		pat_d[i] = (u8)((i * 59 + 37) & 0xff);
	}

	/* Tx 10 writes blk 10 = A and blk 11 = B. */
	tx10_tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = pat_a };
	tx10_tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = pat_b };
	jbd2_img_write_descriptor(fx->j_disk, 1, 10, p.s_feature_incompat,
				  p.uuid, tx10_tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 2, pat_a, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 3, pat_b, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 4, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/* Tx 11 overwrites blk 10 = C. */
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = pat_c };
	jbd2_img_write_descriptor(fx->j_disk, 5, 11, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 6, pat_c, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 7, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	/* Tx 12 overwrites blk 10 = D (must win). */
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = pat_d };
	jbd2_img_write_descriptor(fx->j_disk, 8, 12, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 9, pat_d, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 10, 12, 0, p.s_feature_incompat,
			      p.uuid, 102, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test,
			memcmp(jbd2_test_block(fx->fs_disk, 10), pat_d,
			       JBD2_TEST_DEFAULT_BLKSIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			memcmp(jbd2_test_block(fx->fs_disk, 11), pat_b,
			       JBD2_TEST_DEFAULT_BLKSIZE),
			0);
}

static void test_recovery_replay_escape_restores_magic(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *escaped_data;
	const u8 *fs_blk, *j_blk;
	__be32 fs_word, j_word;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	escaped_data = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   0x55);
	memset(escaped_data, 0, sizeof(__be32));

	tag.blocknr = 10;
	tag.flags = JBD2_FLAG_ESCAPE;
	tag.data = escaped_data;
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, escaped_data,
			    JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	fs_blk = jbd2_test_block(fx->fs_disk, 10);
	j_blk = jbd2_test_block(fx->j_disk, 66);
	memcpy(&fs_word, fs_blk, sizeof(fs_word));
	memcpy(&j_word, j_blk, sizeof(j_word));

	KUNIT_EXPECT_EQ(test, be32_to_cpu(fs_word), JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, fs_blk[4], (u8)0x55);
	KUNIT_EXPECT_EQ(test, fs_blk[JBD2_TEST_DEFAULT_BLKSIZE - 1], (u8)0x55);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(j_word), 0U);
	KUNIT_EXPECT_EQ(test, j_blk[4], (u8)0x55);
}

static void test_recovery_replay_deleted_flag_ignored(struct kunit *test)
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

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x6c);
	tag.blocknr = 10;
	tag.flags = JBD2_FLAG_DELETED;
	tag.data = payload;

	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x6c);
}

/* -------------------------------------------------------------------------
 * 3. Revoke records during recovery
 */

struct revoke_bound_case {
	const char *name;
	u32 incompat;
	int max_rcount;
	unsigned int max_records;
};

static const struct revoke_bound_case revoke_bound_cases[] = {
	{
		.name = "32bit_nocsum",
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE,
		.max_rcount = 1024,
		.max_records = 252,
	},
	{
		.name = "64bit_nocsum",
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE |
			    JBD2_FEATURE_INCOMPAT_64BIT,
		.max_rcount = 1024,
		.max_records = 126,
	},
	{
		.name = "32bit_csum_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.max_rcount = 1020,
		.max_records = 251,
	},
	{
		.name = "64bit_csum_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE |
			    JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.max_rcount = 1020,
		.max_records = 125,
	},
};

static void revoke_bound_case_desc(const struct revoke_bound_case *c,
				   char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_revoke_bound, revoke_bound_cases,
		  revoke_bound_case_desc);

static void test_recovery_revoke_rcount_bounds(struct kunit *test)
{
	const struct revoke_bound_case *c = test->param_value;
	struct jbd2_test_fx *fx_ok, *fx_bad;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[3];
	u64 *rev_blks;
	u8 *d[3];
	unsigned int i;

	rev_blks = kunit_kcalloc(test, c->max_records, sizeof(*rev_blks),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rev_blks);
	for (i = 0; i < c->max_records; i++)
		rev_blks[i] = 1000 + i;
	rev_blks[0] = 10;
	rev_blks[c->max_records - 1] = 12;

	for (i = 0; i < 3; i++) {
		d[i] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x21 + i));
		tags[i] = (struct jbd2_img_tag){
			.blocknr = 10 + i,
			.data = d[i],
		};
	}

	/* Exact boundary r_count == j_blocksize - csum_size is accepted. */
	fx_ok = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0,
				    0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx_ok->j_disk, &p);

	jbd2_img_write_descriptor(fx_ok->j_disk, 65, 10, c->incompat, p.uuid,
				  tags, 3, false);
	jbd2_img_write_data(fx_ok->j_disk, 66, d[0], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx_ok->j_disk, 67, d[1], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx_ok->j_disk, 68, d[2], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx_ok->j_disk, 69, 10, 0, c->incompat, p.uuid,
			      100, 0, 0, false, false);

	jbd2_img_write_revoke(fx_ok->j_disk, 70, 11, c->incompat, p.uuid,
			      rev_blks, c->max_records, c->max_rcount, false);
	jbd2_img_write_commit(fx_ok->j_disk, 71, 11, 0, c->incompat, p.uuid,
			      101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_ok), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx_ok), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_ok->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_ok->fs_disk, 11)[0], (u8)0x22);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_ok->fs_disk, 12)[0], (u8)0x00);

	/* r_count == j_blocksize - csum_size + 1 is rejected with -EINVAL. */
	fx_bad = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0,
				     0);
	jbd2_test_format(fx_bad->j_disk, &p);
	jbd2_img_write_revoke(fx_bad->j_disk, 65, 10, c->incompat, p.uuid,
			      rev_blks, 1, c->max_rcount + 1, false);
	jbd2_img_write_commit(fx_bad->j_disk, 66, 10, 0, c->incompat, p.uuid,
			      100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_bad), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx_bad), -EINVAL);
}

struct revoke_partial_case {
	const char *name;
	u32 incompat;
	int rcount;
};

static const struct revoke_partial_case revoke_partial_cases[] = {
	{
		.name = "32bit_partial_22B",
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.rcount = 22, /* 16 header + 4 (1st record) + 2 (partial) */
	},
	{
		.name = "64bit_partial_28B",
		.incompat = JBD2_FEATURE_INCOMPAT_REVOKE |
			    JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.rcount = 28, /* 16 header + 8 (1st record) + 4 (partial) */
	},
};

static void revoke_partial_case_desc(const struct revoke_partial_case *c,
				     char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_revoke_partial, revoke_partial_cases,
		  revoke_partial_case_desc);

static void test_recovery_revoke_trailing_partial_record(struct kunit *test)
{
	const struct revoke_partial_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[2];
	u64 rev_blks[2] = { 10, 11 };
	u8 *d10, *d11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x31);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x32);
	tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };

	jbd2_img_write_descriptor(fx->j_disk, 65, 10, c->incompat, p.uuid,
				  tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 68, 10, 0, c->incompat, p.uuid, 100,
			      0, 0, false, false);

	/* Both 10 and 11 are encoded, but r_count cuts 11 in half. */
	jbd2_img_write_revoke(fx->j_disk, 69, 11, c->incompat, p.uuid, rev_blks,
			      2, c->rcount, false);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, c->incompat, p.uuid, 101,
			      0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x32);
}

struct revoke_small_rcount_case {
	const char *name;
	int rcount;
};

static const struct revoke_small_rcount_case revoke_small_rcount_cases[] = {
	{ .name = "rcount_0", .rcount = 0 },
	{ .name = "rcount_12", .rcount = 12 },
};

static void revoke_small_rcount_desc(const struct revoke_small_rcount_case *c,
				     char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_revoke_small_rcount, revoke_small_rcount_cases,
		  revoke_small_rcount_desc);

static void test_recovery_revoke_rcount_below_header(struct kunit *test)
{
	const struct revoke_small_rcount_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	jbd2_test_known_bug(test,
			    "scan_revoke_records() accepts r_count smaller than revoke header size");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	jbd2_img_write_revoke(fx->j_disk, 65, 10, p.s_feature_incompat, p.uuid,
			      NULL, 0, c->rcount, false);
	jbd2_img_write_commit(fx->j_disk, 66, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EINVAL);
}

struct large_revoke_obs {
	bool saw_default_in_scan;
	bool saw_enlarged_in_replay;
};

static int large_revoke_fc_obs_cb(journal_t *journal, struct buffer_head *bh,
				  enum passtype pass, int off,
				  tid_t expected_commit_id)
{
	struct large_revoke_obs *obs = journal->j_private;

	if (pass == PASS_SCAN &&
	    journal->j_revoke == journal->j_revoke_table[1])
		obs->saw_default_in_scan = true;
	if (pass == PASS_REPLAY &&
	    journal->j_revoke != journal->j_revoke_table[0] &&
	    journal->j_revoke != journal->j_revoke_table[1])
		obs->saw_enlarged_in_replay = true;

	return JBD2_FC_REPLAY_STOP;
}

/*
 * More than JOURNAL_REVOKE_DEFAULT_HASH * 16 (4096) revoke records must
 * allocate an enlarged temporary revoke table in PASS_REVOKE, apply all
 * revokes accurately, destroy the temp table, and restore j_revoke to
 * j_revoke_table[1].
 */
static void test_recovery_revoke_large_table_alloc_and_restore(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[3];
	struct large_revoke_obs obs = {};
	u64 *rev_blks;
	u8 *d[3];
	unsigned int blk_idx, j;
	const unsigned int recs_per_blk = 251;
	const unsigned int nr_rev_blks = 17; /* 17 * 251 = 4267 > 4096 */

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	for (j = 0; j < 3; j++) {
		d[j] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x41 + j));
		tags[j] = (struct jbd2_img_tag){
			.blocknr = 10 + j,
			.data = d[j],
		};
	}

	/* Tx 10: logs fs blocks 10, 11, 12 (journal blks 65..69). */
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, tags, 3, false);
	jbd2_img_write_data(fx->j_disk, 66, d[0], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d[1], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 68, d[2], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 69, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/* Tx 11: 17 revoke blocks (4267 distinct entries; revokes 10 and 12). */
	rev_blks = kunit_kcalloc(test, recs_per_blk, sizeof(*rev_blks),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rev_blks);
	for (blk_idx = 0; blk_idx < nr_rev_blks; blk_idx++) {
		for (j = 0; j < recs_per_blk; j++)
			rev_blks[j] = 10000ULL +
				      (u64)blk_idx * recs_per_blk + j;
		if (blk_idx == 0)
			rev_blks[0] = 10;
		if (blk_idx == nr_rev_blks - 1)
			rev_blks[recs_per_blk - 1] = 12;
		jbd2_img_write_revoke(fx->j_disk, 70 + blk_idx, 11,
				      p.s_feature_incompat, p.uuid, rev_blks,
				      recs_per_blk, -1, false);
	}
	jbd2_img_write_commit(fx->j_disk, 70 + nr_rev_blks, 11, 0,
			      p.s_feature_incompat, p.uuid, 101, 0, 0, false,
			      false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_private = &obs;
	fx->journal->j_fc_replay_callback = large_revoke_fc_obs_cb;

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;

	KUNIT_EXPECT_TRUE(test, obs.saw_default_in_scan);
	KUNIT_EXPECT_TRUE(test, obs.saw_enlarged_in_replay);
	KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_revoke,
			    fx->journal->j_revoke_table[1]);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x42);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
}

static void test_recovery_revoke_stale_bad_csum_and_rcount(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10;
	u8 *data10;

	jbd2_test_known_bug(test,
			    "PASS_SCAN aborts with -EINVAL on stale revoke block with bad checksum and out-of-range r_count");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x44);
	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = data10 };

	/* Valid Tx 10 with commit_sec = 200. */
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, false);

	/* Stale Tx 11: bad revoke csum + bogus r_count + older commit_sec. */
	jbd2_img_write_revoke(fx->j_disk, 68, 11, p.s_feature_incompat, p.uuid,
			      NULL, 0, 99999, true);
	jbd2_img_write_commit(fx->j_disk, 69, 11, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x44);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

/* -------------------------------------------------------------------------
 * 4. Checksums (v1, v2, v3) & ASYNC_COMMIT decision tree
 */

static void test_recovery_csum_v1_valid(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tx10_tags[2], tx11_tag;
	u8 *d10, *d11, *d12;
	u32 crc;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x1a);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x2b);
	d12 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x3c);

	/* Tx 10: descriptor + 2 data blocks. */
	tx10_tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	tx10_tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, 0, p.uuid, tx10_tags, 2,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	crc = v1_blk_crc32(~0U, fx->j_disk, 65);
	crc = v1_blk_crc32(crc, fx->j_disk, 66);
	crc = v1_blk_crc32(crc, fx->j_disk, 67);
	jbd2_img_write_commit(fx->j_disk, 68, 10, p.s_feature_compat, 0, p.uuid,
			      100, 0, crc, false, false);

	/* Tx 11: verifies crc32_sum is reset to ~0 between transactions. */
	tx11_tag = (struct jbd2_img_tag){ .blocknr = 12, .data = d12 };
	jbd2_img_write_descriptor(fx->j_disk, 69, 11, 0, p.uuid, &tx11_tag, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 70, d12, JBD2_TEST_DEFAULT_BLKSIZE);
	crc = v1_blk_crc32(~0U, fx->j_disk, 69);
	crc = v1_blk_crc32(crc, fx->j_disk, 70);
	jbd2_img_write_commit(fx->j_disk, 71, 11, p.s_feature_compat, 0, p.uuid,
			      101, 0, crc, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x1a);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x2b);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x3c);
}

static void test_recovery_csum_v1_unused_zero_fields(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x51);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, 0, p.uuid, &tag, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	/* Pass compat = 0 so type, size, and chksum[0] stay zero (unused). */
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, 0, p.uuid, 100, 0, 0,
			      false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x51);
}

static void test_recovery_csum_v1_bad_sync_commit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *d10, *d11;
	u32 crc;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x61);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x62);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, 0, p.uuid, &tag10, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	crc = v1_blk_crc32(~0U, fx->j_disk, 65);
	crc = v1_blk_crc32(crc, fx->j_disk, 66);
	jbd2_img_write_commit(fx->j_disk, 67, 10, p.s_feature_compat, 0, p.uuid,
			      100, 0, crc, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, 0, p.uuid, &tag11, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 69, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	crc = v1_blk_crc32(~0U, fx->j_disk, 68);
	crc = v1_blk_crc32(crc, fx->j_disk, 69);
	jbd2_img_write_commit(fx->j_disk, 70, 11, p.s_feature_compat, 0, p.uuid,
			      200, 0, crc, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 11U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x61);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

struct csum_v2v3_case {
	const char *name;
	u32 incompat;
};

static const struct csum_v2v3_case csum_v2v3_cases[] = {
	{ .name = "csum_v2", .incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 },
	{ .name = "csum_v3", .incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 },
};

static void csum_v2v3_case_desc(const struct csum_v2v3_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_csum_v2v3, csum_v2v3_cases, csum_v2v3_case_desc);

static void test_recovery_csum_v2v3_valid(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tx10_tags[2], tx11_tag;
	u64 revoked = 11;
	u8 *d10, *d11, *d12;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat | JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x21);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x22);
	d12 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x23);

	tx10_tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	tx10_tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, tx10_tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 68, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	tx11_tag = (struct jbd2_img_tag){ .blocknr = 12, .data = d12 };
	jbd2_img_write_revoke(fx->j_disk, 69, 11, p.s_feature_incompat, p.uuid,
			      &revoked, 1, -1, false);
	jbd2_img_write_descriptor(fx->j_disk, 70, 11, p.s_feature_incompat,
				  p.uuid, &tx11_tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 71, d12, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 72, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x21);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x23);
}

static void test_recovery_csum_v2v3_mismatched_uuid(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 wrong_uuid[16];
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	memcpy(wrong_uuid, p.uuid, sizeof(wrong_uuid));
	wrong_uuid[0] ^= 0xff;

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x33);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  wrong_uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      wrong_uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSBADCRC);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

static void test_recovery_csum_v2v3_partial_commit_block(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x77);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, true, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x77);
}

static void test_recovery_csum_v2v3_bad_tag_csum(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct custom_tag_spec tags[3] = {};
	u8 *d[3];
	int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 3; i++) {
		d[i] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x11 * (i + 1)));
		tags[i].blocknr = 10 + i;
		tags[i].flags = (i == 0) ? 0 : JBD2_FLAG_SAME_UUID;
		if (i == 2)
			tags[i].flags |= JBD2_FLAG_LAST_TAG;
		tags[i].data = d[i];
		tags[i].corrupt_tag_csum = (i == 1);
		jbd2_img_write_data(fx->j_disk, 66 + i, d[i],
				    JBD2_TEST_DEFAULT_BLKSIZE);
	}

	write_custom_descriptor(test, fx->j_disk, 65, 10, p.s_feature_incompat,
				p.uuid, tags, 3, false);
	jbd2_img_write_commit(fx->j_disk, 69, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSBADCRC);

	/* Corrupt middle block is skipped; surrounding valid blocks replay. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x11);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x33);
}

static void test_recovery_csum_v2v3_revoked_bad_tag_csum(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct custom_tag_spec tags[2] = {};
	u64 revoked = 10;
	u8 *d10, *d11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat | JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x44);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x55);

	tags[0].blocknr = 10;
	tags[0].flags = 0;
	tags[0].data = d10;
	tags[0].corrupt_tag_csum = true;
	tags[1].blocknr = 11;
	tags[1].flags = JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG;
	tags[1].data = d11;

	write_custom_descriptor(test, fx->j_disk, 65, 10, p.s_feature_incompat,
				p.uuid, tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 68, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	jbd2_img_write_revoke(fx->j_disk, 69, 11, p.s_feature_incompat, p.uuid,
			      &revoked, 1, -1, false);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x55);
}

struct bad_meta_csum_case {
	const char *name;
	u32 incompat;
	bool is_revoke;
};

static const struct bad_meta_csum_case bad_meta_csum_cases[] = {
	{
		.name = "desc_v2",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2,
		.is_revoke = false,
	},
	{
		.name = "desc_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.is_revoke = false,
	},
	{
		.name = "revoke_v2",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.is_revoke = true,
	},
	{
		.name = "revoke_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			    JBD2_FEATURE_INCOMPAT_REVOKE,
		.is_revoke = true,
	},
};

static void bad_meta_csum_desc(const struct bad_meta_csum_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_bad_meta_csum, bad_meta_csum_cases, bad_meta_csum_desc);

/*
 * Helper to lay out valid Tx 10 (commit_sec = 200) followed by Tx 11 with a
 * bad descriptor or revoke tail checksum and an optional commit block.
 */
static void setup_bad_meta_csum_image(struct kunit *test,
				      struct jbd2_test_fx *fx,
				      const struct bad_meta_csum_case *c,
				      bool write_tx11_commit, u64 tx11_sec)
{
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u64 revoked = 10;
	u8 *d10, *d11;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, c->incompat, p.uuid,
				  &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, c->incompat, p.uuid, 200,
			      0, 0, false, false);

	if (c->is_revoke) {
		jbd2_img_write_revoke(fx->j_disk, 68, 11, c->incompat, p.uuid,
				      &revoked, 1, -1, true);
		if (write_tx11_commit)
			jbd2_img_write_commit(fx->j_disk, 69, 11, 0,
					      c->incompat, p.uuid, tx11_sec, 0,
					      0, false, false);
	} else {
		tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
		jbd2_img_write_descriptor(fx->j_disk, 68, 11, c->incompat,
					  p.uuid, &tag11, 1, true);
		jbd2_img_write_data(fx->j_disk, 69, d11,
				    JBD2_TEST_DEFAULT_BLKSIZE);
		if (write_tx11_commit)
			jbd2_img_write_commit(fx->j_disk, 70, 11, 0,
					      c->incompat, p.uuid, tx11_sec, 0,
					      0, false, false);
	}
}

static void test_recovery_bad_meta_csum_newer_commit(struct kunit *test)
{
	const struct bad_meta_csum_case *c = test->param_value;
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	/* commit_time (200) >= last_trans_commit_time (200) -> -EFSBADCRC. */
	setup_bad_meta_csum_image(test, fx, c, true, 200);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSBADCRC);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_bad_meta_csum_older_commit_stale(struct kunit *test)
{
	const struct bad_meta_csum_case *c = test->param_value;
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	/* commit_time (199) < last_trans_commit_time (200) -> stale EOF (0). */
	setup_bad_meta_csum_image(test, fx, c, true, 199);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

static void test_recovery_bad_meta_csum_no_commit(struct kunit *test)
{
	const struct bad_meta_csum_case *c = test->param_value;
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	setup_bad_meta_csum_image(test, fx, c, false, 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

static void test_recovery_csum_v2v3_bad_commit_older_time_stale(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *d10, *d11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, c->incompat, p.uuid,
				  &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, c->incompat, p.uuid, 200,
			      0, 0, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, c->incompat, p.uuid,
				  &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, c->incompat, p.uuid, 100,
			      0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 12U);
}

static void test_recovery_csum_v2v3_bad_commit_sync(struct kunit *test)
{
	const struct csum_v2v3_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *d10, *d11;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, c->incompat, p.uuid,
				  &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, c->incompat, p.uuid, 100,
			      0, 0, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, c->incompat, p.uuid,
				  &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, c->incompat, p.uuid, 200,
			      0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 11U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

struct csum_async_case {
	const char *name;
	u32 compat;
	u32 incompat;
};

static const struct csum_async_case csum_async_cases[] = {
	{
		.name = "csum_v1_async",
		.compat = JBD2_FEATURE_COMPAT_CHECKSUM,
		.incompat = JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT,
	},
	{
		.name = "csum_v2_async",
		.compat = 0,
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT,
	},
	{
		.name = "csum_v3_async",
		.compat = 0,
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
 * Under v1/v2/v3 + ASYNC_COMMIT, a corrupt commit block on Tx N followed by a
 * valid commit block on Tx N+1 must report journal corruption (-EFSCORRUPTED,
 * j_failed_commit == N) and must not replay Tx N or Tx N+1.
 */
static void test_recovery_async_corrupt_then_valid(struct kunit *test)
{
	const struct csum_async_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;
	u32 crc10 = 0, crc11 = 0;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = c->compat;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = data10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	if (c->compat & JBD2_FEATURE_COMPAT_CHECKSUM) {
		crc10 = v1_blk_crc32(~0U, fx->j_disk, 65);
		crc10 = v1_blk_crc32(crc10, fx->j_disk, 66);
	}
	jbd2_img_write_commit(fx->j_disk, 67, 10, p.s_feature_compat,
			      p.s_feature_incompat, p.uuid, 100, 0, crc10,
			      false, true);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = data11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	if (c->compat & JBD2_FEATURE_COMPAT_CHECKSUM) {
		crc11 = v1_blk_crc32(~0U, fx->j_disk, 68);
		crc11 = v1_blk_crc32(crc11, fx->j_disk, 69);
	}
	jbd2_img_write_commit(fx->j_disk, 70, 11, p.s_feature_compat,
			      p.s_feature_incompat, p.uuid, 200, 0, crc11,
			      false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 10U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

/*
 * Under v1/v2/v3 + ASYNC_COMMIT, two consecutive corrupt commit blocks (Tx N
 * and Tx N+1) must report corruption on Tx N (-EFSCORRUPTED,
 * j_failed_commit == N) and must not overwrite end_transaction and replay Tx N.
 */
static void test_recovery_async_two_corrupt_commits(struct kunit *test)
{
	const struct csum_async_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;
	u32 crc10 = 0, crc11 = 0;
	int err;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = c->compat;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = data10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	if (c->compat & JBD2_FEATURE_COMPAT_CHECKSUM) {
		crc10 = v1_blk_crc32(~0U, fx->j_disk, 65);
		crc10 = v1_blk_crc32(crc10, fx->j_disk, 66);
	}
	jbd2_img_write_commit(fx->j_disk, 67, 10, p.s_feature_compat,
			      p.s_feature_incompat, p.uuid, 100, 0, crc10,
			      false, true);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = data11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	if (c->compat & JBD2_FEATURE_COMPAT_CHECKSUM) {
		crc11 = v1_blk_crc32(~0U, fx->j_disk, 68);
		crc11 = v1_blk_crc32(crc11, fx->j_disk, 69);
	}
	jbd2_img_write_commit(fx->j_disk, 70, 11, p.s_feature_compat,
			      p.s_feature_incompat, p.uuid, 200, 0, crc11,
			      false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	err = jbd2_test_load(fx);
	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 10U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

/*
 * Under v1/v2/v3 + ASYNC_COMMIT, a single trailing corrupt commit block with
 * no following transaction is treated as an interrupted commit: earlier valid
 * transactions replay and recovery succeeds with j_failed_commit == 0.
 */
static void test_recovery_async_corrupt_last_is_interrupted(struct kunit *test)
{
	const struct csum_async_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *data10, *data11;
	u32 crc10 = 0, crc11 = 0;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = c->compat;
	p.s_feature_incompat = c->incompat;
	jbd2_test_format(fx->j_disk, &p);

	data10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x55);
	data11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xcc);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = data10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, data10, JBD2_TEST_DEFAULT_BLKSIZE);
	if (c->compat & JBD2_FEATURE_COMPAT_CHECKSUM) {
		crc10 = v1_blk_crc32(~0U, fx->j_disk, 65);
		crc10 = v1_blk_crc32(crc10, fx->j_disk, 66);
	}
	jbd2_img_write_commit(fx->j_disk, 67, 10, p.s_feature_compat,
			      p.s_feature_incompat, p.uuid, 100, 0, crc10,
			      false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = data11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, data11, JBD2_TEST_DEFAULT_BLKSIZE);
	if (c->compat & JBD2_FEATURE_COMPAT_CHECKSUM) {
		crc11 = v1_blk_crc32(~0U, fx->j_disk, 68);
		crc11 = v1_blk_crc32(crc11, fx->j_disk, 69);
	}
	jbd2_img_write_commit(fx->j_disk, 70, 11, p.s_feature_compat,
			      p.s_feature_incompat, p.uuid, 200, 0, crc11,
			      false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_failed_commit, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x55);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_tid0_corrupt_sync_commit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag_prev, tag0;
	u8 *d_prev, *d0;

	jbd2_test_known_bug(test,
			    "TID 0 is conflated with unset in j_failed_commit and info->end_transaction");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 0xffffffffU;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3;
	jbd2_test_format(fx->j_disk, &p);

	d_prev = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	d0 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);

	tag_prev = (struct jbd2_img_tag){ .blocknr = 10, .data = d_prev };
	jbd2_img_write_descriptor(fx->j_disk, 65, 0xffffffffU,
				  p.s_feature_incompat, p.uuid, &tag_prev, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d_prev, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 0xffffffffU, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	tag0 = (struct jbd2_img_tag){ .blocknr = 11, .data = d0 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 0U, p.s_feature_incompat,
				  p.uuid, &tag0, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, d0, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 0U, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xaa);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_tid0_corrupt_async_commit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag_prev, tag0;
	u8 *d_prev, *d0;

	jbd2_test_known_bug(test,
			    "TID 0 is conflated with unset in info->end_transaction under ASYNC_COMMIT");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 0xffffffffU;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	d_prev = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	d0 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);

	tag_prev = (struct jbd2_img_tag){ .blocknr = 10, .data = d_prev };
	jbd2_img_write_descriptor(fx->j_disk, 65, 0xffffffffU,
				  p.s_feature_incompat, p.uuid, &tag_prev, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d_prev, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 0xffffffffU, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	/* Trailing corrupt TID 0 must be treated as interrupted, not replayed. */
	tag0 = (struct jbd2_img_tag){ .blocknr = 11, .data = d0 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 0U, p.s_feature_incompat,
				  p.uuid, &tag0, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, d0, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 0U, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, true);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xaa);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_tid0_corrupt_async_then_valid(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag_prev, tag0, tag1;
	u8 *d_prev, *d0, *d1;

	jbd2_test_known_bug(test,
			    "TID 0 is conflated with unset in info->end_transaction when followed by TID 1 under ASYNC_COMMIT");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 0xffffffffU;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	d_prev = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	d0 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);
	d1 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xcc);

	tag_prev = (struct jbd2_img_tag){ .blocknr = 10, .data = d_prev };
	jbd2_img_write_descriptor(fx->j_disk, 65, 0xffffffffU,
				  p.s_feature_incompat, p.uuid, &tag_prev, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d_prev, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 0xffffffffU, 0,
			      p.s_feature_incompat, p.uuid, 100, 0, 0, false,
			      false);

	/* Corrupt TID 0 followed by valid TID 1 must fail with -EFSCORRUPTED. */
	tag0 = (struct jbd2_img_tag){ .blocknr = 11, .data = d0 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 0U, p.s_feature_incompat,
				  p.uuid, &tag0, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, d0, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 0U, 0, p.s_feature_incompat,
			      p.uuid, 200, 0, 0, false, true);

	tag1 = (struct jbd2_img_tag){ .blocknr = 12, .data = d1 };
	jbd2_img_write_descriptor(fx->j_disk, 71, 1U, p.s_feature_incompat,
				  p.uuid, &tag1, 1, false);
	jbd2_img_write_data(fx->j_disk, 72, d1, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 73, 1U, 0, p.s_feature_incompat,
			      p.uuid, 300, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSCORRUPTED);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0xaa);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
}

/* -------------------------------------------------------------------------
 * 5. Read errors, fast commit replay, post-recovery sync/flush, wipe &
 *    crafted-journal robustness
 */

static void test_recovery_read_offset_past_total_len(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JMAXLEN; /* == j_total_len -> -EFSCORRUPTED */
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSCORRUPTED);
}

static void test_recovery_read_bmap_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_bmap_remap *remap;
	struct jbd2_img_tag tag;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x42);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap);
	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, 65, 1, 0, -EINVAL);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	jbd2_test_bmap_remap_install(fx, remap);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EINVAL);
	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

static void test_recovery_read_bmap_error_readahead_and_replay(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_test_bmap_remap *remap;
	struct jbd2_img_tag tags[2];
	u8 *d10, *d11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x22);
	tags[0] = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	tags[1] = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };

	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, tags, 2, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 68, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/*
	 * Fail bmap on block 67 across do_readahead(65) (with blk 66 already
	 * queued in bufs[]), do_readahead(66), and PASS_REPLAY jread(67).
	 */
	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap);
	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, 67, 1, 0, -EINVAL);
	jbd2_test_bmap_remap_add(remap, 67, 2, 0, -EINVAL);
	jbd2_test_bmap_remap_add(remap, 67, 3, 0, -EINVAL);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	jbd2_test_bmap_remap_install(fx, remap);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EINVAL);
	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x11);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_read_error_pass_scan(struct kunit *test)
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

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x55);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx->j_disk, 65, 65,
						 BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

struct fc_mutate_ctx {
	struct jbd2_test_fx *fx;
	u64 target_blk;
	enum {
		FC_MUTATE_READ_FAULT,
		FC_MUTATE_ZERO_BLK,
		FC_MUTATE_CORRUPT_TAIL_CSUM,
	} action;
	unsigned int scan_calls;
	unsigned int replay_calls;
};

static int fc_mutate_between_passes_cb(journal_t *journal,
				       struct buffer_head *bh,
				       enum passtype pass, int off,
				       tid_t expected_commit_id)
{
	struct fc_mutate_ctx *ctx = journal->j_private;

	if (pass == PASS_SCAN) {
		ctx->scan_calls++;
		invalidate_bdev(journal->j_dev);
		switch (ctx->action) {
		case FC_MUTATE_READ_FAULT:
			jbd2_test_fault_add_read(ctx->fx->j_disk,
						 ctx->target_blk,
						 ctx->target_blk,
						 BLK_STS_IOERR);
			break;
		case FC_MUTATE_ZERO_BLK:
			memset(jbd2_test_block(ctx->fx->j_disk,
					       ctx->target_blk),
			       0, ctx->fx->blocksize);
			break;
		case FC_MUTATE_CORRUPT_TAIL_CSUM: {
			u8 *b = jbd2_test_block(ctx->fx->j_disk,
						ctx->target_blk);
			struct jbd2_journal_block_tail *tail;

			tail = (struct jbd2_journal_block_tail *)
				(b + ctx->fx->blocksize - sizeof(*tail));
			tail->t_checksum ^= cpu_to_be32(0x1);
			break;
		}
		}
		return JBD2_FC_REPLAY_STOP;
	}

	if (pass == PASS_REPLAY)
		ctx->replay_calls++;
	return JBD2_FC_REPLAY_STOP;
}

/*
 * Use s_start = 256 (folio-isolated from j_sb_buffer at block 64 and the FC
 * area at 2033..2047 even on 64 KiB PAGE_SIZE) so invalidate_bdev() evicts the
 * log block between PASS_SCAN and PASS_REVOKE.
 */
static void test_recovery_read_error_pass_revoke_via_fc_hook(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	struct fc_mutate_ctx ctx = {};
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 256;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x33);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 256, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 257, payload,
			    JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 258, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	ctx.fx = fx;
	ctx.target_blk = 256;
	ctx.action = FC_MUTATE_READ_FAULT;
	fx->journal->j_private = &ctx;
	fx->journal->j_fc_replay_callback = fc_mutate_between_passes_cb;

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;

	KUNIT_EXPECT_EQ(test, ctx.scan_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.replay_calls, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

static void write_two_tx_at_256(struct kunit *test, struct jbd2_test_fx *fx)
{
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *d10, *d11;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 256;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 256, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 257, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 258, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 259, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 260, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 261, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);
}

/*
 * Assert the exact baseline j_bmap lookup sequence across PASS_SCAN (including
 * 128 KiB readahead), PASS_REVOKE, and PASS_REPLAY, then redirect the
 * PASS_REVOKE and PASS_REPLAY lookups of block 259 to an uncached faulty block.
 */
static void test_recovery_read_error_later_passes_via_bmap_remap(struct kunit *test)
{
	struct jbd2_test_fx *fx_base, *fx_revoke, *fx_replay;
	struct jbd2_test_bmap_remap *remap_base, *remap_revoke, *remap_replay;
	unsigned int i, occ_259 = 0;

	/* 1. Baseline run: record and assert exact lookup sequence. */
	fx_base = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
				      0, 0);
	write_two_tx_at_256(test, fx_base);

	remap_base = kunit_kzalloc(test, sizeof(*remap_base), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap_base);
	jbd2_test_bmap_remap_init(remap_base, 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_base), 0);
	jbd2_test_bmap_remap_install(fx_base, remap_base);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx_base), 0);
	fx_base->journal->j_bmap = NULL;
	fx_base->bmap_remap = NULL;

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_base->fs_disk, 10)[0],
			(u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_base->fs_disk, 11)[0],
			(u8)0x11);

	/*
	 * Expected baseline (1 KiB blocks, 128-block readahead from 256):
	 *   [0]       256 (PASS_SCAN jread)
	 *   [1..128]  256..383 (do_readahead; [4] = 259 occ 1)
	 *   [129]     258 (PASS_SCAN Tx 10 commit)
	 *   [130]     259 (PASS_SCAN Tx 11 desc, occ 2)
	 *   [131]     261 (PASS_SCAN Tx 11 commit)
	 *   [132]     262 (PASS_SCAN zero EOF)
	 *   [133..136] 256, 258, 259 (occ 3), 261 (PASS_REVOKE)
	 *   [137..142] 256, 257, 258, 259 (occ 4), 260, 261 (PASS_REPLAY)
	 */
	KUNIT_ASSERT_EQ(test, remap_base->total_calls, 143U);
	KUNIT_ASSERT_EQ(test, remap_base->log_count, 143U);
	for (i = 0; i < remap_base->log_count; i++) {
		if (remap_base->log[i] == 259)
			occ_259++;
	}
	KUNIT_ASSERT_EQ(test, occ_259, 4U);
	KUNIT_ASSERT_EQ(test, remap_base->log[4], 259ULL);
	KUNIT_ASSERT_EQ(test, remap_base->log[130], 259ULL);
	KUNIT_ASSERT_EQ(test, remap_base->log[135], 259ULL);
	KUNIT_ASSERT_EQ(test, remap_base->log[140], 259ULL);

	/* 2. Redirect PASS_REVOKE lookup (occ 3) of blk 259 to faulty 600. */
	fx_revoke = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					0, 0);
	write_two_tx_at_256(test, fx_revoke);
	remap_revoke = kunit_kzalloc(test, sizeof(*remap_revoke), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap_revoke);
	jbd2_test_bmap_remap_init(remap_revoke, 0);
	jbd2_test_bmap_remap_add(remap_revoke, 259, 3, 600, 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_revoke), 0);
	jbd2_test_bmap_remap_install(fx_revoke, remap_revoke);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx_revoke->j_disk, 600, 600,
						 BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx_revoke), -EIO);
	fx_revoke->journal->j_bmap = NULL;
	fx_revoke->bmap_remap = NULL;
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_revoke->fs_disk, 10)[0],
			(u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_revoke->fs_disk, 11)[0],
			(u8)0x00);

	/* 3. Redirect PASS_REPLAY lookup (occ 4) of blk 259 to faulty 600. */
	fx_replay = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					0, 0);
	write_two_tx_at_256(test, fx_replay);
	remap_replay = kunit_kzalloc(test, sizeof(*remap_replay), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap_replay);
	jbd2_test_bmap_remap_init(remap_replay, 0);
	jbd2_test_bmap_remap_add(remap_replay, 259, 4, 600, 0);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx_replay), 0);
	jbd2_test_bmap_remap_install(fx_replay, remap_replay);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx_replay->j_disk, 600, 600,
						 BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx_replay), -EIO);
	fx_replay->journal->j_bmap = NULL;
	fx_replay->bmap_remap = NULL;
	/* Tx 10 already replayed before Tx 11 failed in PASS_REPLAY. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_replay->fs_disk, 10)[0],
			(u8)0x10);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx_replay->fs_disk, 11)[0],
			(u8)0x00);
}

static void test_recovery_read_error_data_block_in_replay(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tags[3];
	u8 *d[3];
	int i;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	for (i = 0; i < 3; i++) {
		d[i] = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE,
					   (u8)(0x11 * (i + 1)));
		tags[i] = (struct jbd2_img_tag){
			.blocknr = 10 + i,
			.data = d[i],
		};
	}

	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, tags, 3, false);
	jbd2_img_write_data(fx->j_disk, 66, d[0], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 67, d[1], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_data(fx->j_disk, 68, d[2], JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 69, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx->j_disk, 67, 67,
						 BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x11);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x33);
}

static void test_recovery_block_changed_between_scan_and_revoke(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	struct fc_mutate_ctx ctx = {};
	u8 *d10, *d11;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 256;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 256, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 257, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 258, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 259, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 260, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 261, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	ctx.fx = fx;
	ctx.target_blk = 259;
	ctx.action = FC_MUTATE_ZERO_BLK;
	fx->journal->j_private = &ctx;
	fx->journal->j_fc_replay_callback = fc_mutate_between_passes_cb;

	/* PASS_REVOKE stops at TID 11 instead of 12 -> -EIO. */
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;

	KUNIT_EXPECT_EQ(test, ctx.scan_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.replay_calls, 0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_desc_csum_corrupted_after_scan(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10;
	struct fc_mutate_ctx ctx = {};
	u8 *d10;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 256;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x10);
	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 256, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 257, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 258, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	ctx.fx = fx;
	ctx.target_blk = 256;
	ctx.action = FC_MUTATE_CORRUPT_TAIL_CSUM;
	fx->journal->j_private = &ctx;
	fx->journal->j_fc_replay_callback = fc_mutate_between_passes_cb;

	/* Descriptor tail checksum corrupted after PASS_SCAN -> -EFSBADCRC. */
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EFSBADCRC);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
}

struct v1_read_err_case {
	const char *name;
	unsigned int nr_data_blks;
};

static const struct v1_read_err_case v1_read_err_cases[] = {
	{ .name = "two_blk_tx", .nr_data_blks = 2 },
	{ .name = "one_blk_tx", .nr_data_blks = 1 },
};

static void v1_read_err_case_desc(const struct v1_read_err_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_v1_read_err, v1_read_err_cases, v1_read_err_case_desc);

static void test_recovery_v1_calc_chksums_read_error(struct kunit *test)
{
	const struct v1_read_err_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tx11_tags[2];
	u8 *d10, *d11, *d12;
	u32 crc;

	jbd2_test_known_bug(test,
			    "v1 calc_chksums() read error breaks out of switch instead of failing recovery with -EIO");

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_feature_compat = JBD2_FEATURE_COMPAT_CHECKSUM;
	p.s_feature_incompat = 0;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x11);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x22);
	d12 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x33);

	/* Valid Tx 10. */
	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, 0, p.uuid, &tag10, 1,
				  false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	crc = v1_blk_crc32(~0U, fx->j_disk, 65);
	crc = v1_blk_crc32(crc, fx->j_disk, 66);
	jbd2_img_write_commit(fx->j_disk, 67, 10, p.s_feature_compat, 0, p.uuid,
			      100, 0, crc, false, false);

	/* Tx 11 with 1 or 2 data blocks; sticky READ fault on blk 69. */
	tx11_tags[0] = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	tx11_tags[1] = (struct jbd2_img_tag){ .blocknr = 12, .data = d12 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, 0, p.uuid, tx11_tags,
				  c->nr_data_blks, false);
	jbd2_img_write_data(fx->j_disk, 69, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	crc = v1_blk_crc32(~0U, fx->j_disk, 68);
	crc = v1_blk_crc32(crc, fx->j_disk, 69);
	if (c->nr_data_blks == 2) {
		jbd2_img_write_data(fx->j_disk, 70, d12,
				    JBD2_TEST_DEFAULT_BLKSIZE);
		crc = v1_blk_crc32(crc, fx->j_disk, 70);
	}
	jbd2_img_write_commit(fx->j_disk, 69 + c->nr_data_blks, 11,
			      p.s_feature_compat, 0, p.uuid, 101, 0, crc, false,
			      false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx->j_disk, 69, 69,
						 BLK_STS_IOERR),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
}

struct fc_replay_rec {
	unsigned int scan_calls;
	unsigned int revoke_calls;
	unsigned int replay_calls;
	int max_scan_off;
	int max_replay_off;
	int stop_at_off;	/* -1 = continue all */
	int scan_err_at_off;	/* -1 = none */
	int replay_err_at_off;	/* -1 = none */
	int inject_err;
	bool bad_tid;
	bool bad_off_order;
	bool bad_marker;
	tid_t expected_tid;
};

static int fc_replay_driver_cb(journal_t *journal, struct buffer_head *bh,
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
		if (off != (int)rec->scan_calls)
			rec->bad_off_order = true;
		rec->scan_calls++;
		if (off > rec->max_scan_off)
			rec->max_scan_off = off;
		if (rec->scan_err_at_off >= 0 && off == rec->scan_err_at_off)
			return rec->inject_err;
		break;
	case PASS_REVOKE:
		rec->revoke_calls++;
		break;
	case PASS_REPLAY:
		if (off != (int)rec->replay_calls)
			rec->bad_off_order = true;
		rec->replay_calls++;
		if (off > rec->max_replay_off)
			rec->max_replay_off = off;
		if (rec->replay_err_at_off >= 0 &&
		    off == rec->replay_err_at_off)
			return rec->inject_err;
		break;
	}

	if (rec->stop_at_off >= 0 && off == rec->stop_at_off)
		return JBD2_FC_REPLAY_STOP;

	return JBD2_FC_REPLAY_CONTINUE;
}

static void setup_fc_image(struct kunit *test, struct jbd2_test_fx *fx)
{
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload, *fc_blk;
	unsigned long blk;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	p.s_num_fc_blks = 16;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3 |
			       JBD2_FEATURE_INCOMPAT_FAST_COMMIT;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x77);
	fc_blk = kunit_kzalloc(test, JBD2_TEST_DEFAULT_BLKSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fc_blk);

	tag = (struct jbd2_img_tag){ .blocknr = 15, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	/*
	 * With s_maxlen = 2048 and s_num_fc_blks = 16: j_last = 2032,
	 * j_fc_first = 2033, j_fc_last = 2048 -> 15 usable FC blocks.
	 */
	for (blk = 0; blk < 15; blk++) {
		memset(fc_blk, (u8)(0x40 + blk), JBD2_TEST_DEFAULT_BLKSIZE);
		jbd2_img_write_fc_block(fx->j_disk, 2033 + blk, fc_blk,
					JBD2_TEST_DEFAULT_BLKSIZE);
	}
}

static void test_recovery_fc_null_callback_noop(struct kunit *test)
{
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	setup_fc_image(test, fx);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_NULL(test, fx->journal->j_fc_replay_callback);
	/* Fault the entire FC area to prove NULL callback reads nothing. */
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx->j_disk, 2033, 2047,
						 BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 15)[0], (u8)0x77);
}

static void test_recovery_fc_stop_early(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct fc_replay_rec rec = {
		.max_scan_off = -1,
		.max_replay_off = -1,
		.stop_at_off = 2,
		.scan_err_at_off = -1,
		.replay_err_at_off = -1,
		.expected_tid = 11,
	};

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	setup_fc_image(test, fx);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_private = &rec;
	fx->journal->j_fc_replay_callback = fc_replay_driver_cb;

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;

	KUNIT_EXPECT_EQ(test, rec.scan_calls, 3U);
	KUNIT_EXPECT_EQ(test, rec.revoke_calls, 0U);
	KUNIT_EXPECT_EQ(test, rec.replay_calls, 3U);
	KUNIT_EXPECT_EQ(test, rec.max_scan_off, 2);
	KUNIT_EXPECT_EQ(test, rec.max_replay_off, 2);
	KUNIT_EXPECT_FALSE(test, rec.bad_tid);
	KUNIT_EXPECT_FALSE(test, rec.bad_off_order);
	KUNIT_EXPECT_FALSE(test, rec.bad_marker);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 15)[0], (u8)0x77);
}

enum fc_err_kind {
	FC_ERR_SCAN_CB,
	FC_ERR_REPLAY_CB,
	FC_ERR_READ_IO,
};

struct fc_err_case {
	const char *name;
	enum fc_err_kind kind;
	int expected_err;
};

static const struct fc_err_case fc_err_cases[] = {
	{
		.name = "scan_cb_err",
		.kind = FC_ERR_SCAN_CB,
		.expected_err = -EUCLEAN,
	},
	{
		.name = "replay_cb_err",
		.kind = FC_ERR_REPLAY_CB,
		.expected_err = -EUCLEAN,
	},
	{
		.name = "fc_read_err",
		.kind = FC_ERR_READ_IO,
		.expected_err = -EIO,
	},
};

static void fc_err_case_desc(const struct fc_err_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(jbd2_fc_err, fc_err_cases, fc_err_case_desc);

static void test_recovery_fc_error_propagation(struct kunit *test)
{
	const struct fc_err_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct fc_replay_rec rec = {
		.max_scan_off = -1,
		.max_replay_off = -1,
		.stop_at_off = 0,
		.scan_err_at_off = -1,
		.replay_err_at_off = -1,
		.inject_err = c->expected_err,
		.expected_tid = 11,
	};

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	setup_fc_image(test, fx);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	switch (c->kind) {
	case FC_ERR_SCAN_CB:
		rec.stop_at_off = -1;
		rec.scan_err_at_off = 1;
		break;
	case FC_ERR_REPLAY_CB:
		rec.stop_at_off = 0;
		rec.replay_err_at_off = 0;
		break;
	case FC_ERR_READ_IO:
		rec.stop_at_off = 0;
		KUNIT_ASSERT_GE(test,
				jbd2_test_fault_add_read(fx->j_disk, 2033, 2033,
							 BLK_STS_IOERR),
				0);
		break;
	}

	fx->journal->j_private = &rec;
	fx->journal->j_fc_replay_callback = fc_replay_driver_cb;

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), c->expected_err);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;

	if (c->kind == FC_ERR_SCAN_CB) {
		KUNIT_EXPECT_EQ(test, rec.scan_calls, 2U);
		KUNIT_EXPECT_EQ(test, rec.replay_calls, 0U);
		KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 15)[0],
				(u8)0x00);
	} else if (c->kind == FC_ERR_REPLAY_CB) {
		KUNIT_EXPECT_EQ(test, rec.scan_calls, 1U);
		KUNIT_EXPECT_EQ(test, rec.replay_calls, 1U);
	} else {
		KUNIT_EXPECT_EQ(test, rec.scan_calls, 0U);
		KUNIT_EXPECT_EQ(test, rec.replay_calls, 0U);
	}
}

/*
 * Fast-commit replay must stop at j_fc_last (exclusive) rather than attempting
 * to read block j_fc_last == j_total_len when the entire fast-commit area is
 * filled and the callback returns JBD2_FC_REPLAY_CONTINUE on every block.
 */
static void test_recovery_fc_full_area_bounds(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct fc_replay_rec rec = {
		.max_scan_off = -1,
		.max_replay_off = -1,
		.stop_at_off = -1,
		.scan_err_at_off = -1,
		.replay_err_at_off = -1,
		.expected_tid = 11,
	};
	const unsigned int nr_usable = 15;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	setup_fc_image(test, fx);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_first, 2033UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_fc_last, 2048UL);
	fx->journal->j_private = &rec;
	fx->journal->j_fc_replay_callback = fc_replay_driver_cb;

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	fx->journal->j_fc_replay_callback = NULL;
	fx->journal->j_private = fx;

	KUNIT_EXPECT_EQ(test, rec.scan_calls, nr_usable);
	KUNIT_EXPECT_EQ(test, rec.revoke_calls, 0U);
	KUNIT_EXPECT_EQ(test, rec.replay_calls, nr_usable);
	KUNIT_EXPECT_EQ(test, rec.max_scan_off, (int)(nr_usable - 1));
	KUNIT_EXPECT_EQ(test, rec.max_replay_off, (int)(nr_usable - 1));
	KUNIT_EXPECT_FALSE(test, rec.bad_tid);
	KUNIT_EXPECT_FALSE(test, rec.bad_off_order);
	KUNIT_EXPECT_FALSE(test, rec.bad_marker);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 15)[0], (u8)0x77);
}

static void write_sep_single_tx(struct kunit *test, struct jbd2_test_fx *fx,
				u8 fill)
{
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	u8 *payload;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SEP_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, fill);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 1, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 2, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 3, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);
}

static void test_recovery_post_sync_blockdev_write_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	write_sep_single_tx(test, fx, 0xaa);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_WRITE,
						  true, 10, 10, 0,
						  BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
}

static void test_recovery_post_fs_dev_errseq_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, true);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SEP_JFIRST; /* empty dirty log -> 0 fs writes */
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);

	/*
	 * Inject a writeback error on j_fs_dev after open() snapshotted
	 * j_fs_dev_wb_err, then consume AS_EIO via sync_blockdev() so that
	 * recovery's sync_blockdev() returns 0 and jbd2_check_fs_dev_write_error()
	 * is the check that catches the errseq error.
	 */
	mapping_set_error(fx->fs_disk->bdev->bd_mapping, -EIO);
	KUNIT_EXPECT_EQ(test, sync_blockdev(fx->fs_disk->bdev), -EIO);
	KUNIT_EXPECT_EQ(test, sync_blockdev(fx->fs_disk->bdev), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
}

static void test_recovery_post_barrier_flush_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	write_sep_single_tx(test, fx, 0x44);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_FLUSH,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);
	jbd2_test_io_log_reset(fx->fs_disk);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), -EIO);
	KUNIT_EXPECT_GE(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
					       true),
			1U);
}

static void test_recovery_post_no_barrier_skips_flush(struct kunit *test)
{
	struct jbd2_test_fx *fx;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, true, 0, 0);
	write_sep_single_tx(test, fx, 0x45);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_BARRIER, 0UL);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_write(fx->fs_disk, JBD2_IO_FLUSH,
						  false, 0, 0, 0,
						  BLK_STS_IOERR),
			0);
	jbd2_test_io_log_reset(fx->fs_disk);

	KUNIT_EXPECT_EQ(test, jbd2_test_load(fx), 0);
	jbd2_test_fault_clear(fx->fs_disk);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->fs_disk, JBD2_IO_FLUSH,
					       true),
			0U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x45);
}

static void test_recovery_post_reset_rewrites_sb(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag;
	journal_superblock_t *disk_sb;
	u8 *payload;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	payload = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0x88);
	tag = (struct jbd2_img_tag){ .blocknr = 10, .data = payload };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, payload, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_sequence), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 65U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_checksum),
			be32_to_cpu(jbd2_test_sb_csum(disk_sb)));
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       JBD2_TEST_SINGLE_SB_BLK,
					       REQ_FUA, true));
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_LOADED, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_FALSE(test, is_journal_aborted(fx->journal));
}

static void test_recovery_wipe_clean_journal(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_start = 0;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 1), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_READ, true),
			0U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
}

static void write_two_dirty_txns_at_65(struct kunit *test,
				       struct jbd2_test_fx *fx)
{
	struct jbd2_test_sb_params p;
	struct jbd2_img_tag tag10, tag11;
	u8 *d10, *d11;

	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = JBD2_TEST_SINGLE_JFIRST;
	jbd2_test_format(fx->j_disk, &p);

	d10 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xaa);
	d11 = alloc_pattern_block(test, JBD2_TEST_DEFAULT_BLKSIZE, 0xbb);

	tag10 = (struct jbd2_img_tag){ .blocknr = 10, .data = d10 };
	jbd2_img_write_descriptor(fx->j_disk, 65, 10, p.s_feature_incompat,
				  p.uuid, &tag10, 1, false);
	jbd2_img_write_data(fx->j_disk, 66, d10, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 67, 10, 0, p.s_feature_incompat,
			      p.uuid, 100, 0, 0, false, false);

	tag11 = (struct jbd2_img_tag){ .blocknr = 11, .data = d11 };
	jbd2_img_write_descriptor(fx->j_disk, 68, 11, p.s_feature_incompat,
				  p.uuid, &tag11, 1, false);
	jbd2_img_write_data(fx->j_disk, 69, d11, JBD2_TEST_DEFAULT_BLKSIZE);
	jbd2_img_write_commit(fx->j_disk, 70, 11, 0, p.s_feature_incompat,
			      p.uuid, 101, 0, 0, false, false);
}

static void test_recovery_wipe_dirty_nowrite(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	write_two_dirty_txns_at_65(test, fx);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 0), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 71UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 65U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_wipe_dirty_write(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	journal_superblock_t *disk_sb;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	write_two_dirty_txns_at_65(test, fx);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 1), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 0UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 71UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 13U);
	KUNIT_EXPECT_NE(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	KUNIT_EXPECT_TRUE(test,
			  jbd2_test_io_log_has(fx->j_disk, JBD2_IO_WRITE, true,
					       JBD2_TEST_SINGLE_SB_BLK,
					       REQ_FUA, true));

	disk_sb = (journal_superblock_t *)jbd2_test_block(fx->j_disk,
							  JBD2_TEST_SINGLE_SB_BLK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_start), 0U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(disk_sb->s_head), 71U);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_recovery_wipe_scan_read_error(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	tid_t seq_before;

	fx = jbd2_test_fx_create(test, JBD2_TEST_DEFAULT_BLKSIZE, false, 0, 0);
	jbd2_test_sb_params_default(&p, JBD2_TEST_DEFAULT_BLKSIZE, false);
	p.s_sequence = 10;
	p.s_start = 200;
	jbd2_test_format(fx->j_disk, &p);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	seq_before = fx->journal->j_transaction_sequence;
	KUNIT_EXPECT_EQ(test, seq_before, 0U);
	KUNIT_ASSERT_GE(test,
			jbd2_test_fault_add_read(fx->j_disk, 200, 200,
						 BLK_STS_IOERR),
			0);

	KUNIT_EXPECT_EQ(test, jbd2_journal_wipe(fx->journal, 0), -EIO);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, 65UL);
	KUNIT_EXPECT_EQ(test, fx->journal->j_transaction_sequence, 1U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_tail, 0UL);
}

/*
 * A valid 1024-block (4 KiB) journal filled with a cycle of descriptors and a
 * revoke block for the same TID (never reaching a commit block):
 *   blk 1:    510 tags -> advances to 512 (33 bmap calls incl. 32 readahead)
 *   blk 512:  510 tags -> advances to 1023 (33 bmap calls incl. 32 readahead)
 *   blk 1023: empty revoke (r_count = 16) -> wraps to 1 (2 bmap calls)
 * One full lap is 68 bmap calls. Bounded with max_calls = 128 so an unbounded
 * PASS_SCAN cannot hang KUnit even when run_known_bugs=1.
 */
static void test_recovery_crafted_unbounded_scan_loop(struct kunit *test)
{
	struct jbd2_test_disk *j_disk, *fs_disk;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct custom_tag_spec *tags;
	struct jbd2_test_bmap_remap *remap;
	unsigned int i;
	int err;

	jbd2_test_known_bug(test,
			    "PASS_SCAN loops unboundedly on a crafted log that never advances next_commit_ID");

	j_disk = jbd2_test_disk_create(test, 4096, 1024, 0);
	fs_disk = jbd2_test_disk_create(test, 4096, 64, 0);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk, 0, 1024);

	jbd2_test_sb_params_default(&p, 4096, true);
	p.sb_blk = 0;
	p.s_first = 1;
	p.s_maxlen = 1024;
	p.s_sequence = 10;
	p.s_start = 1;
	p.s_head = 1;
	p.s_feature_incompat = JBD2_FEATURE_INCOMPAT_REVOKE;
	jbd2_test_format(j_disk, &p);

	tags = kunit_kcalloc(test, 510, sizeof(*tags), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tags);
	for (i = 0; i < 510; i++) {
		tags[i].blocknr = 10;
		tags[i].flags = JBD2_FLAG_SAME_UUID;
	}
	tags[509].flags |= JBD2_FLAG_LAST_TAG;

	write_custom_descriptor(test, j_disk, 1, 10, p.s_feature_incompat,
				p.uuid, tags, 510, false);
	write_custom_descriptor(test, j_disk, 512, 10, p.s_feature_incompat,
				p.uuid, tags, 510, false);
	jbd2_img_write_revoke(j_disk, 1023, 10, p.s_feature_incompat, p.uuid,
			      NULL, 0, 16, false);

	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap);
	jbd2_test_bmap_remap_init(remap, 128);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	jbd2_test_bmap_remap_install(fx, remap);

	err = jbd2_test_load(fx);
	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;

	KUNIT_EXPECT_EQ(test, err, -EFSCORRUPTED);
	KUNIT_EXPECT_LE(test, remap->total_calls, 128U);
}

static struct kunit_case jbd2_recovery_test_cases[] = {
	/* 1. Clean journals & end-of-log detection */
	KUNIT_CASE_PARAM(test_recovery_clean_s_start_zero,
			 jbd2_clean_seq_gen_params),
	KUNIT_CASE(test_recovery_empty_dirty_log),
	KUNIT_CASE(test_recovery_single_complete_txn),
	KUNIT_CASE(test_recovery_three_complete_txns),
	KUNIT_CASE(test_recovery_trailing_uncommitted_txn_ignored),
	KUNIT_CASE_PARAM(test_recovery_end_of_log_stop_conditions,
			 jbd2_eol_stop_gen_params),
	KUNIT_CASE(test_recovery_revoke_only_txn),
	KUNIT_CASE(test_recovery_multi_descriptor_txn),

	/* 2. Log wrap, TID wrap, tags & replay content */
	KUNIT_CASE(test_recovery_wrap_desc_in_last_block),
	KUNIT_CASE(test_recovery_wrap_data_straddling_j_last),
	KUNIT_CASE(test_recovery_wrap_commit_in_last_block),
	KUNIT_CASE(test_recovery_wrap_fast_commit_at_j_last),
	KUNIT_CASE(test_recovery_tid_wraparound_and_revoke),
	KUNIT_CASE_PARAM(test_recovery_all_tag_sizes,
			 jbd2_tag_size_gen_params),
	KUNIT_CASE(test_recovery_tags_missing_last_tag),
	KUNIT_CASE(test_recovery_tags_every_tag_with_uuid),
	KUNIT_CASE(test_recovery_tags_exact_usable_limit),
	KUNIT_CASE(test_recovery_tags_64bit_high_blocknr_sparse),
	KUNIT_CASE(test_recovery_replay_exact_bytes_and_overwrite),
	KUNIT_CASE(test_recovery_replay_escape_restores_magic),
	KUNIT_CASE(test_recovery_replay_deleted_flag_ignored),

	/* 3. Revoke records during recovery */
	KUNIT_CASE_PARAM(test_recovery_revoke_rcount_bounds,
			 jbd2_revoke_bound_gen_params),
	KUNIT_CASE_PARAM(test_recovery_revoke_trailing_partial_record,
			 jbd2_revoke_partial_gen_params),
	KUNIT_CASE_PARAM(test_recovery_revoke_rcount_below_header,
			 jbd2_revoke_small_rcount_gen_params),
	KUNIT_CASE(test_recovery_revoke_large_table_alloc_and_restore),
	KUNIT_CASE(test_recovery_revoke_stale_bad_csum_and_rcount),

	/* 4. Checksums (v1, v2, v3) & ASYNC_COMMIT decision tree */
	KUNIT_CASE(test_recovery_csum_v1_valid),
	KUNIT_CASE(test_recovery_csum_v1_unused_zero_fields),
	KUNIT_CASE(test_recovery_csum_v1_bad_sync_commit),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_valid,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_mismatched_uuid,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_partial_commit_block,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_bad_tag_csum,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_revoked_bad_tag_csum,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_bad_meta_csum_newer_commit,
			 jbd2_bad_meta_csum_gen_params),
	KUNIT_CASE_PARAM(test_recovery_bad_meta_csum_older_commit_stale,
			 jbd2_bad_meta_csum_gen_params),
	KUNIT_CASE_PARAM(test_recovery_bad_meta_csum_no_commit,
			 jbd2_bad_meta_csum_gen_params),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_bad_commit_older_time_stale,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_csum_v2v3_bad_commit_sync,
			 jbd2_csum_v2v3_gen_params),
	KUNIT_CASE_PARAM(test_recovery_async_corrupt_then_valid,
			 jbd2_csum_async_gen_params),
	KUNIT_CASE_PARAM(test_recovery_async_two_corrupt_commits,
			 jbd2_csum_async_gen_params),
	KUNIT_CASE_PARAM(test_recovery_async_corrupt_last_is_interrupted,
			 jbd2_csum_async_gen_params),
	KUNIT_CASE(test_recovery_tid0_corrupt_sync_commit),
	KUNIT_CASE(test_recovery_tid0_corrupt_async_commit),
	KUNIT_CASE(test_recovery_tid0_corrupt_async_then_valid),

	/* 5. Read errors, FC replay, post-recovery, wipe & crafted */
	KUNIT_CASE(test_recovery_read_offset_past_total_len),
	KUNIT_CASE(test_recovery_read_bmap_error),
	KUNIT_CASE(test_recovery_read_bmap_error_readahead_and_replay),
	KUNIT_CASE(test_recovery_read_error_pass_scan),
	KUNIT_CASE(test_recovery_read_error_pass_revoke_via_fc_hook),
	KUNIT_CASE(test_recovery_read_error_later_passes_via_bmap_remap),
	KUNIT_CASE(test_recovery_read_error_data_block_in_replay),
	KUNIT_CASE(test_recovery_block_changed_between_scan_and_revoke),
	KUNIT_CASE(test_recovery_desc_csum_corrupted_after_scan),
	KUNIT_CASE_PARAM(test_recovery_v1_calc_chksums_read_error,
			 jbd2_v1_read_err_gen_params),
	KUNIT_CASE(test_recovery_fc_null_callback_noop),
	KUNIT_CASE(test_recovery_fc_stop_early),
	KUNIT_CASE_PARAM(test_recovery_fc_error_propagation,
			 jbd2_fc_err_gen_params),
	KUNIT_CASE(test_recovery_fc_full_area_bounds),
	KUNIT_CASE(test_recovery_post_sync_blockdev_write_error),
	KUNIT_CASE(test_recovery_post_fs_dev_errseq_error),
	KUNIT_CASE(test_recovery_post_barrier_flush_error),
	KUNIT_CASE(test_recovery_post_no_barrier_skips_flush),
	KUNIT_CASE(test_recovery_post_reset_rewrites_sb),
	KUNIT_CASE(test_recovery_wipe_clean_journal),
	KUNIT_CASE(test_recovery_wipe_dirty_nowrite),
	KUNIT_CASE(test_recovery_wipe_dirty_write),
	KUNIT_CASE(test_recovery_wipe_scan_read_error),
	KUNIT_CASE(test_recovery_crafted_unbounded_scan_loop),
	{}
};

static struct kunit_suite jbd2_recovery_test_suite = {
	.name = "jbd2_recovery_test",
	.test_cases = jbd2_recovery_test_cases,
};

kunit_test_suites(&jbd2_recovery_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/recovery.c");
MODULE_LICENSE("GPL");
