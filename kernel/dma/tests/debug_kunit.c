// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

struct dma_debug_test_context {
	struct device dev;
	struct dma_debug_entry entries[2];
	bool present[2];
};

static int dma_debug_test_init(struct kunit *test)
{
	struct dma_debug_test_context *ctx;

	KUNIT_ASSERT_FALSE(test, dma_debug_disabled());
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;
	return 0;
}

static void dma_debug_test_remove(struct kunit *test, int index)
{
	struct dma_debug_test_context *ctx = test->priv;
	struct hash_bucket *bucket;
	unsigned long flags;

	if (!ctx->present[index])
		return;
	bucket = get_hash_bucket(&ctx->entries[index], &flags);
	hash_bucket_del(bucket, &ctx->entries[index]);
	ctx->present[index] = false;
	put_hash_bucket(bucket, flags);
}

static void dma_debug_test_exit(struct kunit *test)
{
	dma_debug_test_remove(test, 0);
	dma_debug_test_remove(test, 1);
}

static struct dma_debug_entry *dma_debug_test_add(struct kunit *test,
						  int index, u64 addr, u64 size)
{
	struct dma_debug_test_context *ctx = test->priv;
	struct dma_debug_entry *entry = &ctx->entries[index];
	struct hash_bucket *bucket;
	unsigned long flags;

	entry->dev = &ctx->dev;
	entry->dev_addr = addr;
	entry->size = size;
	entry->type = dma_debug_single;
	entry->direction = DMA_FROM_DEVICE;
	bucket = get_hash_bucket(entry, &flags);
	hash_bucket_add(bucket, entry);
	ctx->present[index] = true;
	put_hash_bucket(bucket, flags);
	return entry;
}

static struct dma_debug_entry *dma_debug_test_find(struct kunit *test,
						   u64 addr, u64 size)
{
	struct dma_debug_test_context *ctx = test->priv;
	struct dma_debug_entry ref = {
		.dev = &ctx->dev,
		.dev_addr = addr,
		.size = size,
		.type = dma_debug_single,
		.direction = DMA_FROM_DEVICE,
	};
	struct dma_debug_entry *entry;
	struct hash_bucket *bucket;
	unsigned long flags;

	bucket = get_hash_bucket(&ref, &flags);
	entry = bucket_find_contain(&bucket, &ref, &flags);
	lockdep_assert_held(&bucket->lock);
	put_hash_bucket(bucket, flags);
	return entry;
}

static void dma_debug_bound_lifetime_test(struct kunit *test)
{
	struct dma_debug_entry *entries;
	struct hash_bucket bucket = {};
	unsigned long bounds[7];

	entries = kunit_kcalloc(test, 3, sizeof(*entries), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, entries);
	entries[0].size = SZ_4K;
	entries[1].size = SZ_64K;
	entries[2].size = SZ_64K;
	INIT_LIST_HEAD(&bucket.list);
	spin_lock_init(&bucket.lock);
	spin_lock(&bucket.lock);
	hash_bucket_add(&bucket, &entries[0]);
	bounds[0] = bucket.max_entry_size;
	hash_bucket_add(&bucket, &entries[1]);
	hash_bucket_add(&bucket, &entries[2]);
	bounds[1] = bucket.max_entry_size;
	hash_bucket_del(&bucket, &entries[1]);
	bounds[2] = bucket.max_entry_size;
	hash_bucket_del(&bucket, &entries[2]);
	bounds[3] = bucket.max_entry_size;
	hash_bucket_del(&bucket, &entries[0]);
	bounds[4] = bucket.max_entry_size;
	hash_bucket_add(&bucket, &entries[0]);
	bounds[5] = bucket.max_entry_size;
	hash_bucket_del(&bucket, &entries[0]);
	bounds[6] = bucket.max_entry_size;
	spin_unlock(&bucket.lock);

	KUNIT_EXPECT_GE(test, bounds[0], (unsigned long)SZ_4K);
	KUNIT_EXPECT_GE(test, bounds[1], (unsigned long)SZ_64K);
	KUNIT_EXPECT_GE(test, bounds[2], (unsigned long)SZ_64K);
	KUNIT_EXPECT_GE(test, bounds[3], (unsigned long)SZ_4K);
	KUNIT_EXPECT_EQ(test, bounds[4], 0UL);
	KUNIT_EXPECT_GE(test, bounds[5], (unsigned long)SZ_4K);
	KUNIT_EXPECT_EQ(test, bounds[6], 0UL);
}

static void dma_debug_sync_range_test(struct kunit *test)
{
	const u64 addr = 0x10001ff0;
	const struct {
		u64 offset, size;
		bool match;
	} cases[] = {
		{ 0, 64, true }, { 1, 15, true }, { 16, 48, true },
		{ 63, 1, true }, { 0, 65, false }, { 16, 65, false },
		{ 16, 49, false }, { 64, 1, false }, { 16, BIT_ULL(63), false },
	};
	struct dma_debug_entry *mapping, *entry, *expected;
	int i;

	mapping = dma_debug_test_add(test, 0, addr, 64);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		entry = dma_debug_test_find(test, addr + cases[i].offset,
					    cases[i].size);
		expected = NULL;
		if (cases[i].match)
			expected = mapping;
		KUNIT_EXPECT_PTR_EQ_MSG(test, entry, expected,
					"offset=%llu size=%llu",
					cases[i].offset, cases[i].size);
	}
	entry = dma_debug_test_find(test, 0, 64);
	KUNIT_EXPECT_PTR_EQ(test, entry, NULL);
	dma_debug_test_remove(test, 0);
	mapping = dma_debug_test_add(test, 0,
				     (HASH_SIZE << HASH_FN_SHIFT) - 16, 64);
	entry = dma_debug_test_find(test, mapping->dev_addr + 16, 48);
	KUNIT_EXPECT_PTR_EQ(test, entry, mapping);
	entry = dma_debug_test_find(test, mapping->dev_addr + 16, 49);
	KUNIT_EXPECT_PTR_EQ(test, entry, NULL);
}

static void dma_debug_sync_overflow_test(struct kunit *test)
{
	struct dma_debug_entry *mapping, *entry;
	u64 addr = 0x10002000;
	u64 size = U64_MAX - addr + 2;

	mapping = dma_debug_test_add(test, 0, addr - 16, 64);
	entry = dma_debug_test_find(test, addr, size);
	KUNIT_EXPECT_PTR_EQ(test, entry, mapping);
	dma_debug_test_add(test, 1, addr - SZ_8K - 1, size + SZ_8K + 2);
	entry = dma_debug_test_find(test, addr, size);
	KUNIT_EXPECT_PTR_EQ(test, entry, mapping);
}

static void dma_debug_lookup_retry_test(struct kunit *test)
{
	struct dma_debug_test_context *ctx = test->priv;
	struct dma_debug_entry *mapping = &ctx->entries[0], *entry;
	struct hash_bucket *bucket;
	unsigned long flags;
	int i;

	mapping->dev = &ctx->dev;
	mapping->size = SZ_16K;
	mapping->type = dma_debug_single;
	mapping->direction = DMA_FROM_DEVICE;
	/* An empty bucket lets us inject a stale hint for only our mapping. */
	for (i = 0; i < HASH_SIZE; i++) {
		mapping->dev_addr = (HASH_SIZE + i) << HASH_FN_SHIFT;
		bucket = get_hash_bucket(mapping, &flags);
		if (list_empty(&bucket->list))
			break;
		put_hash_bucket(bucket, flags);
	}
	if (i == HASH_SIZE) {
		kunit_skip(test, "no empty DMA-debug bucket");
		return;
	}
	hash_bucket_add(bucket, mapping);
	WRITE_ONCE(bucket->max_entry_size, 0);
	ctx->present[0] = true;
	put_hash_bucket(bucket, flags);
	entry = dma_debug_test_find(test, mapping->dev_addr + SZ_8K, 64);
	KUNIT_EXPECT_PTR_EQ(test, entry, mapping);
}

static struct kunit_case dma_debug_cases[] = {
	KUNIT_CASE(dma_debug_bound_lifetime_test),
	KUNIT_CASE(dma_debug_sync_range_test),
	KUNIT_CASE(dma_debug_sync_overflow_test),
	KUNIT_CASE(dma_debug_lookup_retry_test),
	{}
};

static struct kunit_suite dma_debug_suite = {
	.name = "dma-debug",
	.init = dma_debug_test_init,
	.exit = dma_debug_test_exit,
	.test_cases = dma_debug_cases,
};

kunit_test_suite(dma_debug_suite);
