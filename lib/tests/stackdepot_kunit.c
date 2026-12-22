// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/gfp.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/stacktrace.h>
#include <linux/stackdepot.h>
#include <linux/string.h>

#include <asm/sections.h>

/* Stay below _stext to avoid filter_irq_stacks() truncating the trace. */
static unsigned long stackdepot_test_frame(unsigned int i)
{
	return (unsigned long)_stext - (i + 1);
}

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

static void stackdepot_fetch_into_rejects_missing_stack(struct kunit *test)
{
	unsigned long fetched[] = {
		0xa1a1a1a1UL,
		0xb2b2b2b2UL,
		0xc3c3c3c3UL,
	};
	unsigned long expected[ARRAY_SIZE(fetched)];
	unsigned int nr_entries;

	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);
	memcpy(expected, fetched, sizeof(expected));

	nr_entries = stack_depot_fetch_into(0, fetched, ARRAY_SIZE(fetched));
	KUNIT_EXPECT_EQ(test, nr_entries, 0U);
	KUNIT_EXPECT_MEMEQ(test, fetched, expected, sizeof(expected));

	nr_entries = stack_depot_fetch_into(0, NULL, 0);
	KUNIT_EXPECT_EQ(test, nr_entries, 0U);
}

#ifdef CONFIG_64BIT
/* Return a frame that cannot be compressed but has the same 32-bit payload. */
static unsigned long stackdepot_raw_frame(unsigned int i)
{
	return stackdepot_test_frame(i) + BIT_ULL(32);
}

/* Report whether a stack with a frame at _stext + @offset is compressed. */
static bool stackdepot_offset_compressed(struct kunit *test, long offset)
{
	unsigned long entries[2] = {
		(unsigned long)_stext + offset,
		stackdepot_test_frame(0x400),
	};
	unsigned long fetched[2];
	depot_stack_handle_t handle;
	struct stack_record *record;

	handle = stack_depot_save(entries, ARRAY_SIZE(entries), GFP_KERNEL);
	KUNIT_ASSERT_NE(test, handle, (depot_stack_handle_t)0);
	KUNIT_EXPECT_EQ(test, stack_depot_fetch_into(handle, fetched,
						     ARRAY_SIZE(fetched)),
			(unsigned int)ARRAY_SIZE(entries));
	KUNIT_EXPECT_MEMEQ(test, fetched, entries, sizeof(entries));
	record = __stack_depot_get_stack_record(handle);
	KUNIT_ASSERT_NOT_NULL(test, record);
	return record->flags & STACK_RECORD_COMPRESSED;
}

/* Frames within +/-2 GiB of _stext are compressed; others are not. */
static void stackdepot_compression_range(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);

	KUNIT_EXPECT_TRUE(test, stackdepot_offset_compressed(test, -0x123456));
	KUNIT_EXPECT_TRUE(test, stackdepot_offset_compressed(test, S32_MIN));
	KUNIT_EXPECT_TRUE(test, stackdepot_offset_compressed(test, S32_MAX));
	KUNIT_EXPECT_FALSE(test, stackdepot_offset_compressed(test, (long)S32_MIN - 1));
	KUNIT_EXPECT_FALSE(test, stackdepot_offset_compressed(test, (long)S32_MAX + 1));
}

static void stackdepot_compressed_frames(struct kunit *test)
{
	unsigned long compressible[3], mixed[3], fetched[3];
	depot_stack_handle_t compressed_handle, mixed_handle;
	struct stack_record *record;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(compressible); i++)
		compressible[i] = stackdepot_test_frame(0x100 + i);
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
		entries[i] = stackdepot_test_frame(0x200 + i);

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
	size_t trunc;
	int len;

	for (i = 0; i < nr; i++)
		entries[i] = stackdepot_test_frame(0x300 + i);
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

	/* Truncate half-way through the trace. */
	trunc = stack_trace_snprint(want, size, entries, nr, 0) / 2;
	memset(got, 0, size);
	memset(want, 0, size);
	len = stack_depot_snprint(handle, got, trunc, 0);
	KUNIT_EXPECT_EQ(test, len, stack_trace_snprint(want, trunc, entries, nr, 0));
	KUNIT_EXPECT_GE(test, (size_t)len, trunc);
	KUNIT_EXPECT_STREQ(test, got, want);
}

/* Skip the tests if stack depot is disabled, e.g. stack_depot_disable=on. */
static int stackdepot_test_init(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, stack_depot_init(), 0);
	if (stack_depot_disabled)
		kunit_skip(test, "stack depot is disabled");
	return 0;
}

static struct kunit_case stackdepot_test_cases[] = {
	KUNIT_CASE(stackdepot_fetch_into_roundtrip),
	KUNIT_CASE(stackdepot_fetch_into_rejects_missing_stack),
	KUNIT_CASE(stackdepot_snprint_matches_stack_trace),
#ifdef CONFIG_64BIT
	KUNIT_CASE(stackdepot_compression_range),
	KUNIT_CASE(stackdepot_compressed_frames),
	KUNIT_CASE(stackdepot_get_record_not_compressed),
#endif
	{}
};

static struct kunit_suite stackdepot_test_suite = {
	.name = "stackdepot",
	.init = stackdepot_test_init,
	.test_cases = stackdepot_test_cases,
};

kunit_test_suite(stackdepot_test_suite);

MODULE_DESCRIPTION("KUnit tests for stack depot");
MODULE_AUTHOR("Caleb Kan <ckan@cloudflare.com>");
MODULE_LICENSE("GPL");
