// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>

#include <core/subdev.h>
#include <subdev/bios.h>
#include <subdev/bios/pll.h>
#include <subdev/clk/pll.h>

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

static struct nvbios_pll make_gf108_vpll(void)
{
	return (struct nvbios_pll) {
		.refclk = 27000,
		.min_p = 1,
		.max_p = 16,
		.vco1 = {
			.min_freq = 400000,
			.max_freq = 1000000,
			.min_inputfreq = 1000,
			.max_inputfreq = 27000,
			.min_m = 1,
			.max_m = 14,
			.min_n = 8,
			.max_n = 255,
		},
	};
}

static void nvkm_pll_test_gt215_integer(struct kunit *test)
{
	struct nvkm_subdev subdev = { };
	struct nvbios_pll info = make_gf108_vpll();
	int N = 0, M = 0, P = 0;
	int ret;

	ret = gt215_pll_calc(&subdev, &info, 148500, &N, NULL, &M, &P);

	KUNIT_ASSERT_GT(test, ret, 0);
	KUNIT_ASSERT_GE(test, P, (int)info.min_p);
	KUNIT_ASSERT_LE(test, P, (int)info.max_p);
	KUNIT_ASSERT_GE(test, M, (int)info.vco1.min_m);
	KUNIT_ASSERT_LE(test, M, (int)info.vco1.max_m);
	KUNIT_EXPECT_GE(test, N, (int)info.vco1.min_n);
	KUNIT_EXPECT_LE(test, N, (int)info.vco1.max_n);
	KUNIT_EXPECT_EQ(test, ret, (int)(info.refclk * N / M / P));
	/* 148500 kHz from 27000 kHz refclk: exact match with N=66, M=2, P=6 */
	KUNIT_EXPECT_EQ(test, ret, 148500);
}

static void check_fractional_freq(struct kunit *test, struct nvbios_pll *info,
				  u32 freq)
{
	struct nvkm_subdev subdev = { };
	int N = 0, fN = 0, M = 0, P = 0;
	s64 num, den, actual_khz;
	int ret;

	ret = gt215_pll_calc(&subdev, info, freq, &N, &fN, &M, &P);

	KUNIT_ASSERT_EQ(test, ret, (int)freq);
	KUNIT_ASSERT_GE(test, P, (int)info->min_p);
	KUNIT_ASSERT_LE(test, P, (int)info->max_p);
	KUNIT_ASSERT_GE(test, M, (int)info->vco1.min_m);
	KUNIT_ASSERT_LE(test, M, (int)info->vco1.max_m);
	KUNIT_EXPECT_GE(test, N, (int)info->vco1.min_n);
	KUNIT_EXPECT_LE(test, N, (int)info->vco1.max_n);
	KUNIT_EXPECT_GE(test, fN, 0);
	KUNIT_EXPECT_LE(test, fN, 0xffff);

	/* Reconstruct frequency: refclk * (N + (s16)fN / 8192 + 0.5) / M / P */
	num = (s64)info->refclk * (((s64)N << 13) + (s16)fN + 4096);
	den = (s64)M * P << 13;
	actual_khz = div64_s64(num + (den / 2), den);
	KUNIT_EXPECT_LE(test, abs(actual_khz - (s64)freq), 1);
}

static void nvkm_pll_test_gt215_fractional(struct kunit *test)
{
	struct nvbios_pll info = make_gf108_vpll();

	/* Exact integer multiple (remainder == 0) */
	check_fractional_freq(test, &info, 106500);
	/* Non-zero remainder below refclk / 2 */
	check_fractional_freq(test, &info, 100000);
	/* Non-zero remainder at/above refclk / 2 (107500 * 9 * 2 % 27000 = 18000) */
	check_fractional_freq(test, &info, 107500);
}

static void nvkm_pll_test_gt215_p_clamping(struct kunit *test)
{
	struct nvkm_subdev subdev = { };
	struct nvbios_pll info = make_gf108_vpll();
	int N = 0, M = 0, P = 0;
	int ret;

	/* High frequency forces P down to min_p (1) */
	ret = gt215_pll_calc(&subdev, &info, 1200000, &N, NULL, &M, &P);
	KUNIT_ASSERT_GT(test, ret, 0);
	KUNIT_EXPECT_EQ(test, P, (int)info.min_p);

	/* Low frequency forces P up to max_p (16) */
	ret = gt215_pll_calc(&subdev, &info, 25175, &N, NULL, &M, &P);
	KUNIT_ASSERT_GT(test, ret, 0);
	KUNIT_EXPECT_EQ(test, P, (int)info.max_p);
}

static struct kunit_case nvkm_pll_test_cases[] = {
	KUNIT_CASE(nvkm_pll_test_gt215_integer),
	KUNIT_CASE(nvkm_pll_test_gt215_fractional),
	KUNIT_CASE(nvkm_pll_test_gt215_p_clamping),
	{ }
};

static struct kunit_suite nvkm_pll_test_suite = {
	.name = "nouveau-nvkm-pll",
	.test_cases = nvkm_pll_test_cases,
};

kunit_test_suite(nvkm_pll_test_suite);

MODULE_DESCRIPTION("KUnit tests for Nouveau nvkm PLL helpers");
MODULE_LICENSE("GPL");
