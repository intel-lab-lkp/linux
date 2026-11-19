// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/gfp.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/stacktrace.h>
#include <linux/stackdepot.h>
#include <linux/string.h>

#include <asm/stackdepot.h>

#ifdef CONFIG_ARM64
#include <asm/sections.h>

static inline unsigned long stackdepot_arm64_frame(long offset)
{
	return (unsigned long)((long)_text + offset);
}
#endif

static void stackdepot_fetch_into_roundtrip(struct kunit *test)
{
	unsigned long entries[] = {
		0x101000UL,
		0x102000UL,
		0x103000UL,
	};
	unsigned long exact[ARRAY_SIZE(entries)] = {};
	unsigned long fetched[ARRAY_SIZE(entries) + 1] = {
		[ARRAY_SIZE(entries)] = 0xa5a5a5a5UL,
	};
	unsigned long expected_tail = fetched[ARRAY_SIZE(entries)];
	depot_stack_handle_t handle;
	unsigned int nr_entries;

	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);

	handle = stack_depot_save(entries, ARRAY_SIZE(entries), GFP_KERNEL);
	KUNIT_ASSERT_NE(test, handle, (depot_stack_handle_t)0);

	nr_entries = stack_depot_fetch_into(handle, exact, ARRAY_SIZE(exact));
	KUNIT_EXPECT_EQ(test, nr_entries, (unsigned int)ARRAY_SIZE(entries));
	KUNIT_EXPECT_MEMEQ(test, exact, entries, sizeof(entries));

	nr_entries = stack_depot_fetch_into(handle, fetched, ARRAY_SIZE(fetched));
	KUNIT_EXPECT_EQ(test, nr_entries, (unsigned int)ARRAY_SIZE(entries));
	KUNIT_EXPECT_MEMEQ(test, fetched, entries, sizeof(entries));
	KUNIT_EXPECT_EQ(test, fetched[ARRAY_SIZE(entries)], expected_tail);
}

static void stackdepot_fetch_into_rejects_missing_or_short_stack(struct kunit *test)
{
	unsigned long entries[] = {
		0x111000UL,
		0x112000UL,
		0x113000UL,
	};
	unsigned long fetched[ARRAY_SIZE(entries)] = {
		0xa1a1a1a1UL,
		0xb2b2b2b2UL,
		0xc3c3c3c3UL,
	};
	unsigned long expected[ARRAY_SIZE(fetched)];
	depot_stack_handle_t handle;
	unsigned int nr_entries;

	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);

	handle = stack_depot_save(entries, ARRAY_SIZE(entries), GFP_KERNEL);
	KUNIT_ASSERT_NE(test, handle, (depot_stack_handle_t)0);
	memcpy(expected, fetched, sizeof(expected));

	nr_entries = stack_depot_fetch_into(0, fetched, ARRAY_SIZE(fetched));
	KUNIT_EXPECT_EQ(test, nr_entries, 0U);
	KUNIT_EXPECT_MEMEQ(test, fetched, expected, sizeof(expected));

	nr_entries = stack_depot_fetch_into(0, NULL, 0);
	KUNIT_EXPECT_EQ(test, nr_entries, 0U);

	nr_entries = stack_depot_fetch_into(handle, fetched,
					    ARRAY_SIZE(fetched) - 1);
	KUNIT_EXPECT_EQ(test, nr_entries, 0U);
	KUNIT_EXPECT_MEMEQ(test, fetched, expected, sizeof(expected));
}

static void stackdepot_frame_raw_fallback(struct kunit *test)
{
	unsigned long frame = 0x1000UL;
	bool compressed;
	u32 payload;

#ifdef CONFIG_ARM64
	frame = (unsigned long)_text + (unsigned long)S32_MAX + 1UL;
#endif

	compressed = arch_stack_depot_frame_try_compress(frame, &payload);
	KUNIT_EXPECT_FALSE(test, compressed);
}

#if defined(CONFIG_X86_64) && !defined(CONFIG_UML)
static void stackdepot_frame_x86_64(struct kunit *test)
{
	unsigned long direct_map = 0xffff888000001000UL;
	unsigned long frame = 0xffffffff81234567UL;
	unsigned long out;
	bool compressed;
	u32 low;

	compressed = arch_stack_depot_frame_try_compress(frame, &low);
	KUNIT_EXPECT_TRUE(test, compressed);
	KUNIT_EXPECT_EQ(test, low, (u32)0x81234567);
	arch_stack_depot_frame_decompress(low, &out);
	KUNIT_EXPECT_EQ(test, out, frame);

	compressed = arch_stack_depot_frame_try_compress(direct_map, &low);
	KUNIT_EXPECT_FALSE(test, compressed);
}
#endif /* CONFIG_X86_64 && !CONFIG_UML */

#ifdef CONFIG_ARM64
static void stackdepot_frame_arm64(struct kunit *test)
{
	long negative_offset = S32_MIN;
	long positive_offset = S32_MAX;
	long offset = 0x123456;
	unsigned long frame = stackdepot_arm64_frame(offset);
	unsigned long out;
	bool compressed;
	u32 payload;

	compressed = arch_stack_depot_frame_try_compress(frame, &payload);
	KUNIT_EXPECT_TRUE(test, compressed);
	KUNIT_EXPECT_EQ(test, payload, (u32)(s32)offset);
	arch_stack_depot_frame_decompress(payload, &out);
	KUNIT_EXPECT_EQ(test, out, frame);

	frame = stackdepot_arm64_frame(negative_offset);
	compressed = arch_stack_depot_frame_try_compress(frame, &payload);
	KUNIT_EXPECT_TRUE(test, compressed);
	KUNIT_EXPECT_EQ(test, payload, (u32)(s32)negative_offset);
	arch_stack_depot_frame_decompress(payload, &out);
	KUNIT_EXPECT_EQ(test, out, frame);

	frame = stackdepot_arm64_frame(positive_offset);
	compressed = arch_stack_depot_frame_try_compress(frame, &payload);
	KUNIT_EXPECT_TRUE(test, compressed);
	KUNIT_EXPECT_EQ(test, payload, (u32)(s32)positive_offset);
	arch_stack_depot_frame_decompress(payload, &out);
	KUNIT_EXPECT_EQ(test, out, frame);
}
#endif /* CONFIG_ARM64 */

#if (defined(CONFIG_X86_64) && !defined(CONFIG_UML)) || defined(CONFIG_ARM64)
#define STACKDEPOT_TEST_COMPRESSED

/* Return a distinct compressible frame for each @i. */
static unsigned long stackdepot_compressible_frame(unsigned int i)
{
#ifdef CONFIG_ARM64
	return stackdepot_arm64_frame(0x1000L * (i + 1));
#else
	return 0xffffffff81000000UL + 0x1000UL * (i + 1);
#endif
}

/* Return a frame that cannot be compressed but has the same 32-bit payload. */
static unsigned long stackdepot_raw_frame(unsigned int i)
{
#ifdef CONFIG_ARM64
	return stackdepot_compressible_frame(i) + BIT_ULL(32);
#else
	return stackdepot_compressible_frame(i) & U32_MAX;
#endif
}

static void stackdepot_compressed_frames(struct kunit *test)
{
	unsigned long compressible[3], mixed[3], fetched[3];
	depot_stack_handle_t compressed_handle, mixed_handle;
	struct stack_record *record;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(compressible); i++)
		compressible[i] = stackdepot_compressible_frame(0x100 + i);
	memcpy(mixed, compressible, sizeof(mixed));
	mixed[1] = stackdepot_raw_frame(0x101);

	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);

	compressed_handle = stack_depot_save(compressible,
					     ARRAY_SIZE(compressible), GFP_KERNEL);
	KUNIT_ASSERT_NE(test, compressed_handle, (depot_stack_handle_t)0);
	mixed_handle = stack_depot_save(mixed, ARRAY_SIZE(mixed), GFP_KERNEL);
	KUNIT_ASSERT_NE(test, mixed_handle, (depot_stack_handle_t)0);
	/* Equal payloads must not make different stacks compare equal. */
	KUNIT_EXPECT_NE(test, compressed_handle, mixed_handle);
	KUNIT_EXPECT_EQ(test, stack_depot_save(compressible, ARRAY_SIZE(compressible),
					       GFP_KERNEL), compressed_handle);

	record = __stack_depot_get_stack_record(compressed_handle);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_EXPECT_TRUE(test, record->flags & STACK_RECORD_COMPRESSED);
	record = __stack_depot_get_stack_record(mixed_handle);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_EXPECT_FALSE(test, record->flags & STACK_RECORD_COMPRESSED);

	KUNIT_EXPECT_EQ(test, stack_depot_fetch_into(compressed_handle, fetched,
						     ARRAY_SIZE(fetched)),
			(unsigned int)ARRAY_SIZE(compressible));
	KUNIT_EXPECT_MEMEQ(test, fetched, compressible, sizeof(compressible));
	KUNIT_EXPECT_EQ(test, stack_depot_fetch_into(mixed_handle, fetched,
						     ARRAY_SIZE(fetched)),
			(unsigned int)ARRAY_SIZE(mixed));
	KUNIT_EXPECT_MEMEQ(test, fetched, mixed, sizeof(mixed));
}

/* Evictable records are max-size, so their frames are not compressed. */
static void stackdepot_get_record_not_compressed(struct kunit *test)
{
	unsigned long entries[3], fetched[3];
	depot_stack_handle_t handle;
	struct stack_record *record;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(entries); i++)
		entries[i] = stackdepot_compressible_frame(0x200 + i);

	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);

	handle = stack_depot_save_flags(entries, ARRAY_SIZE(entries), GFP_KERNEL,
					STACK_DEPOT_FLAG_CAN_ALLOC |
					STACK_DEPOT_FLAG_GET);
	KUNIT_ASSERT_NE(test, handle, (depot_stack_handle_t)0);
	record = __stack_depot_get_stack_record(handle);
	KUNIT_ASSERT_NOT_NULL(test, record);
	KUNIT_EXPECT_FALSE(test, record->flags & STACK_RECORD_COMPRESSED);
	KUNIT_EXPECT_EQ(test, stack_depot_fetch_into(handle, fetched,
						     ARRAY_SIZE(fetched)),
			(unsigned int)ARRAY_SIZE(entries));
	KUNIT_EXPECT_MEMEQ(test, fetched, entries, sizeof(entries));
	stack_depot_put(handle);
}
#endif

/* stack_depot_snprint() must match stack_trace_snprint(), with truncation. */
static void stackdepot_snprint_matches_stack_trace(struct kunit *test)
{
	const unsigned int nr = min(40, CONFIG_STACKDEPOT_MAX_FRAMES);
	const size_t size = 4096;
	unsigned long entries[40];
	depot_stack_handle_t handle;
	char *got, *want;
	unsigned int i;

	for (i = 0; i < nr; i++) {
#ifdef STACKDEPOT_TEST_COMPRESSED
		entries[i] = stackdepot_compressible_frame(0x300 + i);
#else
		entries[i] = 0x301000UL + 0x1000UL * i;
#endif
	}
	got = kunit_kzalloc(test, size, GFP_KERNEL);
	want = kunit_kzalloc(test, size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, got);
	KUNIT_ASSERT_NOT_NULL(test, want);

	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);
	handle = stack_depot_save(entries, nr, GFP_KERNEL);
	KUNIT_ASSERT_NE(test, handle, (depot_stack_handle_t)0);

	KUNIT_EXPECT_EQ(test, stack_depot_snprint(handle, got, size, 2),
			stack_trace_snprint(want, size, entries, nr, 2));
	KUNIT_EXPECT_STREQ(test, got, want);

	/* Truncate part-way through the trace. */
	memset(got, 0, size);
	memset(want, 0, size);
	KUNIT_EXPECT_EQ(test, stack_depot_snprint(handle, got, 700, 0),
			stack_trace_snprint(want, 700, entries, nr, 0));
	KUNIT_EXPECT_STREQ(test, got, want);
}

static struct kunit_case stackdepot_test_cases[] = {
	KUNIT_CASE(stackdepot_fetch_into_roundtrip),
	KUNIT_CASE(stackdepot_fetch_into_rejects_missing_or_short_stack),
	KUNIT_CASE(stackdepot_snprint_matches_stack_trace),
	KUNIT_CASE(stackdepot_frame_raw_fallback),
#if defined(CONFIG_X86_64) && !defined(CONFIG_UML)
	KUNIT_CASE(stackdepot_frame_x86_64),
#endif
#ifdef CONFIG_ARM64
	KUNIT_CASE(stackdepot_frame_arm64),
#endif
#ifdef STACKDEPOT_TEST_COMPRESSED
	KUNIT_CASE(stackdepot_compressed_frames),
	KUNIT_CASE(stackdepot_get_record_not_compressed),
#endif
	{}
};

static struct kunit_suite stackdepot_test_suite = {
	.name = "stackdepot",
	.test_cases = stackdepot_test_cases,
};

kunit_test_suite(stackdepot_test_suite);

MODULE_DESCRIPTION("KUnit tests for stack depot");
MODULE_AUTHOR("Caleb Kan <ckan@cloudflare.com>");
MODULE_LICENSE("GPL");
