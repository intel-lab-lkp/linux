// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Sreeraj S Kurup
 *
 * config-rom-iterator-test.c - KUnit tests for configuration ROM iterator.
 */

#include <kunit/test.h>

static void test_csr_iterator_with_valid_entries(struct kunit *test)
{
	static const u32 directory[] = {
		0x00020000,	/* Two entries. */
		0x12001234,
		0x34005678,
	};
	struct fw_csr_iterator ci;
	int key, value;

	fw_csr_iterator_init(&ci, directory);

	KUNIT_EXPECT_TRUE(test,
			  fw_csr_iterator_next(&ci, &key, &value));
	KUNIT_EXPECT_EQ(test, key, 0x12);
	KUNIT_EXPECT_EQ(test, value, 0x001234);

	KUNIT_EXPECT_TRUE(test,
			  fw_csr_iterator_next(&ci, &key, &value));
	KUNIT_EXPECT_EQ(test, key, 0x34);
	KUNIT_EXPECT_EQ(test, value, 0x005678);

	KUNIT_EXPECT_FALSE(test,
			   fw_csr_iterator_next(&ci, &key, &value));
}

static void test_csr_iterator_at_end(struct kunit *test)
{
	static const u32 directory[] = {
		0x00010000,	/* One entry. */
		0x12001234,
	};
	struct fw_csr_iterator ci;
	int key, value;

	fw_csr_iterator_init(&ci, directory);

	KUNIT_ASSERT_TRUE(test,
			  fw_csr_iterator_next(&ci, &key, &value));

	KUNIT_EXPECT_EQ(test, key, 0x12);
	KUNIT_EXPECT_EQ(test, value, 0x001234);

	KUNIT_EXPECT_PTR_EQ(test, ci.p, ci.end);

	/*
	 * Calling next() after the last entry must not
	 * advance the iterator beyond its end.
	 */
	KUNIT_EXPECT_FALSE(test,
			   fw_csr_iterator_next(&ci, &key, &value));

	KUNIT_EXPECT_PTR_EQ(test, ci.p, ci.end);
}

static void test_csr_iterator_empty_directory(struct kunit *test)
{
	static const u32 directory[] = {
		0x00000000,
	};
	struct fw_csr_iterator ci;
	int key, value;

	fw_csr_iterator_init(&ci, directory);

	KUNIT_EXPECT_FALSE(test,
			   fw_csr_iterator_next(&ci, &key, &value));

	KUNIT_EXPECT_PTR_EQ(test, ci.p, ci.end);
}

static struct kunit_case csr_iterator_test_cases[] = {
	KUNIT_CASE(test_csr_iterator_with_valid_entries),
	KUNIT_CASE(test_csr_iterator_at_end),
	KUNIT_CASE(test_csr_iterator_empty_directory),
	{}
};

static struct kunit_suite csr_iterator_test_suite = {
	.name = "firewire-config-rom-iterator",
	.test_cases = csr_iterator_test_cases,
};

kunit_test_suite(csr_iterator_test_suite);
