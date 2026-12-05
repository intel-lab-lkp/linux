// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for bitrev8(), bitrev16(), bitrev32(), and bitrev8x4().
 *
 * Exercises both the runtime implementation (architecture-specific or
 * generic table lookup) and the compile-time constant evaluation paths
 * defined in include/linux/bitrev.h.
 */
#include <kunit/test.h>

#include <linux/bitops.h>
#include <linux/bitrev.h>
#include <linux/build_bug.h>
#include <linux/limits.h>
#include <linux/module.h>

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

static struct kunit_case bitrev_test_cases[] = {
	KUNIT_CASE(test_bitrev8),
	KUNIT_CASE(test_bitrev16),
	KUNIT_CASE(test_bitrev32),
	KUNIT_CASE(test_bitrev8x4),
	KUNIT_CASE(test_bitrev_const),
	{},
};

static struct kunit_suite bitrev_test_suite = {
	.name = "bitrev",
	.test_cases = bitrev_test_cases,
};

kunit_test_suite(bitrev_test_suite);

MODULE_DESCRIPTION("KUnit tests for bitrev");
MODULE_LICENSE("GPL");
