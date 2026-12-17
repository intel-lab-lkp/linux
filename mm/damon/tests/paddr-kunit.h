/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DAMON Physical Address Space Operation Set Unit Tests
 */

#ifdef CONFIG_DAMON_PADDR_KUNIT_TEST

#ifndef _DAMON_PADDR_TEST_H
#define _DAMON_PADDR_TEST_H

#include <kunit/test.h>

static void damon_test_pa_core_addr(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, damon_pa_core_addr(SZ_16M, SZ_4K), SZ_4K);
	/* The conversion rounds down. */
	KUNIT_EXPECT_EQ(test, damon_pa_core_addr(SZ_8K - 1, SZ_4K), 1);
	KUNIT_EXPECT_EQ(test, damon_pa_core_addr(SZ_4K - 1, SZ_4K), 0);
}

static void damon_test_pa_addr_over_4g(struct kunit *test)
{
#ifdef CONFIG_PHYS_ADDR_T_64BIT
	unsigned long addr = SZ_4G - 1;
	unsigned long addr_unit = SZ_4K;
	u64 pa = SZ_16T - SZ_4K;

	KUNIT_EXPECT_EQ(test, damon_pa_core_addr(pa, addr_unit), addr);
#else
	kunit_skip(test, "phys_addr_t is 32-bit");
#endif
}

static void damon_test_pa_hw_sample_filter(struct kunit *test)
{
	struct damon_ctx *ctx = damon_new_ctx();
	struct damon_probe *probe;
	struct damon_filter *filter;
	struct damon_region hot_r = {
		.ar = { .start = SZ_1M / SZ_4K, .end = SZ_2M / SZ_4K },
	};
	struct damon_region cold_r = {
		.ar = { .start = SZ_2M / SZ_4K, .end = SZ_4M / SZ_4K },
	};
	struct damon_region iso_hw_r = {
		.ar = {
			.start = SZ_1M + SZ_128K,
			.end = SZ_1M + SZ_128K + SZ_4K,
		},
	};
	struct damon_region iso_user_r = {
		.ar = { .start = SZ_8M, .end = SZ_8M + SZ_4K },
	};
	struct damon_report report = {
		.type = DAMON_REPORT_TYPE_HW_SAMPLE,
		.addr_range = {
			.start = SZ_1M + SZ_128K,
			.end = SZ_1M + SZ_128K + SZ_4K,
		},
		.size = SZ_4K,
		.producer_id = 7,
		.cpu = 1,
		.tid = 42,
		.is_write = true,
	};
	struct damon_report user_report = {
		.type = DAMON_REPORT_TYPE_USER_REPORT,
		.addr_range = { .start = SZ_8M, .end = SZ_8M + SZ_4K },
		.producer_id = 9,
	};

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->addr_unit = SZ_4K;
	ctx->attrs.sample_interval = 1000000;

	probe = damon_new_probe();
	KUNIT_ASSERT_NOT_NULL(test, probe);
	filter = damon_new_filter(DAMON_FILTER_TYPE_REPORT_MADE, true, true);
	KUNIT_ASSERT_NOT_NULL(test, filter);
	filter->report_type = DAMON_REPORT_TYPE_HW_SAMPLE;
	damon_add_filter(probe, filter);
	damon_add_probe(ctx, probe);

	KUNIT_ASSERT_EQ(test, damon_submit_report(&report), 0);
	/* Region overlap matches even when sampling_addr points elsewhere. */
	KUNIT_EXPECT_TRUE(test,
			  damon_pa_filter_pass(NULL, probe, &hot_r, SZ_1M,
					       ctx));
	/* Matching producer_id passes; mismatched producer_id is rejected. */
	filter->report_producer_id = 7;
	KUNIT_EXPECT_TRUE(test,
			  damon_pa_filter_pass(NULL, probe, &hot_r, SZ_1M,
					       ctx));
	filter->report_producer_id = 8;
	KUNIT_EXPECT_FALSE(test,
			   damon_pa_filter_pass(NULL, probe, &hot_r, SZ_1M,
						ctx));
	filter->report_producer_id = 0;
	/* Unreported region is rejected. */
	KUNIT_EXPECT_FALSE(test,
			   damon_pa_filter_pass(NULL, probe, &cold_r, SZ_2M,
						ctx));

	/*
	 * Pure report-type isolation: use addr_unit == 1 so both hw_sample
	 * and user_report look up identical numerical ranges.
	 */
	ctx->addr_unit = 1;
	KUNIT_EXPECT_TRUE(test,
			  damon_pa_filter_pass(NULL, probe, &iso_hw_r,
					       SZ_1M + SZ_128K, ctx));
	filter->report_type = DAMON_REPORT_TYPE_USER_REPORT;
	KUNIT_EXPECT_FALSE(test,
			   damon_pa_filter_pass(NULL, probe, &iso_hw_r,
						SZ_1M + SZ_128K, ctx));

	KUNIT_ASSERT_EQ(test, damon_submit_report(&user_report), 0);
	KUNIT_EXPECT_TRUE(test,
			  damon_pa_filter_pass(NULL, probe, &iso_user_r,
					       SZ_8M, ctx));
	filter->report_producer_id = 9;
	KUNIT_EXPECT_TRUE(test,
			  damon_pa_filter_pass(NULL, probe, &iso_user_r,
					       SZ_8M, ctx));
	filter->report_producer_id = 10;
	KUNIT_EXPECT_FALSE(test,
			   damon_pa_filter_pass(NULL, probe, &iso_user_r,
						SZ_8M, ctx));
	filter->report_producer_id = 0;
	filter->report_type = DAMON_REPORT_TYPE_HW_SAMPLE;
	KUNIT_EXPECT_FALSE(test,
			   damon_pa_filter_pass(NULL, probe, &iso_user_r,
						SZ_8M, ctx));

	damon_destroy_ctx(ctx);
}

static struct kunit_case damon_paddr_test_cases[] = {
	KUNIT_CASE(damon_test_pa_core_addr),
	KUNIT_CASE(damon_test_pa_addr_over_4g),
	KUNIT_CASE(damon_test_pa_hw_sample_filter),
	{},
};

static struct kunit_suite damon_paddr_test_suite = {
	.name = "damon-paddr",
	.test_cases = damon_paddr_test_cases,
};
kunit_test_suite(damon_paddr_test_suite);

#endif /* _DAMON_PADDR_TEST_H */

#endif	/* CONFIG_DAMON_PADDR_KUNIT_TEST */
