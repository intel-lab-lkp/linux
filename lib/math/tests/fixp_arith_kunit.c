// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>
#include <linux/fixp-arith.h>

static void fixp_negative_peak_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, fixp_sin16(-90), -32767);
	KUNIT_EXPECT_EQ(test, fixp_cos16(180), -32767);
}

static void fixp_positive_peak_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, fixp_sin16(90), 32767);
	KUNIT_EXPECT_EQ(test, fixp_cos16(0), 32767);
}

static void fixp_zero_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, fixp_sin16(180), 0);
	KUNIT_EXPECT_EQ(test, fixp_cos16(90), 0);
}

static void fixp_near_peak_test(struct kunit *test)
{
	KUNIT_EXPECT_GT(test, fixp_sin16(-91), -32767);
	KUNIT_EXPECT_GT(test, fixp_sin16(-89), -32767);
}

static struct kunit_case fixp_arith_cases[] = {
	KUNIT_CASE(fixp_negative_peak_test),
	KUNIT_CASE(fixp_positive_peak_test),
	KUNIT_CASE(fixp_zero_test),
	KUNIT_CASE(fixp_near_peak_test),
	{}
};

static struct kunit_suite fixp_arith_suite = {
	.name = "fixp-arith",
	.test_cases = fixp_arith_cases,
};

kunit_test_suite(fixp_arith_suite);

MODULE_DESCRIPTION("Tests for fixed-point trigonometry");
MODULE_LICENSE("GPL");
