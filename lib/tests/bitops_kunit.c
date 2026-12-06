// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Intel Corporation
 * Copyright (C) 2026 Ryota Sakamoto <sakamo.ryota@gmail.com>
 */

#include <linux/bitops.h>
#include <linux/bitrev.h>
#include <linux/build_bug.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <kunit/test.h>

/* use an enum because that's the most common BITMAP usage */
enum bitops_fun {
	BITOPS_4 = 4,
	BITOPS_7 = 7,
	BITOPS_11 = 11,
	BITOPS_31 = 31,
	BITOPS_88 = 88,
	BITOPS_LENGTH = 256
};

struct bitops_test_case {
	const char *str;
	const long nr;
};

static struct bitops_test_case bitops_cases[] = {
	{
		.str = "BITOPS_4",
		.nr = BITOPS_4,
	},
	{
		.str = "BITOPS_7",
		.nr = BITOPS_7,
	},
	{
		.str = "BITOPS_11",
		.nr = BITOPS_11,
	},
	{
		.str = "BITOPS_31",
		.nr = BITOPS_31,
	},
	{
		.str = "BITOPS_88",
		.nr = BITOPS_88,
	},
};

KUNIT_ARRAY_PARAM_DESC(bitops, bitops_cases, str);

static void test_set_bit_clear_bit(struct kunit *test)
{
	const struct bitops_test_case *params = test->param_value;
	DECLARE_BITMAP(bitmap, BITOPS_LENGTH);
	int bit_set;

	bitmap_zero(bitmap, BITOPS_LENGTH);

	set_bit(params->nr, bitmap);
	KUNIT_EXPECT_TRUE(test, test_bit(params->nr, bitmap));

	clear_bit(params->nr, bitmap);
	KUNIT_EXPECT_FALSE(test, test_bit(params->nr, bitmap));

	bit_set = find_first_bit(bitmap, BITOPS_LENGTH);
	KUNIT_EXPECT_EQ(test, bit_set, BITOPS_LENGTH);
}

static void test_change_bit(struct kunit *test)
{
	const struct bitops_test_case *params = test->param_value;
	DECLARE_BITMAP(bitmap, BITOPS_LENGTH);
	int bit_set;

	bitmap_zero(bitmap, BITOPS_LENGTH);

	change_bit(params->nr, bitmap);
	KUNIT_EXPECT_TRUE(test, test_bit(params->nr, bitmap));

	change_bit(params->nr, bitmap);
	KUNIT_EXPECT_FALSE(test, test_bit(params->nr, bitmap));

	bit_set = find_first_bit(bitmap, BITOPS_LENGTH);
	KUNIT_EXPECT_EQ(test, bit_set, BITOPS_LENGTH);
}

static void test_test_and_set_bit_test_and_clear_bit(struct kunit *test)
{
	const struct bitops_test_case *params = test->param_value;
	DECLARE_BITMAP(bitmap, BITOPS_LENGTH);
	int bit_set;

	bitmap_zero(bitmap, BITOPS_LENGTH);

	KUNIT_EXPECT_FALSE(test, test_and_set_bit(params->nr, bitmap));
	KUNIT_EXPECT_TRUE(test, test_bit(params->nr, bitmap));

	KUNIT_EXPECT_TRUE(test, test_and_set_bit(params->nr, bitmap));
	KUNIT_EXPECT_TRUE(test, test_bit(params->nr, bitmap));

	KUNIT_EXPECT_TRUE(test, test_and_clear_bit(params->nr, bitmap));
	KUNIT_EXPECT_FALSE(test, test_bit(params->nr, bitmap));

	KUNIT_EXPECT_FALSE(test, test_and_clear_bit(params->nr, bitmap));
	KUNIT_EXPECT_FALSE(test, test_bit(params->nr, bitmap));

	bit_set = find_first_bit(bitmap, BITOPS_LENGTH);
	KUNIT_EXPECT_EQ(test, bit_set, BITOPS_LENGTH);
}

static void test_test_and_change_bit(struct kunit *test)
{
	const struct bitops_test_case *params = test->param_value;
	DECLARE_BITMAP(bitmap, BITOPS_LENGTH);
	int bit_set;

	bitmap_zero(bitmap, BITOPS_LENGTH);

	KUNIT_EXPECT_FALSE(test, test_and_change_bit(params->nr, bitmap));
	KUNIT_EXPECT_TRUE(test, test_bit(params->nr, bitmap));

	KUNIT_EXPECT_TRUE(test, test_and_change_bit(params->nr, bitmap));
	KUNIT_EXPECT_FALSE(test, test_bit(params->nr, bitmap));

	bit_set = find_first_bit(bitmap, BITOPS_LENGTH);
	KUNIT_EXPECT_EQ(test, bit_set, BITOPS_LENGTH);
}

struct order_test_case {
	const char *str;
	const unsigned int count;
	const int expected;
};

static struct order_test_case order_test_cases[] = {
	{"0x00000003", 0x00000003,  2},
	{"0x00000004", 0x00000004,  2},
	{"0x00001fff", 0x00001fff, 13},
	{"0x00002000", 0x00002000, 13},
	{"0x50000000", 0x50000000, 31},
	{"0x80000000", 0x80000000, 31},
	{"0x80003000", 0x80003000, 32},
};

KUNIT_ARRAY_PARAM_DESC(order, order_test_cases, str);

static void test_get_count_order(struct kunit *test)
{
	const struct order_test_case *params = test->param_value;

	KUNIT_EXPECT_EQ(test, get_count_order(params->count), params->expected);
	KUNIT_EXPECT_EQ(test, get_count_order_long(params->count), params->expected);
}

#ifdef CONFIG_64BIT
struct order_long_test_case {
	const char *str;
	const unsigned long count;
	const int expected;
};

static struct order_long_test_case order_long_test_cases[] = {
	{"0x0000000300000000", 0x0000000300000000, 34},
	{"0x0000000400000000", 0x0000000400000000, 34},
	{"0x00001fff00000000", 0x00001fff00000000, 45},
	{"0x0000200000000000", 0x0000200000000000, 45},
	{"0x5000000000000000", 0x5000000000000000, 63},
	{"0x8000000000000000", 0x8000000000000000, 63},
	{"0x8000300000000000", 0x8000300000000000, 64},
};

KUNIT_ARRAY_PARAM_DESC(order_long, order_long_test_cases, str);

static void test_get_count_order_long(struct kunit *test)
{
	const struct order_long_test_case *params = test->param_value;

	KUNIT_EXPECT_EQ(test, get_count_order_long(params->count), params->expected);
}
#endif

static u32 reference_bitrev(u32 val, unsigned int bits)
{
	u32 res = 0;
	unsigned int i;

	for (i = 0; i < bits; i++) {
		res = (res << 1) | (val & 1U);
		val >>= 1;
	}

	return res;
}

static void test_bitrev8(struct kunit *test)
{
	unsigned int i;

	for (i = 0; i <= U8_MAX; i++) {
		u8 val = i;
		u8 rev;

		OPTIMIZER_HIDE_VAR(val);
		rev = bitrev8(val);
		KUNIT_EXPECT_EQ(test, rev, (u8)reference_bitrev(i, 8));

		OPTIMIZER_HIDE_VAR(rev);
		KUNIT_EXPECT_EQ(test, bitrev8(rev), (u8)i);
	}
}

static void test_bitrev16(struct kunit *test)
{
	static const struct {
		u16 val;
		u16 expected;
	} cases[] = {
		{ 0x0000, 0x0000 },
		{ 0x0001, 0x8000 },
		{ 0x8000, 0x0001 },
		{ 0x00ff, 0xff00 },
		{ 0xff00, 0x00ff },
		{ 0x5555, 0xaaaa },
		{ 0xaaaa, 0x5555 },
		{ 0x0f0f, 0xf0f0 },
		{ 0x1234, 0x2c48 },
		{ U16_MAX, U16_MAX },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u16 val = cases[i].val;
		u16 rev;

		OPTIMIZER_HIDE_VAR(val);
		rev = bitrev16(val);
		KUNIT_EXPECT_EQ(test, rev, cases[i].expected);

		OPTIMIZER_HIDE_VAR(rev);
		KUNIT_EXPECT_EQ(test, bitrev16(rev), cases[i].val);
	}

	for (i = 0; i < 16; i++) {
		u16 single = BIT(i);
		u16 expected = BIT(15 - i);
		u16 inverted = ~single;

		OPTIMIZER_HIDE_VAR(single);
		OPTIMIZER_HIDE_VAR(inverted);
		KUNIT_EXPECT_EQ(test, bitrev16(single), expected);
		KUNIT_EXPECT_EQ(test, bitrev16(inverted), (u16)~expected);
	}
}

static void test_bitrev32(struct kunit *test)
{
	static const struct {
		u32 val;
		u32 expected;
	} cases[] = {
		{ 0x00000000U, 0x00000000U },
		{ 0x00000001U, 0x80000000U },
		{ 0x80000000U, 0x00000001U },
		{ 0x0000ffffU, 0xffff0000U },
		{ 0xffff0000U, 0x0000ffffU },
		{ 0x55555555U, 0xaaaaaaaaU },
		{ 0xaaaaaaaaU, 0x55555555U },
		{ 0x12345678U, 0x1e6a2c48U },
		{ U32_MAX, U32_MAX },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u32 val = cases[i].val;
		u32 rev;

		OPTIMIZER_HIDE_VAR(val);
		rev = bitrev32(val);
		KUNIT_EXPECT_EQ(test, rev, cases[i].expected);

		OPTIMIZER_HIDE_VAR(rev);
		KUNIT_EXPECT_EQ(test, bitrev32(rev), cases[i].val);
	}

	for (i = 0; i < 32; i++) {
		u32 single = BIT(i);
		u32 expected = BIT(31 - i);
		u32 inverted = ~single;

		OPTIMIZER_HIDE_VAR(single);
		OPTIMIZER_HIDE_VAR(inverted);
		KUNIT_EXPECT_EQ(test, bitrev32(single), expected);
		KUNIT_EXPECT_EQ(test, bitrev32(inverted), ~expected);
	}
}

static void test_bitrev8x4(struct kunit *test)
{
	static const struct {
		u32 val;
		u32 expected;
	} cases[] = {
		{ 0x00000000U, 0x00000000U },
		{ 0x01020408U, 0x80402010U },
		{ 0x80402010U, 0x01020408U },
		{ 0x55555555U, 0xaaaaaaaaU },
		{ 0xaaaaaaaaU, 0x55555555U },
		{ 0x0f0f0f0fU, 0xf0f0f0f0U },
		{ 0x12345678U, 0x482c6a1eU },
		{ U32_MAX, U32_MAX },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u32 val = cases[i].val;
		u32 rev;

		OPTIMIZER_HIDE_VAR(val);
		rev = bitrev8x4(val);
		KUNIT_EXPECT_EQ(test, rev, cases[i].expected);

		OPTIMIZER_HIDE_VAR(rev);
		KUNIT_EXPECT_EQ(test, bitrev8x4(rev), cases[i].val);
	}

	for (i = 0; i < 32; i++) {
		unsigned int byte_shift = (i / 8) * 8;
		unsigned int bit_in_byte = i % 8;
		u32 single = BIT(i);
		u32 expected = BIT(byte_shift + (7 - bit_in_byte));

		OPTIMIZER_HIDE_VAR(single);
		KUNIT_EXPECT_EQ(test, bitrev8x4(single), expected);
	}
}

static void test_bitrev_const(struct kunit *test)
{
	BUILD_BUG_ON(bitrev8(0x00) != 0x00);
	BUILD_BUG_ON(bitrev8(0x01) != 0x80);
	BUILD_BUG_ON(bitrev8(0xa5) != 0xa5);
	BUILD_BUG_ON(bitrev8(0x12) != 0x48);
	BUILD_BUG_ON(bitrev8(0xff) != 0xff);

	BUILD_BUG_ON(bitrev16(0x0000) != 0x0000);
	BUILD_BUG_ON(bitrev16(0x1234) != 0x2c48);
	BUILD_BUG_ON(bitrev16(0xffff) != 0xffff);

	BUILD_BUG_ON(bitrev32(0x00000000U) != 0x00000000U);
	BUILD_BUG_ON(bitrev32(0x12345678U) != 0x1e6a2c48U);
	BUILD_BUG_ON(bitrev32(0xffffffffU) != 0xffffffffU);

	BUILD_BUG_ON(bitrev8x4(0x00000000U) != 0x00000000U);
	BUILD_BUG_ON(bitrev8x4(0x12345678U) != 0x482c6a1eU);
	BUILD_BUG_ON(bitrev8x4(0xffffffffU) != 0xffffffffU);

	KUNIT_EXPECT_EQ(test, bitrev8(0x12), (u8)0x48);
	KUNIT_EXPECT_EQ(test, bitrev16(0x1234), (u16)0x2c48);
	KUNIT_EXPECT_EQ(test, bitrev32(0x12345678U), 0x1e6a2c48U);
	KUNIT_EXPECT_EQ(test, bitrev8x4(0x12345678U), 0x482c6a1eU);
}

static struct kunit_case bitops_test_cases[] = {
	KUNIT_CASE_PARAM(test_set_bit_clear_bit, bitops_gen_params),
	KUNIT_CASE_PARAM(test_change_bit, bitops_gen_params),
	KUNIT_CASE_PARAM(test_test_and_set_bit_test_and_clear_bit, bitops_gen_params),
	KUNIT_CASE_PARAM(test_test_and_change_bit, bitops_gen_params),
	KUNIT_CASE_PARAM(test_get_count_order, order_gen_params),
#ifdef CONFIG_64BIT
	KUNIT_CASE_PARAM(test_get_count_order_long, order_long_gen_params),
#endif
	KUNIT_CASE(test_bitrev8),
	KUNIT_CASE(test_bitrev16),
	KUNIT_CASE(test_bitrev32),
	KUNIT_CASE(test_bitrev8x4),
	KUNIT_CASE(test_bitrev_const),
	{},
};

static struct kunit_suite bitops_test_suite = {
	.name = "bitops",
	.test_cases = bitops_test_cases,
};

kunit_test_suite(bitops_test_suite);

MODULE_AUTHOR("Jesse Brandeburg <jesse.brandeburg@intel.com>");
MODULE_AUTHOR("Wei Yang <richard.weiyang@gmail.com>");
MODULE_AUTHOR("Ryota Sakamoto <sakamo.ryota@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Bit testing module");
