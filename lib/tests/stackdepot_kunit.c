// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/gfp.h>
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
