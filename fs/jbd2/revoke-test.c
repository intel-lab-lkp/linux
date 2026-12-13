// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for fs/jbd2/revoke.c.
 */

#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/fs.h>
#include <linux/jbd2.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "jbd2-test-lib.h"

/* -------------------------------------------------------------------------
 * Helpers
 */

struct revoke_noio_ctx {
	journal_t *journal;
	struct jbd2_revoke_table_s *extra_table;
};

static void revoke_noio_cleanup(void *data)
{
	struct revoke_noio_ctx *ctx = data;
	journal_t *j = ctx->journal;

	if (!j)
		return;

	if (ctx->extra_table) {
		j->j_revoke = ctx->extra_table;
		jbd2_journal_clear_revoke(j);
		jbd2_journal_destroy_revoke_table(ctx->extra_table);
		ctx->extra_table = NULL;
		j->j_revoke = NULL;
	}

	if (j->j_revoke_table[0]) {
		j->j_revoke = j->j_revoke_table[0];
		jbd2_journal_clear_revoke(j);
	}
	if (j->j_revoke_table[1]) {
		j->j_revoke = j->j_revoke_table[1];
		jbd2_journal_clear_revoke(j);
	}
	if (j->j_revoke_table[0] || j->j_revoke_table[1]) {
		jbd2_journal_destroy_revoke(j);
		j->j_revoke_table[0] = NULL;
		j->j_revoke_table[1] = NULL;
	}
}

static struct revoke_noio_ctx *revoke_noio_setup(struct kunit *test,
						 int hash_size)
{
	struct revoke_noio_ctx *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->journal = kunit_kzalloc(test, sizeof(*ctx->journal), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->journal);

	if (hash_size > 0)
		KUNIT_ASSERT_EQ(test,
				jbd2_journal_init_revoke(ctx->journal,
							 hash_size),
				0);
	else
		spin_lock_init(&ctx->journal->j_revoke_lock);

	ret = kunit_add_action_or_reset(test, revoke_noio_cleanup, ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return ctx;
}

static struct jbd2_test_fx *
revoke_open_loaded_journal(struct kunit *test, u32 blocksize,
			   bool separate_disk, u32 incompat, u32 s_sequence,
			   u8 uuid_out[16])
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;

	fx = jbd2_test_fx_create(test, blocksize, separate_disk, 0, 0);
	jbd2_test_sb_params_default(&p, blocksize, separate_disk);
	p.s_sequence = s_sequence;
	p.s_feature_incompat = incompat;
	jbd2_test_format(fx->j_disk, &p);
	if (uuid_out)
		memcpy(uuid_out, p.uuid, 16);

	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	fx->journal->j_flags |= JBD2_BARRIER;
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);
	return fx;
}

static u64 revoke_read_blk_entry(const u8 *raw, size_t off, bool is_64bit)
{
	__be64 val64;
	__be32 val32;

	if (is_64bit) {
		memcpy(&val64, raw + off, sizeof(val64));
		return be64_to_cpu(val64);
	}
	memcpy(&val32, raw + off, sizeof(val32));
	return be32_to_cpu(val32);
}

static int worker_force_commit_fn(void *arg)
{
	return jbd2_journal_force_commit(arg);
}

struct wait_commit_arg {
	journal_t *journal;
	tid_t tid;
};

static int worker_wait_commit_fn(void *arg)
{
	struct wait_commit_arg *a = arg;

	return jbd2_log_wait_commit(a->journal, a->tid);
}

/* -------------------------------------------------------------------------
 * 1. Table lifecycle & recovery set/test/clear semantics (no I/O)
 */

static void test_revoke_init_destroy_dual_tables(struct kunit *test)
{
	struct revoke_noio_ctx *ctx;
	journal_t *j;

	ctx = revoke_noio_setup(test, 16);
	j = ctx->journal;

	KUNIT_EXPECT_NOT_NULL(test, j->j_revoke_table[0]);
	KUNIT_EXPECT_NOT_NULL(test, j->j_revoke_table[1]);
	KUNIT_EXPECT_PTR_NE(test, j->j_revoke_table[0], j->j_revoke_table[1]);
	KUNIT_EXPECT_PTR_EQ(test, j->j_revoke, j->j_revoke_table[1]);

	/* Switching alternates active table 1 -> 0 -> 1 -> 0. */
	jbd2_journal_switch_revoke_table(j);
	KUNIT_EXPECT_PTR_EQ(test, j->j_revoke, j->j_revoke_table[0]);

	jbd2_journal_switch_revoke_table(j);
	KUNIT_EXPECT_PTR_EQ(test, j->j_revoke, j->j_revoke_table[1]);

	jbd2_journal_switch_revoke_table(j);
	KUNIT_EXPECT_PTR_EQ(test, j->j_revoke, j->j_revoke_table[0]);

	jbd2_journal_destroy_revoke(j);
	KUNIT_EXPECT_NULL(test, j->j_revoke);
	j->j_revoke_table[0] = NULL;
	j->j_revoke_table[1] = NULL;
}

struct table_size_case {
	const char *name;
	int hash_size;
};

/*
 * Size 1 is intentionally excluded because hash_shift == 0 invokes
 * hash_64(block, 0) with undefined right-shift-by-64 behaviour.
 */
static const struct table_size_case table_size_cases[] = {
	{ .name = "size_2",		.hash_size = 2 },
	{ .name = "size_10_nonpow2",	.hash_size = 10 },
	{ .name = "size_16",		.hash_size = 16 },
	{ .name = "size_256",		.hash_size = 256 },
	{ .name = "size_4096",		.hash_size = 4096 },
};

static void table_size_case_desc(const struct table_size_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(revoke_table_size, table_size_cases, table_size_case_desc);

static void test_revoke_standalone_table_sizes(struct kunit *test)
{
	static const u64 sample_blks[] = {
		0ULL, 1ULL, 7ULL, 42ULL, 255ULL, 4097ULL,
		0x10000002aULL, 0x20000002aULL, ~0ULL,
	};
	const struct table_size_case *c = test->param_value;
	struct revoke_noio_ctx *ctx;
	struct jbd2_revoke_table_s *table;
	journal_t *j;
	size_t i;

	ctx = revoke_noio_setup(test, 0);
	j = ctx->journal;

	table = jbd2_journal_init_revoke_table(c->hash_size);
	KUNIT_ASSERT_NOT_NULL(test, table);
	ctx->extra_table = table;
	j->j_revoke = table;

	for (i = 0; i < ARRAY_SIZE(sample_blks); i++) {
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_set_revoke(j, sample_blks[i],
							10U + (tid_t)i),
				0);
	}

	for (i = 0; i < ARRAY_SIZE(sample_blks); i++) {
		tid_t seq = 10U + (tid_t)i;

		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, sample_blks[i],
							 seq),
				1);
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, sample_blks[i],
							 seq + 1U),
				0);
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 99999ULL, 1U), 0);

	jbd2_journal_clear_revoke(j);
	for (i = 0; i < ARRAY_SIZE(sample_blks); i++) {
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, sample_blks[i], 1U),
				0);
	}

	jbd2_journal_destroy_revoke_table(table);
	ctx->extra_table = NULL;
	j->j_revoke = NULL;
}

static void test_revoke_set_test_tid_ordering(struct kunit *test)
{
	struct revoke_noio_ctx *ctx;
	journal_t *j;

	ctx = revoke_noio_setup(test, 256);
	j = ctx->journal;

	/* Unrevoked block returns 0 for any TID. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 42ULL, 0U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 42ULL, 10U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 42ULL, 0xffffffffU),
			0);

	/* Single set at TID 10: older -> 1, equal -> 1, newer -> 0. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 100ULL, 10U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 100ULL, 9U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 100ULL, 10U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 100ULL, 11U), 0);

	/* Repeated set older-then-newer advances stored TID to newer. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 101ULL, 10U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 101ULL, 20U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 101ULL, 10U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 101ULL, 15U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 101ULL, 20U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 101ULL, 21U), 0);

	/* Repeated set newer-then-older retains the newer TID. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 102ULL, 20U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 102ULL, 10U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 102ULL, 10U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 102ULL, 15U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 102ULL, 20U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 102ULL, 21U), 0);

	/* Repeated set with equal TID is idempotent. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 103ULL, 15U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 103ULL, 15U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 103ULL, 14U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 103ULL, 15U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 103ULL, 16U), 0);
}

static void test_revoke_set_test_tid_wraparound(struct kunit *test)
{
	struct revoke_noio_ctx *ctx;
	journal_t *j;

	ctx = revoke_noio_setup(test, 256);
	j = ctx->journal;

	/* Set at 0xfffffffe, test across 0xffffffff -> 0 wraparound. */
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_revoke(j, 200ULL, 0xfffffffeU), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 200ULL, 0xfffffffdU), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 200ULL, 0xfffffffeU), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 200ULL, 0xffffffffU), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 0U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 1U), 0);

	/* Update 0xfffffffe with wrapped newer TID 2. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 200ULL, 2U), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 200ULL, 0xfffffffeU), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 200ULL, 0xffffffffU), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 0U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 1U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 2U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 3U), 0);

	/* Setting older wrapped TID 0xffffffff must not downgrade TID 2. */
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_revoke(j, 200ULL, 0xffffffffU), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 0U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 2U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 200ULL, 3U), 0);

	/* Direct revoke at exact TID 0. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 201ULL, 0U), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 201ULL, 0xffffffffU), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 201ULL, 0U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 201ULL, 1U), 0);
}

static void test_revoke_64bit_blocks_and_hash_collisions(struct kunit *test)
{
	struct revoke_noio_ctx *ctx;
	journal_t *j;
	unsigned int i;

	/* Small 16-bucket table so 200 records guarantee deep hash chains. */
	ctx = revoke_noio_setup(test, 16);
	j = ctx->journal;

	/* Distinct 64-bit blocks sharing low 32 bits plus 0 and ~0ULL. */
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_revoke(j, 0x10000002aULL, 10U), 0);
	KUNIT_ASSERT_EQ(test,
			jbd2_journal_set_revoke(j, 0x20000002aULL, 20U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 0x2aULL, 30U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 0ULL, 40U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, ~0ULL, 50U), 0);

	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 0x10000002aULL, 10U), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 0x10000002aULL, 11U), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 0x20000002aULL, 20U), 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 0x20000002aULL, 21U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 0x2aULL, 30U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 0x2aULL, 31U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 0ULL, 40U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 0ULL, 41U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, ~0ULL, 50U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, ~0ULL, 51U), 0);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 0x30000002aULL, 1U), 0);

	/* Chained collisions: 200 entries (>10x the 16 buckets). */
	for (i = 0; i < 200; i++) {
		u64 blk = 1000ULL + i + ((u64)(i & 3U) << 32);

		KUNIT_ASSERT_EQ(test,
				jbd2_journal_set_revoke(j, blk, 100U + i), 0);
	}
	for (i = 0; i < 200; i++) {
		u64 blk = 1000ULL + i + ((u64)(i & 3U) << 32);

		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, blk, 100U + i), 1);
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, blk, 101U + i), 0);
	}

	/* Update every even entry in place along collision chains. */
	for (i = 0; i < 200; i += 2) {
		u64 blk = 1000ULL + i + ((u64)(i & 3U) << 32);

		KUNIT_ASSERT_EQ(test,
				jbd2_journal_set_revoke(j, blk, 500U + i), 0);
	}
	for (i = 0; i < 200; i++) {
		u64 blk = 1000ULL + i + ((u64)(i & 3U) << 32);
		tid_t expected = (i % 2 == 0) ? (500U + i) : (100U + i);

		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, blk, expected), 1);
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(j, blk, expected + 1U),
				0);
	}

	jbd2_journal_clear_revoke(j);
	for (i = 0; i < 200; i++) {
		u64 blk = 1000ULL + i + ((u64)(i & 3U) << 32);

		KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, blk, 1U), 0);
	}
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(j, 0x10000002aULL, 1U), 0);
}

static void test_revoke_clear_active_only_and_enlarged_table(struct kunit *test)
{
	struct revoke_noio_ctx *ctx;
	struct jbd2_revoke_table_s *enlarged;
	journal_t *j;

	ctx = revoke_noio_setup(test, 16);
	j = ctx->journal;

	/* Record 50 goes into active table[1]. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 50ULL, 5U), 0);

	/* Switch to empty table[0] and insert record 60 there. */
	jbd2_journal_switch_revoke_table(j);
	KUNIT_ASSERT_PTR_EQ(test, j->j_revoke, j->j_revoke_table[0]);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 60ULL, 6U), 0);

	/* clear_revoke empties active table[0] only. */
	jbd2_journal_clear_revoke(j);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 60ULL, 6U), 0);

	/*
	 * Point j_revoke directly at table[1] (do not call switch_revoke_table
	 * onto a non-empty table, which would re-init its bucket heads).
	 */
	j->j_revoke = j->j_revoke_table[1];
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 50ULL, 5U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 50ULL, 6U), 0);

	/* Assign a third enlarged table to j_revoke just as recovery does. */
	enlarged = jbd2_journal_init_revoke_table(512);
	KUNIT_ASSERT_NOT_NULL(test, enlarged);
	ctx->extra_table = enlarged;
	j->j_revoke = enlarged;

	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 50ULL, 5U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 70ULL, 7U), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_set_revoke(j, 71ULL, 8U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 70ULL, 7U), 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 71ULL, 8U), 1);

	jbd2_journal_clear_revoke(j);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 70ULL, 7U), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 71ULL, 8U), 0);

	jbd2_journal_destroy_revoke_table(enlarged);
	ctx->extra_table = NULL;
	j->j_revoke = j->j_revoke_table[1];

	/* Inactive table[1] was still untouched throughout. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 50ULL, 5U), 1);
	jbd2_journal_clear_revoke(j);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(j, 50ULL, 5U), 0);
}

/* -------------------------------------------------------------------------
 * 2. Active transaction revoke, cancel & flag clearing
 */

static void test_revoke_active_with_explicit_bh(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh_jbd, *bh_plain;
	handle_t *handle;
	tid_t tid;
	int cnt_jbd, cnt_plain, err;

	/* Format without REVOKE so we verify jbd2_journal_revoke enables it. */
	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);
	KUNIT_EXPECT_FALSE(test, jbd2_has_feature_revoke(fx->journal));

	bh_jbd = __getblk(fx->fs_disk->bdev, 10, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh_jbd);
	bh_plain = __getblk(fx->fs_disk->bdev, 11, fx->blocksize);
	if (!bh_plain) {
		brelse(bh_jbd);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed for block 11");
	}

	handle = jbd2__journal_start(fx->journal, 2, 0, 3, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh_jbd);
		brelse(bh_plain);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	/* Journal bh_jbd in the running transaction, then revoke with bh_in. */
	err = jbd2_journal_get_write_access(handle, bh_jbd);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		memset(bh_jbd->b_data, 0x55, fx->blocksize);
		set_buffer_uptodate(bh_jbd);
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_dirty_metadata(handle, bh_jbd), 0);
	}
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh_jbd));
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh_jbd));

	/* Hold an extra ref so we can inspect bh_jbd after revoke forgets it. */
	get_bh(bh_jbd);
	cnt_jbd = atomic_read(&bh_jbd->b_count);
	err = jbd2_journal_revoke(handle, 10ULL, bh_jbd);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_TRUE(test, jbd2_has_feature_revoke(fx->journal));
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh_jbd));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh_jbd));
	KUNIT_EXPECT_FALSE(test, buffer_jbd(bh_jbd));
	KUNIT_EXPECT_FALSE(test, buffer_jbddirty(bh_jbd));
	KUNIT_EXPECT_FALSE(test, buffer_dirty(bh_jbd));
	/* Forget dropped both bh_in's ref and the detached journal_head's ref. */
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_jbd->b_count), cnt_jbd - 2);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 10ULL, tid),
			1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(fx->journal, 10ULL, tid + 1U),
			0);

	/* Also verify a non-journaled cached buffer drops b_count by 1. */
	get_bh(bh_plain);
	cnt_plain = atomic_read(&bh_plain->b_count);
	err = jbd2_journal_revoke(handle, 11ULL, bh_plain);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh_plain));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh_plain));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_plain->b_count), cnt_plain - 1);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 11ULL, tid),
			1);

	brelse(bh_jbd);
	brelse(bh_plain);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_revoke_active_with_null_bh(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh, *probe;
	handle_t *handle;
	tid_t tid;
	int cnt_before, err;

	/*
	 * Use a separate fs_disk so block 256 (offset 256 KiB) sits in a
	 * distinct folio from block 12 even under 64 KiB PAGE_SIZE.
	 */
	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, true,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 12, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	/* Block 256 must not be cached before the uncached revoke test. */
	probe = __find_get_block_nonatomic(fx->fs_disk->bdev, 256,
					   fx->blocksize);
	if (probe) {
		brelse(probe);
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "block 256 unexpectedly cached");
	}

	handle = jbd2__journal_start(fx->journal, 2, 0, 3, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	/* Journal block 12 so we can confirm bh_in == NULL does NOT forget it. */
	err = jbd2_journal_get_write_access(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		memset(bh->b_data, 0x66, fx->blocksize);
		set_buffer_uptodate(bh);
		KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(handle, bh),
				0);
	}

	cnt_before = atomic_read(&bh->b_count);
	err = jbd2_journal_revoke(handle, 12ULL, NULL);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh));
	/* Implicitly found bh is __brelse'd without calling forget. */
	KUNIT_EXPECT_TRUE(test, buffer_jbd(bh));
	KUNIT_EXPECT_TRUE(test, buffer_jbddirty(bh));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), cnt_before);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 12ULL, tid),
			1);

	/* Uncached block 256 with bh_in == NULL: consumes credit, inserts rec. */
	err = jbd2_journal_revoke(handle, 256ULL, NULL);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(fx->journal, 256ULL, tid), 1);

	probe = __find_get_block_nonatomic(fx->fs_disk->bdev, 256,
					   fx->blocksize);
	KUNIT_EXPECT_NULL(test, probe);
	if (probe)
		brelse(probe);

	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_revoke_exhausted_credits_fails_eio(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh_null, *bh_explicit;
	handle_t *handle;
	tid_t tid;
	int cnt_null, cnt_explicit, err;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh_null = __getblk(fx->fs_disk->bdev, 15, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh_null);
	bh_explicit = __getblk(fx->fs_disk->bdev, 16, fx->blocksize);
	if (!bh_explicit) {
		brelse(bh_null);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed for block 16");
	}

	/* Start with 1 revoke credit, consume it, then hit exhaustion. */
	handle = jbd2__journal_start(fx->journal, 1, 0, 1, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh_null);
		brelse(bh_explicit);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 41ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 0);

	/* Exhausted credits with bh_in == NULL (cached buffer found). */
	cnt_null = atomic_read(&bh_null->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_revoke(handle, 15ULL, NULL);
	}
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 0);
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh_null));
	KUNIT_EXPECT_FALSE(test, buffer_revokevalid(bh_null));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_null->b_count), cnt_null);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 15ULL, tid),
			0);

	/* Exhausted credits with explicit bh_in. */
	get_bh(bh_explicit);
	cnt_explicit = atomic_read(&bh_explicit->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_revoke(handle, 16ULL, bh_explicit);
	}
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 0);
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh_explicit));
	KUNIT_EXPECT_FALSE(test, buffer_revokevalid(bh_explicit));
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 16ULL, tid),
			0);

	/* Balance leaked bh_in reference if present so teardown stays clean. */
	if (atomic_read(&bh_explicit->b_count) == cnt_explicit)
		brelse(bh_explicit);

	brelse(bh_null);
	brelse(bh_explicit);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_revoke_exhausted_credits_drops_bh_ref(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	int cnt_before, cnt_after, err;

	jbd2_test_known_bug(test,
			    "jbd2_journal_revoke() leaks bh_in->b_count when h_revoke_credits <= 0");

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 16, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2__journal_start(fx->journal, 1, 0, 0, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}

	get_bh(bh);
	cnt_before = atomic_read(&bh->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_revoke(handle, 16ULL, bh);
	}
	cnt_after = atomic_read(&bh->b_count);

	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_EQ(test, cnt_after, cnt_before - 1);

	if (cnt_after == cnt_before)
		brelse(bh);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_revoke_already_revoked_fails_eio(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	tid_t tid;
	int cnt_null, cnt_explicit, err;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 18, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2__journal_start(fx->journal, 2, 0, 3, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	/* First revoke succeeds and consumes 1 credit. */
	get_bh(bh);
	err = jbd2_journal_revoke(handle, 18ULL, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh));

	/* Second revoke via bh_in == NULL hits J_EXPECT_BH and fails -EIO. */
	cnt_null = atomic_read(&bh->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_revoke(handle, 18ULL, NULL);
	}
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&bh->b_count), cnt_null);

	/* Second revoke via explicit bh_in hits J_EXPECT_BH and fails -EIO. */
	get_bh(bh);
	cnt_explicit = atomic_read(&bh->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_revoke(handle, 18ULL, bh);
	}
	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);

	/* Balance leaked bh_in reference if present so teardown stays clean. */
	if (atomic_read(&bh->b_count) == cnt_explicit)
		brelse(bh);

	/* A single cancel removes the sole record, proving no duplicate. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_get_write_access(handle, bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 18ULL, tid),
			0);

	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_revoke_already_revoked_drops_bh_ref(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	int cnt_before, cnt_after, err;

	jbd2_test_known_bug(test,
			    "jbd2_journal_revoke() leaks bh_in->b_count on already-revoked buffer");

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 18, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2__journal_start(fx->journal, 1, 0, 2, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}

	get_bh(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 18ULL, bh), 0);

	get_bh(bh);
	cnt_before = atomic_read(&bh->b_count);
	kunit_warning_suppress(test) {
		err = jbd2_journal_revoke(handle, 18ULL, bh);
	}
	cnt_after = atomic_read(&bh->b_count);

	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_EQ(test, cnt_after, cnt_before - 1);

	if (cnt_after == cnt_before)
		brelse(bh);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void
test_revoke_aborted_handle_fails_erofs_and_drops_bh_ref(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	tid_t tid;
	int cnt_before, cnt_after, err;

	jbd2_test_known_bug(test,
			    "jbd2_journal_revoke() on aborted handle ignores -EROFS, leaks bh_in->b_count, and inserts revoke record");

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 19, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2__journal_start(fx->journal, 1, 0, 2, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	jbd2_journal_abort_handle(handle);
	get_bh(bh);
	cnt_before = atomic_read(&bh->b_count);
	err = jbd2_journal_revoke(handle, 19ULL, bh);
	cnt_after = atomic_read(&bh->b_count);

	KUNIT_EXPECT_EQ(test, err, -EROFS);
	KUNIT_EXPECT_EQ(test, cnt_after, cnt_before - 1);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 19ULL, tid),
			0);

	if (cnt_after == cnt_before)
		brelse(bh);
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), -EIO);
}

struct cancel_revoke_case {
	const char *name;
	bool revoke_valid;
	bool revoked;
	bool has_record;
	bool expect_record_after;
	bool triggers_expensive_check;
};

static const struct cancel_revoke_case cancel_revoke_cases[] = {
	{
		.name = "valid0_revoked0_rec0",
		.revoke_valid = false,
		.revoked = false,
		.has_record = false,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
	{
		.name = "valid0_revoked0_rec1",
		.revoke_valid = false,
		.revoked = false,
		.has_record = true,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
	{
		.name = "valid0_revoked1_rec0",
		.revoke_valid = false,
		.revoked = true,
		.has_record = false,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
	{
		.name = "valid0_revoked1_rec1",
		.revoke_valid = false,
		.revoked = true,
		.has_record = true,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
	{
		.name = "valid1_revoked0_rec0",
		.revoke_valid = true,
		.revoked = false,
		.has_record = false,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
	{
		.name = "valid1_revoked0_rec1",
		.revoke_valid = true,
		.revoked = false,
		.has_record = true,
		.expect_record_after = true,
		.triggers_expensive_check = true,
	},
	{
		.name = "valid1_revoked1_rec0",
		.revoke_valid = true,
		.revoked = true,
		.has_record = false,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
	{
		.name = "valid1_revoked1_rec1",
		.revoke_valid = true,
		.revoked = true,
		.has_record = true,
		.expect_record_after = false,
		.triggers_expensive_check = false,
	},
};

static void cancel_revoke_case_desc(const struct cancel_revoke_case *c,
				    char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(cancel_revoke_matrix, cancel_revoke_cases,
		  cancel_revoke_case_desc);

static void test_cancel_revoke_direct_matrix(struct kunit *test)
{
	const struct cancel_revoke_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	struct journal_head *jh;
	handle_t *handle;
	tid_t tid;
	int err;

	if (c->triggers_expensive_check && IS_ENABLED(CONFIG_JBD2_DEBUG))
		kunit_skip(test,
			   "RevokeValid=1/Revoked=0 with record triggers JBD2_EXPENSIVE_CHECKING");

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 20, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	/* Attach a real journal_head before testing cancel_revoke directly. */
	err = jbd2_journal_get_write_access(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	jh = jbd2_journal_grab_journal_head(bh);
	KUNIT_EXPECT_NOT_NULL(test, jh);
	if (jh) {
		if (c->revoke_valid)
			set_buffer_revokevalid(bh);
		else
			clear_buffer_revokevalid(bh);

		if (c->revoked)
			set_buffer_revoked(bh);
		else
			clear_buffer_revoked(bh);

		if (c->has_record)
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_set_revoke(fx->journal,
								20ULL, tid),
					0);

		jbd2_journal_cancel_revoke(handle, jh);

		KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh));
		KUNIT_EXPECT_FALSE(test, buffer_revoked(bh));
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_test_revoke(fx->journal, 20ULL,
							 tid),
				c->expect_record_after ? 1 : 0);

		if (c->expect_record_after)
			jbd2_journal_clear_revoke(fx->journal);

		jbd2_journal_put_journal_head(jh);
	}

	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void test_cancel_revoke_via_get_write_access_matrix(struct kunit *test)
{
	const struct cancel_revoke_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	tid_t tid;
	int err;

	if (c->triggers_expensive_check && IS_ENABLED(CONFIG_JBD2_DEBUG))
		kunit_skip(test,
			   "RevokeValid=1/Revoked=0 with record triggers JBD2_EXPENSIVE_CHECKING");

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 21, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2_journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	if (c->revoke_valid)
		set_buffer_revokevalid(bh);
	else
		clear_buffer_revokevalid(bh);

	if (c->revoked)
		set_buffer_revoked(bh);
	else
		clear_buffer_revoked(bh);

	if (c->has_record)
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_set_revoke(fx->journal, 21ULL,
							tid),
				0);

	err = jbd2_journal_get_write_access(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh));
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh));
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 21ULL, tid),
			c->expect_record_after ? 1 : 0);

	if (c->expect_record_after)
		jbd2_journal_clear_revoke(fx->journal);

	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
}

static void
test_revoke_cancel_revoke_uses_two_credits_one_record(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	const jbd2_journal_revoke_header_t *rh;
	const u8 *raw;
	handle_t *handle;
	tid_t tid;
	int err;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh = __getblk(fx->fs_disk->bdev, 22, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2__journal_start(fx->journal, 2, 0, 3, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	/* First revoke: 3 -> 2 credits, 1 record present. */
	get_bh(bh);
	err = jbd2_journal_revoke(handle, 22ULL, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 22ULL, tid),
			1);

	/* Cancel via get_write_access: removes record, does not refund credit. */
	err = jbd2_journal_get_write_access(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh));
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 22ULL, tid),
			0);

	/* Second revoke: 2 -> 1 credit (2 total used), leaves 1 record. */
	get_bh(bh);
	err = jbd2_journal_revoke(handle, 22ULL, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_EQ(test, handle->h_revoke_credits, 1);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh));
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 22ULL, tid),
			1);

	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	/* Commit and confirm exactly 1 revoke record was emitted on disk. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	raw = jbd2_test_block(fx->j_disk, JBD2_TEST_SINGLE_JFIRST);
	rh = (const jbd2_journal_revoke_header_t *)raw;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_magic),
			JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), tid);
	/* 16-byte header + 1 x 4-byte 32-bit blocknr = 20 bytes. */
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), 20U);
	KUNIT_EXPECT_EQ(test, revoke_read_blk_entry(raw, 16, false), 22ULL);
}

static void test_clear_buffer_revoked_flags(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh1, *bh2, *bh_other, *probe;
	handle_t *handle;
	tid_t tid;
	int cnt1, cnt2, cnt_other;

	/*
	 * Use a separate fs_disk so uncached block 256 sits in a distinct
	 * folio from cached blocks 24-26 even under 64 KiB PAGE_SIZE.
	 */
	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, true,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 1, NULL);

	bh1 = __getblk(fx->fs_disk->bdev, 24, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh1);
	bh2 = __getblk(fx->fs_disk->bdev, 25, fx->blocksize);
	if (!bh2) {
		brelse(bh1);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed for block 25");
	}
	bh_other = __getblk(fx->fs_disk->bdev, 26, fx->blocksize);
	if (!bh_other) {
		brelse(bh1);
		brelse(bh2);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed for block 26");
	}

	probe = __find_get_block_nonatomic(fx->fs_disk->bdev, 256,
					   fx->blocksize);
	if (probe) {
		brelse(probe);
		brelse(bh1);
		brelse(bh2);
		brelse(bh_other);
		KUNIT_FAIL_AND_ABORT(test, "block 256 unexpectedly cached");
	}

	handle = jbd2__journal_start(fx->journal, 1, 0, 4, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh1);
		brelse(bh2);
		brelse(bh_other);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	tid = handle->h_transaction->t_tid;

	get_bh(bh1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 24ULL, bh1), 0);
	get_bh(bh2);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 25ULL, bh2), 0);
	/* Uncached block 256 is also placed in the active revoke table. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 256ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	/* Mark an unrevoked cached buffer to ensure it is NOT cleared. */
	set_buffer_revoked(bh_other);
	set_buffer_revokevalid(bh_other);

	cnt1 = atomic_read(&bh1->b_count);
	cnt2 = atomic_read(&bh2->b_count);
	cnt_other = atomic_read(&bh_other->b_count);

	jbd2_clear_buffer_revoked_flags(fx->journal);

	/* Cached buffers in active table lose BH_Revoked, keep BH_RevokeValid. */
	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh1));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh1));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh1->b_count), cnt1);

	KUNIT_EXPECT_FALSE(test, buffer_revoked(bh2));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh2));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh2->b_count), cnt2);

	/* Cached buffer outside active table is untouched. */
	KUNIT_EXPECT_TRUE(test, buffer_revoked(bh_other));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(bh_other));
	KUNIT_EXPECT_EQ(test, atomic_read(&bh_other->b_count), cnt_other);

	/* Hash records remain in active table for commit; block 256 uncached. */
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 24ULL, tid),
			1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 25ULL, tid),
			1);
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(fx->journal, 256ULL, tid), 1);
	probe = __find_get_block_nonatomic(fx->fs_disk->bdev, 256,
					   fx->blocksize);
	KUNIT_EXPECT_NULL(test, probe);
	if (probe)
		brelse(probe);

	clear_buffer_revoked(bh_other);
	clear_buffer_revokevalid(bh_other);
	brelse(bh1);
	brelse(bh2);
	brelse(bh_other);

	KUNIT_EXPECT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
}

/* -------------------------------------------------------------------------
 * 3. Table switch, on-disk revoke blocks & revoke-then-recover
 */

static void test_revoke_table_switch_at_commit(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_worker *w;
	const jbd2_journal_revoke_header_t *rh;
	const journal_header_t *hdr;
	const u8 *raw;
	handle_t *h1, *h2;
	tid_t t1, t2 = 0;
	bool hit;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);
	KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_revoke,
			    fx->journal->j_revoke_table[1]);

	/* T1 revokes block 10 into table[1]. */
	h1 = jbd2__journal_start(fx->journal, 0, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(h1));
	t1 = h1->h_transaction->t_tid;
	KUNIT_EXPECT_EQ(test, t1, 11U);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(h1, 10ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 10ULL, t1),
			1);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h1), 0);

	/*
	 * Gate T1's revoke-block write at JFIRST (T_FLUSH). By the time this
	 * bio is submitted, kjournald2 has already switched j_revoke from
	 * table[1] to table[0], so a new transaction T2 can revoke into
	 * table[0] concurrently without disturbing T1's committing table[1].
	 */
	jbd2_test_gate_arm(fx->j_disk, JBD2_IO_WRITE, true,
			   JBD2_TEST_SINGLE_JFIRST, 0);
	w = jbd2_test_worker_start(test, fx, worker_force_commit_fn,
				   fx->journal);
	hit = jbd2_test_gate_wait_hit(fx->j_disk, 2 * HZ);
	KUNIT_EXPECT_TRUE(test, hit);

	if (hit) {
		KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_revoke,
				    fx->journal->j_revoke_table[0]);

		h2 = jbd2__journal_start(fx->journal, 0, 0, 1, GFP_NOFS, 0, 0);
		if (!IS_ERR(h2)) {
			t2 = h2->h_transaction->t_tid;
			KUNIT_EXPECT_EQ(test, t2, 12U);
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_revoke(h2, 11ULL, NULL),
					0);
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_test_revoke(fx->journal,
								 11ULL, t2),
					1);
			KUNIT_EXPECT_EQ(test,
					jbd2_journal_test_revoke(fx->journal,
								 10ULL, t2),
					0);
			KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h2), 0);
		} else {
			KUNIT_FAIL(test, "T2 jbd2__journal_start failed: %ld",
				   PTR_ERR(h2));
		}
	}

	jbd2_test_gate_release(fx->j_disk);
	KUNIT_EXPECT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, 0);

	/* After T1 commits, T2's record 11 is still active in table[0]. */
	KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_revoke,
			    fx->journal->j_revoke_table[0]);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 11ULL, t2),
			1);

	/* T1 emitted block 65 (revoke: blk 10) and block 66 (commit). */
	raw = jbd2_test_block(fx->j_disk, JBD2_TEST_SINGLE_JFIRST);
	rh = (const jbd2_journal_revoke_header_t *)raw;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 11U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), 20U);
	KUNIT_EXPECT_EQ(test, revoke_read_blk_entry(raw, 16, false), 10ULL);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST + 1);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 11U);

	/* Committing T2 switches j_revoke back to table[1] and writes blk 11. */
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_PTR_EQ(test, fx->journal->j_revoke,
			    fx->journal->j_revoke_table[1]);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 11ULL, t2),
			0);

	raw = jbd2_test_block(fx->j_disk, JBD2_TEST_SINGLE_JFIRST + 2);
	rh = (const jbd2_journal_revoke_header_t *)raw;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), 20U);
	KUNIT_EXPECT_EQ(test, revoke_read_blk_entry(raw, 16, false), 11ULL);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST + 3);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 12U);
}

struct revoke_format_case {
	const char *name;
	u32 incompat;
	bool is_64bit;
	bool has_csum;
	u32 expected_rcount;
	u32 cap_1k;
	u32 full_rcount_1k;
	u32 single_rcount;
};

static const struct revoke_format_case revoke_format_cases[] = {
	{
		.name = "32bit_nocsum",
		.incompat = 0,
		.is_64bit = false,
		.has_csum = false,
		.expected_rcount = 28U,
		.cap_1k = 252U,
		.full_rcount_1k = 1024U,
		.single_rcount = 20U,
	},
	{
		.name = "32bit_csum_v2",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V2,
		.is_64bit = false,
		.has_csum = true,
		.expected_rcount = 28U,
		.cap_1k = 251U,
		.full_rcount_1k = 1020U,
		.single_rcount = 20U,
	},
	{
		.name = "32bit_csum_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.is_64bit = false,
		.has_csum = true,
		.expected_rcount = 28U,
		.cap_1k = 251U,
		.full_rcount_1k = 1020U,
		.single_rcount = 20U,
	},
	{
		.name = "64bit_nocsum",
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT,
		.is_64bit = true,
		.has_csum = false,
		.expected_rcount = 40U,
		.cap_1k = 126U,
		.full_rcount_1k = 1024U,
		.single_rcount = 24U,
	},
	{
		.name = "64bit_csum_v2",
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_CSUM_V2,
		.is_64bit = true,
		.has_csum = true,
		.expected_rcount = 40U,
		.cap_1k = 125U,
		.full_rcount_1k = 1016U,
		.single_rcount = 24U,
	},
	{
		.name = "64bit_csum_v3",
		.incompat = JBD2_FEATURE_INCOMPAT_64BIT |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3,
		.is_64bit = true,
		.has_csum = true,
		.expected_rcount = 40U,
		.cap_1k = 125U,
		.full_rcount_1k = 1016U,
		.single_rcount = 24U,
	},
};

static void revoke_format_case_desc(const struct revoke_format_case *c,
				    char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(revoke_format, revoke_format_cases, revoke_format_case_desc);

static void test_revoke_ondisk_format(struct kunit *test)
{
	const struct revoke_format_case *c = test->param_value;
	/*
	 * All 64-bit test blocks stay below 0x400000000ULL so their 1 KiB
	 * page-cache index fits in 32-bit pgoff_t on i386 during the internal
	 * __find_get_block_nonatomic() lookup.
	 */
	const u64 blks_32[3] = { 0x0000000aULL, 0x00123456ULL, 0x00abcdefULL };
	const u64 blks_64[3] = {
		0x0000000aULL, 0x0000000112345678ULL, 0x00000002abcdef01ULL
	};
	const u64 *blks = c->is_64bit ? blks_64 : blks_32;
	bool seen[3] = { false, false, false };
	struct jbd2_test_fx *fx;
	const jbd2_journal_revoke_header_t *rh;
	const struct jbd2_journal_block_tail *tail;
	const journal_header_t *next_hdr;
	const u8 *raw;
	handle_t *handle;
	size_t rec_sz = c->is_64bit ? 8 : 4;
	u8 uuid[16];
	u32 i, j, pad_end;

	fx = revoke_open_loaded_journal(test, 1024, true, c->incompat, 10,
					uuid);

	handle = jbd2__journal_start(fx->journal, 0, 0, 3, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, handle->h_transaction->t_tid, 11U);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, blks[i], NULL),
				0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	raw = jbd2_test_block(fx->j_disk, JBD2_TEST_SEP_JFIRST);
	rh = (const jbd2_journal_revoke_header_t *)raw;

	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_magic),
			JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 11U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), c->expected_rcount);

	/* Records are emitted in hash-bucket order; match exact set. */
	for (i = 0; i < 3; i++) {
		u64 got = revoke_read_blk_entry(raw, 16 + i * rec_sz,
						c->is_64bit);
		bool matched = false;

		for (j = 0; j < 3; j++) {
			if (got == blks[j] && !seen[j]) {
				seen[j] = true;
				matched = true;
				break;
			}
		}
		KUNIT_EXPECT_TRUE_MSG(test, matched,
				      "unexpected revoke entry 0x%llx", got);
	}
	KUNIT_EXPECT_TRUE(test, seen[0] && seen[1] && seen[2]);

	/* Unused bytes between r_count and tail must be zeroed. */
	pad_end = c->has_csum ? 1020U : 1024U;
	for (i = c->expected_rcount; i < pad_end; i++) {
		if (raw[i] != 0) {
			KUNIT_FAIL(test,
				   "non-zero padding byte 0x%02x at offset %u",
				   raw[i], i);
			break;
		}
	}

	tail = (const struct jbd2_journal_block_tail *)(raw + 1020);
	if (c->has_csum)
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
				be32_to_cpu(jbd2_test_block_tail_csum(uuid, raw,
								      1024)));
	else
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum), 0U);

	/* Immediately followed by the commit block (only 1 revoke block). */
	next_hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							     JBD2_TEST_SEP_JFIRST + 1);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(next_hdr->h_magic),
			JBD2_MAGIC_NUMBER);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(next_hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(next_hdr->h_sequence), 11U);
}

static void verify_revoke_blk_entries(struct kunit *test, const u8 *raw,
				      u32 rcount, bool is_64bit, u64 base,
				      u32 total, bool *seen, u32 *found)
{
	size_t rec_sz = is_64bit ? 8 : 4;
	size_t off;

	for (off = 16; off + rec_sz <= rcount; off += rec_sz) {
		u64 blk = revoke_read_blk_entry(raw, off, is_64bit);

		if (blk < base || blk >= base + total) {
			KUNIT_FAIL(test,
				   "revoke block 0x%llx outside [0x%llx, 0x%llx)",
				   blk, base, base + total);
			continue;
		}
		KUNIT_EXPECT_FALSE(test, seen[blk - base]);
		seen[blk - base] = true;
		(*found)++;
	}
}

static void test_revoke_capacity_boundaries(struct kunit *test)
{
	const struct revoke_format_case *c = test->param_value;
	struct jbd2_test_fx *fx;
	const jbd2_journal_revoke_header_t *rh;
	const struct jbd2_journal_block_tail *tail;
	const journal_header_t *hdr;
	const u8 *raw0, *raw1;
	handle_t *handle;
	u64 base = c->is_64bit ? 0x00000001000003e8ULL : 1000ULL;
	u32 i, found, count_spill = c->cap_1k + 1U;
	u8 uuid[16];
	bool *seen;

	seen = kunit_kzalloc(test, count_spill * sizeof(*seen), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seen);

	fx = revoke_open_loaded_journal(test, 1024, true, c->incompat, 10,
					uuid);
	KUNIT_EXPECT_EQ(test, fx->journal->j_revoke_records_per_block,
			(int)c->cap_1k);

	/* T1: exactly N records fit in 1 revoke block + 1 commit block. */
	handle = jbd2__journal_start(fx->journal, 0, 0, c->cap_1k, GFP_NOFS, 0,
				     0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	for (i = 0; i < c->cap_1k; i++)
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_revoke(handle, base + i, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	raw0 = jbd2_test_block(fx->j_disk, JBD2_TEST_SEP_JFIRST);
	rh = (const jbd2_journal_revoke_header_t *)raw0;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 11U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), c->full_rcount_1k);
	if (c->has_csum) {
		tail = (const struct jbd2_journal_block_tail *)(raw0 + 1020);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
				be32_to_cpu(jbd2_test_block_tail_csum(uuid,
								      raw0,
								      1024)));
	}
	found = 0;
	verify_revoke_blk_entries(test, raw0, c->full_rcount_1k, c->is_64bit,
				  base, c->cap_1k, seen, &found);
	KUNIT_EXPECT_EQ(test, found, c->cap_1k);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SEP_JFIRST + 1);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 11U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head,
			(unsigned long)(JBD2_TEST_SEP_JFIRST + 2));

	/* T2: N + 1 records spill into 2 revoke blocks + 1 commit block. */
	memset(seen, 0, count_spill * sizeof(*seen));
	handle = jbd2__journal_start(fx->journal, 0, 0, count_spill, GFP_NOFS,
				     0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	for (i = 0; i < count_spill; i++)
		KUNIT_EXPECT_EQ(test,
				jbd2_journal_revoke(handle, base + i, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	raw0 = jbd2_test_block(fx->j_disk, JBD2_TEST_SEP_JFIRST + 2);
	raw1 = jbd2_test_block(fx->j_disk, JBD2_TEST_SEP_JFIRST + 3);

	rh = (const jbd2_journal_revoke_header_t *)raw0;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), c->full_rcount_1k);

	rh = (const jbd2_journal_revoke_header_t *)raw1;
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_sequence), 12U);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), c->single_rcount);

	if (c->has_csum) {
		tail = (const struct jbd2_journal_block_tail *)(raw0 + 1020);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
				be32_to_cpu(jbd2_test_block_tail_csum(uuid,
								      raw0,
								      1024)));
		tail = (const struct jbd2_journal_block_tail *)(raw1 + 1020);
		KUNIT_EXPECT_EQ(test, be32_to_cpu(tail->t_checksum),
				be32_to_cpu(jbd2_test_block_tail_csum(uuid,
								      raw1,
								      1024)));
	}

	found = 0;
	verify_revoke_blk_entries(test, raw0, c->full_rcount_1k, c->is_64bit,
				  base, count_spill, seen, &found);
	verify_revoke_blk_entries(test, raw1, c->single_rcount, c->is_64bit,
				  base, count_spill, seen, &found);
	KUNIT_EXPECT_EQ(test, found, count_spill);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SEP_JFIRST + 4);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 12U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head,
			(unsigned long)(JBD2_TEST_SEP_JFIRST + 5));
}

static void test_revoke_empty_table_writes_no_revoke_block(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	const journal_header_t *hdr;
	handle_t *handle;
	int err;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	/* T1: metadata-only commit (no revokes ever added). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 10, 0x5a), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 11U);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST + 2);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 11U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head,
			(unsigned long)(JBD2_TEST_SINGLE_JFIRST + 3));

	/* T2: revoke followed by cancel leaves committing table empty. */
	bh = __getblk(fx->fs_disk->bdev, 11, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);

	handle = jbd2__journal_start(fx->journal, 1, 0, 1, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	get_bh(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 11ULL, bh), 0);
	err = jbd2_journal_get_write_access(handle, bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		memset(bh->b_data, 0x6b, fx->blocksize);
		set_buffer_uptodate(bh);
		KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(handle, bh),
				0);
	}
	brelse(bh);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* T2 starts at JFIRST + 3 with a descriptor block, not a revoke block. */
	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST + 3);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 12U);

	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST + 5);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_COMMIT_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_sequence), 12U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head,
			(unsigned long)(JBD2_TEST_SINGLE_JFIRST + 6));
}

static void test_revoke_aborted_journal_frees_records_no_io(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_worker *w;
	struct wait_commit_arg *warg;
	handle_t *handle;
	unsigned long head_before;
	tid_t tid;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	/* Commit one baseline transaction so JBD2_FLUSHED is already clear. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 8, 0x41), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, fx->journal->j_flags & JBD2_FLUSHED, 0UL);
	head_before = fx->journal->j_head;

	handle = jbd2__journal_start(fx->journal, 0, 0, 3, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = handle->h_transaction->t_tid;

	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 10ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 11ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 12ULL, NULL), 0);

	/*
	 * Abort while our handle keeps kjournald2 blocked in T_LOCKED; the
	 * superblock s_errno write completes synchronously inside abort.
	 */
	jbd2_journal_abort(fx->journal, -EIO);
	jbd2_test_io_log_reset(fx->j_disk);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), -EIO);

	warg = jbd2_test_fx_zalloc(fx, sizeof(*warg));
	warg->journal = fx->journal;
	warg->tid = tid;
	w = jbd2_test_worker_start(test, fx, worker_wait_commit_fn, warg);
	KUNIT_ASSERT_TRUE(test, jbd2_test_worker_join(w, 2 * HZ));
	KUNIT_EXPECT_EQ(test, w->ret, -EIO);

	/* Aborted commit must perform zero writes and advance j_head by 0. */
	KUNIT_EXPECT_EQ(test,
			jbd2_test_io_log_count(fx->j_disk, JBD2_IO_WRITE, true),
			0U);
	KUNIT_EXPECT_EQ(test, fx->journal->j_head, head_before);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 10ULL, tid),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 11ULL, tid),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 12ULL, tid),
			0);

	/* Close verifies jbd2_journal_destroy_revoke() sees both tables empty. */
	KUNIT_EXPECT_EQ(test, jbd2_test_close(fx), -EIO);
}

static void test_revoke_descriptor_alloc_fail_frees_records(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_bmap_remap *remap;
	const journal_header_t *hdr;
	handle_t *handle;
	tid_t tid;
	int commit_err, close_err;

	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap);

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	handle = jbd2__journal_start(fx->journal, 0, 0, 3, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	tid = handle->h_transaction->t_tid;
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 10ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 11ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 12ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	/*
	 * Fail j_bmap for the three candidate revoke-descriptor log slots
	 * (65, 66, 67) so jbd2_journal_get_descriptor_buffer() returns NULL
	 * while letting the commit block slot (68) map normally.
	 */
	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, JBD2_TEST_SINGLE_JFIRST, 1, 0, -EIO);
	jbd2_test_bmap_remap_add(remap, JBD2_TEST_SINGLE_JFIRST + 1, 1, 0,
				 -EIO);
	jbd2_test_bmap_remap_add(remap, JBD2_TEST_SINGLE_JFIRST + 2, 1, 0,
				 -EIO);
	jbd2_test_bmap_remap_install(fx, remap);

	/*
	 * Do not assert commit_err == 0: silently committing without aborting
	 * is a known defect tested separately; here we assert only that all
	 * revoke records are freed with no slab or folio leaks.
	 */
	commit_err = jbd2_journal_force_commit(fx->journal);
	KUNIT_EXPECT_TRUE(test, commit_err == 0 || commit_err == -EIO);

	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;

	KUNIT_EXPECT_GE(test, remap->total_calls, 1U);
	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_magic), 0U);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 10ULL, tid),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 11ULL, tid),
			0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_test_revoke(fx->journal, 12ULL, tid),
			0);

	/* Destroy asserts every bucket of both revoke tables is empty. */
	close_err = jbd2_test_close(fx);
	KUNIT_EXPECT_TRUE(test, close_err == 0 || close_err == -EIO);
}

static void test_revoke_descriptor_alloc_fail_aborts_journal(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct jbd2_test_bmap_remap *remap;
	handle_t *handle;
	int err;

	jbd2_test_known_bug(test,
			    "write_one_revoke_record() silently drops revoke records without aborting when descriptor allocation fails");

	remap = kunit_kzalloc(test, sizeof(*remap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, remap);

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	handle = jbd2__journal_start(fx->journal, 0, 0, 3, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 10ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 11ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 12ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);

	jbd2_test_bmap_remap_init(remap, 0);
	jbd2_test_bmap_remap_add(remap, JBD2_TEST_SINGLE_JFIRST, 1, 0, -EIO);
	jbd2_test_bmap_remap_add(remap, JBD2_TEST_SINGLE_JFIRST + 1, 1, 0,
				 -EIO);
	jbd2_test_bmap_remap_add(remap, JBD2_TEST_SINGLE_JFIRST + 2, 1, 0,
				 -EIO);
	jbd2_test_bmap_remap_install(fx, remap);

	err = jbd2_journal_force_commit(fx->journal);

	fx->journal->j_bmap = NULL;
	fx->bmap_remap = NULL;

	KUNIT_EXPECT_EQ(test, err, -EIO);
	KUNIT_EXPECT_TRUE(test, is_journal_aborted(fx->journal));
	KUNIT_EXPECT_EQ(test, fx->journal->j_errno, -EIO);
}

static void test_revoke_recover_same_txn_suppressed(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh10, *bh11, *bh12;
	const jbd2_journal_revoke_header_t *rh;
	const journal_header_t *hdr;
	handle_t *handle;
	u8 *snap;
	int err;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	bh10 = __getblk(fx->fs_disk->bdev, 10, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh10);
	bh11 = __getblk(fx->fs_disk->bdev, 11, fx->blocksize);
	if (!bh11) {
		brelse(bh10);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed for block 11");
	}
	bh12 = __getblk(fx->fs_disk->bdev, 12, fx->blocksize);
	if (!bh12) {
		brelse(bh10);
		brelse(bh11);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed for block 12");
	}

	handle = jbd2__journal_start(fx->journal, 3, 0, 2, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh10);
		brelse(bh11);
		brelse(bh12);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}

	/* Block 10: canary logged in T=11 and never revoked. */
	err = jbd2_journal_get_write_access(handle, bh10);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		memset(bh10->b_data, 0x77, fx->blocksize);
		set_buffer_uptodate(bh10);
		KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(handle, bh10),
				0);
	}

	/*
	 * Block 11: logged in T=11 and revoked with bh_in == NULL so T=11
	 * writes BOTH the data payload (0xaa) and the revoke record to disk.
	 */
	err = jbd2_journal_get_write_access(handle, bh11);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		memset(bh11->b_data, 0xaa, fx->blocksize);
		set_buffer_uptodate(bh11);
		KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(handle, bh11),
				0);
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 11ULL, NULL), 0);

	/* Block 12: logged in T=11 and revoked with explicit bh_in (forgotten). */
	err = jbd2_journal_get_write_access(handle, bh12);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		memset(bh12->b_data, 0xbb, fx->blocksize);
		set_buffer_uptodate(bh12);
		KUNIT_EXPECT_EQ(test, jbd2_journal_dirty_metadata(handle, bh12),
				0);
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 12ULL, bh12), 0);

	brelse(bh10);
	brelse(bh11);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* Verify T=11 wrote both the revoke block and the descriptor block. */
	rh = (const jbd2_journal_revoke_header_t *)jbd2_test_block(fx->j_disk,
								   JBD2_TEST_SINGLE_JFIRST);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_header.h_blocktype),
			(u32)JBD2_REVOKE_BLOCK);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(rh->r_count), 24U);
	hdr = (const journal_header_t *)jbd2_test_block(fx->j_disk,
							JBD2_TEST_SINGLE_JFIRST + 1);
	KUNIT_EXPECT_EQ(test, be32_to_cpu(hdr->h_blocktype),
			(u32)JBD2_DESCRIPTOR_BLOCK);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);

	snap = jbd2_test_snapshot(test, fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	/* Canary replays; both blocks revoked in T=11 are suppressed. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[0], (u8)0x77);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 10)[1023], (u8)0x77);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);
}

static void test_revoke_recover_next_txn_suppressed(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	u8 *snap;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	/* T (TID 11): log block 11 and unrevoked canary block 30. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 11, 0xbb), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 30, 0x77), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* T+1 (TID 12): revoke block 11. */
	bh = __getblk(fx->fs_disk->bdev, 11, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	handle = jbd2__journal_start(fx->journal, 0, 0, 1, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 11ULL, bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 30)[0], (u8)0x00);

	snap = jbd2_test_snapshot(test, fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	/* Canary from T replays; block 11 revoked in T+1 is NOT replayed. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 30)[0], (u8)0x77);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 11)[0], (u8)0x00);
}

static void test_revoke_recover_prior_txn_replayed(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	handle_t *handle;
	u8 *snap;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	/* T-1 (TID 11): revoke block 12. */
	handle = jbd2__journal_start(fx->journal, 0, 0, 1, GFP_NOFS, 0, 0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(handle));
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 12ULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* T (TID 12): log block 12 with 0xcc. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 12, 0xcc), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0x00);

	snap = jbd2_test_snapshot(test, fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	/* Block logged after the T-1 revoke MUST be replayed. */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[0], (u8)0xcc);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 12)[1023], (u8)0xcc);
}

static void
test_revoke_recover_relogged_after_revoke_replayed(struct kunit *test)
{
	struct jbd2_test_fx *fx;
	struct buffer_head *bh;
	handle_t *handle;
	u8 *snap;

	fx = revoke_open_loaded_journal(test, JBD2_TEST_DEFAULT_BLKSIZE, false,
					JBD2_FEATURE_INCOMPAT_CSUM_V3, 10,
					NULL);

	/* T (TID 11): log block 13 (0x11) and canary block 31 (0x88). */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 13, 0x11), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 31, 0x88), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* T+1 (TID 12): revoke block 13. */
	bh = __getblk(fx->fs_disk->bdev, 13, fx->blocksize);
	KUNIT_ASSERT_NOT_NULL(test, bh);
	handle = jbd2__journal_start(fx->journal, 0, 0, 1, GFP_NOFS, 0, 0);
	if (IS_ERR(handle)) {
		brelse(bh);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(handle));
	}
	KUNIT_EXPECT_EQ(test, jbd2_journal_revoke(handle, 13ULL, bh), 0);
	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(handle), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	/* T+2 (TID 13): re-log block 13 with 0x22. */
	KUNIT_ASSERT_EQ(test, jbd2_test_journal_block(fx, 13, 0x22), 0);
	KUNIT_ASSERT_EQ(test, jbd2_journal_force_commit(fx->journal), 0);

	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x00);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 31)[0], (u8)0x00);

	snap = jbd2_test_snapshot(test, fx->j_disk);
	KUNIT_ASSERT_EQ(test, jbd2_test_crash_and_reopen(fx, snap, NULL), 0);

	/* Canary from T replays; block 13 replays T+2 (0x22). */
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 31)[0], (u8)0x88);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[0], (u8)0x22);
	KUNIT_EXPECT_EQ(test, jbd2_test_block(fx->fs_disk, 13)[1023], (u8)0x22);
}

/* Phase 8: concurrency ([2nd-thread], [pause-gate]) and [anon-sb] tests. */

static void test_cancel_revoke_unhashed_file_buffer_clears_bdev_alias(
		struct kunit *test)
{
	struct jbd2_test_disk *fs_disk, *j_disk;
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_fx *fx;
	struct jbd2_test_sb_params p;
	struct inode *inode;
	struct folio *folio;
	struct buffer_head *alias_bh, *file_bh;
	struct journal_head *jh;
	handle_t *h;
	const u64 blk = 16;
	int alias_ref_before, err;

	/* Separate fs_disk keeps 1 KiB file folios clear of the log on 64K PAGE_SIZE. */
	fs_disk = jbd2_test_disk_create(test, 1024,
					JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	j_disk = jbd2_test_disk_create(test, 1024,
				       JBD2_TEST_DEFAULT_DISK_BLOCKS, 0);
	asb = jbd2_test_anon_sb_create(test, fs_disk);
	inode = jbd2_test_create_data_inode(test, asb, PAGE_SIZE);
	fx = jbd2_test_fx_create_with_disks(test, j_disk, fs_disk,
					    JBD2_TEST_SEP_SB_BLK,
					    JBD2_TEST_SEP_JMAXLEN);
	fx->anon_sb = asb;

	jbd2_test_sb_params_default(&p, 1024, true);
	jbd2_test_format(j_disk, &p);
	KUNIT_ASSERT_EQ(test, jbd2_test_open(fx), 0);
	KUNIT_ASSERT_EQ(test, jbd2_test_load(fx), 0);

	/* Create file folio before __getblk so no assert fires while holding alias_bh. */
	folio = jbd2_test_folio_create(test, inode, 0, blk, 1024,
				       fs_disk->bdev);
	file_bh = folio_buffers(folio);
	folio_unlock(folio);

	alias_bh = __getblk(fs_disk->bdev, blk, 1024);
	if (!alias_bh) {
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "__getblk failed");
	}
	set_buffer_uptodate(alias_bh);

	h = jbd2__journal_start(fx->journal, 2, 0, 2, GFP_NOFS, 0, 0);
	if (IS_ERR(h)) {
		brelse(alias_bh);
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "jbd2__journal_start failed: %ld",
				     PTR_ERR(h));
	}

	/*
	 * Revoke block via hashed bdev alias (get_bh balances revoke's forget).
	 * alias_bh now has BH_Revoked and BH_RevokeValid set, and a revoke
	 * record exists in journal->j_revoke.
	 */
	get_bh(alias_bh);
	err = jbd2_journal_revoke(h, blk, alias_bh);
	KUNIT_EXPECT_EQ(test, err, 0);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(alias_bh));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(alias_bh));

	alias_ref_before = atomic_read(&alias_bh->b_count);

	/*
	 * Cancel revoke through the unhashed file-mapping buffer
	 * (!sb_is_blkdev_sb). Must delete the revoke record, clear BH_Revoked
	 * on alias_bh, and balance alias_bh->b_count (commit 981fcc5674e6).
	 */
	jh = jbd2_journal_add_journal_head(file_bh);
	jbd2_journal_cancel_revoke(h, jh);
	jbd2_journal_put_journal_head(jh);

	KUNIT_EXPECT_FALSE(test, buffer_revoked(alias_bh));
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(alias_bh));
	KUNIT_EXPECT_EQ(test, atomic_read(&alias_bh->b_count),
			alias_ref_before);
	KUNIT_EXPECT_TRUE(test, buffer_revokevalid(file_bh));
	KUNIT_EXPECT_FALSE(test, buffer_revoked(file_bh));
	KUNIT_EXPECT_EQ(test,
			jbd2_journal_test_revoke(fx->journal, blk,
						 h->h_transaction->t_tid),
			0);

	/*
	 * Second cancel when file_bh already has BH_RevokeValid=1, BH_Revoked=0
	 * (need_cancel == 0, no record in hash): must leave alias_bh untouched.
	 */
	set_buffer_revoked(alias_bh);
	jh = jbd2_journal_add_journal_head(file_bh);
	jbd2_journal_cancel_revoke(h, jh);
	jbd2_journal_put_journal_head(jh);
	KUNIT_EXPECT_TRUE(test, buffer_revoked(alias_bh));
	KUNIT_EXPECT_EQ(test, atomic_read(&alias_bh->b_count),
			alias_ref_before);
	clear_buffer_revoked(alias_bh);

	KUNIT_EXPECT_EQ(test, jbd2_journal_stop(h), 0);
	brelse(alias_bh);
	folio_put(folio);
}

static struct kunit_case jbd2_revoke_test_cases[] = {
	KUNIT_CASE(test_revoke_init_destroy_dual_tables),
	KUNIT_CASE_PARAM(test_revoke_standalone_table_sizes,
			 revoke_table_size_gen_params),
	KUNIT_CASE(test_revoke_set_test_tid_ordering),
	KUNIT_CASE(test_revoke_set_test_tid_wraparound),
	KUNIT_CASE(test_revoke_64bit_blocks_and_hash_collisions),
	KUNIT_CASE(test_revoke_clear_active_only_and_enlarged_table),
	KUNIT_CASE(test_revoke_active_with_explicit_bh),
	KUNIT_CASE(test_revoke_active_with_null_bh),
	KUNIT_CASE(test_revoke_exhausted_credits_fails_eio),
	KUNIT_CASE(test_revoke_exhausted_credits_drops_bh_ref),
	KUNIT_CASE(test_revoke_already_revoked_fails_eio),
	KUNIT_CASE(test_revoke_already_revoked_drops_bh_ref),
	KUNIT_CASE(test_revoke_aborted_handle_fails_erofs_and_drops_bh_ref),
	KUNIT_CASE_PARAM(test_cancel_revoke_direct_matrix,
			 cancel_revoke_matrix_gen_params),
	KUNIT_CASE_PARAM(test_cancel_revoke_via_get_write_access_matrix,
			 cancel_revoke_matrix_gen_params),
	KUNIT_CASE(test_revoke_cancel_revoke_uses_two_credits_one_record),
	KUNIT_CASE(test_clear_buffer_revoked_flags),
	KUNIT_CASE(test_revoke_table_switch_at_commit),
	KUNIT_CASE_PARAM(test_revoke_ondisk_format, revoke_format_gen_params),
	KUNIT_CASE_PARAM(test_revoke_capacity_boundaries,
			 revoke_format_gen_params),
	KUNIT_CASE(test_revoke_empty_table_writes_no_revoke_block),
	KUNIT_CASE(test_revoke_aborted_journal_frees_records_no_io),
	KUNIT_CASE(test_revoke_descriptor_alloc_fail_frees_records),
	KUNIT_CASE(test_revoke_descriptor_alloc_fail_aborts_journal),
	KUNIT_CASE(test_revoke_recover_same_txn_suppressed),
	KUNIT_CASE(test_revoke_recover_next_txn_suppressed),
	KUNIT_CASE(test_revoke_recover_prior_txn_replayed),
	KUNIT_CASE(test_revoke_recover_relogged_after_revoke_replayed),
	/* Phase 8: concurrency and anon-sb tests. */
	KUNIT_CASE(test_cancel_revoke_unhashed_file_buffer_clears_bdev_alias),
	{}
};

static struct kunit_suite jbd2_revoke_test_suite = {
	.name = "jbd2_revoke_test",
	.test_cases = jbd2_revoke_test_cases,
};

kunit_test_suites(&jbd2_revoke_test_suite);

MODULE_DESCRIPTION("KUnit tests for fs/jbd2/revoke.c");
MODULE_LICENSE("GPL");
