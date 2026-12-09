// SPDX-License-Identifier: MIT
/*
 * Copyright 2022 Advanced Micro Devices, Inc.
 */

#include <kunit/test.h>
#include <drm/drm_fixed.h>

static void drm_test_sm2fixp(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, 0x7fffffffffffffffll, ((1ull << 63) - 1));

	/* 1 */
	KUNIT_EXPECT_EQ(test, drm_int2fixp(1), drm_sm2fixp(1ull << DRM_FIXED_POINT));

	/* -1 */
	KUNIT_EXPECT_EQ(test, drm_int2fixp(-1),
			drm_sm2fixp((1ull << 63) | (1ull << DRM_FIXED_POINT)));

	/* 0.5 */
	KUNIT_EXPECT_EQ(test, drm_fixp_from_fraction(1, 2),
			drm_sm2fixp(1ull << (DRM_FIXED_POINT - 1)));

	/* -0.5 */
	KUNIT_EXPECT_EQ(test, drm_fixp_from_fraction(-1, 2),
			drm_sm2fixp((1ull << 63) | (1ull << (DRM_FIXED_POINT - 1))));
}

static void drm_test_int2fixp(struct kunit *test)
{
	/* 1 */
	KUNIT_EXPECT_EQ(test, 1ll << 32, drm_int2fixp(1));

	/* -1 */
	KUNIT_EXPECT_EQ(test, -(1ll << 32), drm_int2fixp(-1));

	/* 1 + (-1) = 0 */
	KUNIT_EXPECT_EQ(test, 0, drm_int2fixp(1) + drm_int2fixp(-1));

	/* 1 / 2 */
	KUNIT_EXPECT_EQ(test, 1ll << 31, drm_fixp_from_fraction(1, 2));

	/* -0.5 */
	KUNIT_EXPECT_EQ(test, -(1ll << 31), drm_fixp_from_fraction(-1, 2));

	/* (1 / 2) + (-1) = 0.5 */
	KUNIT_EXPECT_EQ(test, 1ll << 31, drm_fixp_from_fraction(-1, 2) + drm_int2fixp(1));

	/* (1 / 2) - 1) = 0.5 */
	KUNIT_EXPECT_EQ(test, -(1ll << 31), drm_fixp_from_fraction(1, 2) + drm_int2fixp(-1));

	/* (1 / 2) - 1) = 0.5 */
	KUNIT_EXPECT_EQ(test, -(1ll << 31), drm_fixp_from_fraction(1, 2) - drm_int2fixp(1));
}

static const struct drm_ceil_case {
	const char *name;
	s64 value;
	int expected;
} drm_ceil_cases[] = {
	{ "minus_one_and_a_half", -(3LL << 31), -1 },
	{ "minus_one", -(1LL << 32), -1 },
	{ "minus_one_half", -(1LL << 31), 0 },
	{ "min_value", S64_MIN, INT_MIN },
	{ "zero", 0, 0 },
	{ "one_half", 1LL << 31, 1 },
	{ "one", 1LL << 32, 1 },
};

KUNIT_ARRAY_PARAM_DESC(drm_ceil, drm_ceil_cases, name);

static void drm_test_fixp2int_ceil(struct kunit *test)
{
	const struct drm_ceil_case *param = test->param_value;

	KUNIT_EXPECT_EQ(test, drm_fixp2int_ceil(param->value), param->expected);
}

static struct kunit_case drm_fixp_tests[] = {
	KUNIT_CASE(drm_test_int2fixp),
	KUNIT_CASE(drm_test_sm2fixp),
	KUNIT_CASE_PARAM(drm_test_fixp2int_ceil, drm_ceil_gen_params),
	{ }
};

static struct kunit_suite drm_fixp_test_suite = {
	.name = "drm_fixp",
	.test_cases = drm_fixp_tests,
};

kunit_test_suite(drm_fixp_test_suite);

MODULE_AUTHOR("AMD");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("Unit tests for drm_fixed.h");
