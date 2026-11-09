// SPDX-License-Identifier: GPL-2.0-only
/* SGX page-table tests. No device, hardware context, or MMIO is required. */
#include <kunit/test.h>
#include <linux/highmem.h>

#include "mmu.h"
#include "psb_drv.h"

struct psb_mmu_test_context {
	struct psb_mmu_driver driver;
	struct psb_mmu_pd *pd;
	struct page *pages[4];
};

static int psb_mmu_test_init(struct kunit *test)
{
	struct psb_mmu_test_context *ctx;
	int i;

	test->priv = NULL;
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;
	spin_lock_init(&ctx->driver.lock);
	init_rwsem(&ctx->driver.sem);
	ctx->pd = psb_mmu_alloc_pd(&ctx->driver, 1, 0);
	if (!ctx->pd)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(ctx->pages); i++) {
		ctx->pages[i] = alloc_page(GFP_DMA32);
		if (!ctx->pages[i])
			return -ENOMEM;
	}
	return 0;
}

static void psb_mmu_test_exit(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;
	int i;

	if (!ctx)
		return;

	for (i = 0; i < ARRAY_SIZE(ctx->pages); i++) {
		if (ctx->pages[i]) {
			__free_page(ctx->pages[i]);
			ctx->pages[i] = NULL;
		}
	}
	if (ctx->pd) {
		psb_mmu_free_pagedir(ctx->pd);
		ctx->pd = NULL;
	}
	test->priv = NULL;
}

static u32 psb_mmu_test_pte(struct psb_mmu_pd *pd, u32 address)
{
	struct psb_mmu_pt *pt = pd->tables[address >> PSB_PDE_SHIFT];
	u32 *entries;
	u32 value;

	if (!pt)
		return pd->invalid_pte;
	entries = kmap_local_page(pt->p);
	value = entries[(address >> PAGE_SHIFT) & 0x3ff];
	kunmap_local(entries);
	return value;
}

static void psb_mmu_zero_pages_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, NULL, 0, 0,
						   0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pfn_sequence(ctx->pd, 0,
							  0, 0, 0), 0);
	psb_mmu_remove_pages(ctx->pd, 0, 0, 0, 0);
	psb_mmu_remove_pfn_sequence(ctx->pd, 0, 0);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
}

static void psb_mmu_range_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   1, 1, 0, 0, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0xfffff000UL, 2, 0, 0, 0),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0, 4, 0, 4, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0, 4, 3, 4, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0, 4, 2, 1, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0, 4, 2, U32_MAX, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, NULL,
						   0, 1, 0, 0, 0), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
}

static void psb_mmu_last_page_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;

	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0xfffff000UL, 1, 0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0xfffff000),
			(u32)(page_to_pfn(ctx->pages[0]) << PAGE_SHIFT) |
			PSB_PTE_VALID);
	psb_mmu_remove_pages(ctx->pd, 0xfffff000UL, 1, 0, 0);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[1023], NULL);
}

static void psb_mmu_directory_boundary_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;

	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0x3ff000, 2, 0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, ctx->pd->tables[0]->count, 1U);
	KUNIT_EXPECT_EQ(test, ctx->pd->tables[1]->count, 1U);
	psb_mmu_remove_pages(ctx->pd, 0x3ff000, 2, 0, 0);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[1], NULL);
}

static void psb_mmu_collision_rollback_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;
	u32 retained;

	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages + 3,
						   0x400000, 1, 0, 0, 0), 0);
	retained = psb_mmu_test_pte(ctx->pd, 0x400000);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0x3ff000, 2, 0, 0, 0), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0x400000), retained);
	KUNIT_EXPECT_EQ(test, ctx->pd->tables[1]->count, 1U);
}

static void psb_mmu_tiled_rollback_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;
	u32 retained;

	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages + 3,
						   0x8000, 1, 0, 0, 0), 0);
	retained = psb_mmu_test_pte(ctx->pd, 0x8000);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0x3000, 4, 2, 4, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0x3000), 0U);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0x4000), 0U);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0x7000), 0U);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0x8000), retained);
	KUNIT_EXPECT_EQ(test, ctx->pd->tables[0]->count, 1U);
}

static void psb_mmu_pfn_range_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pfn_sequence(ctx->pd, 0x100000,
							  0, 1, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pfn_sequence(ctx->pd, 0xfffff,
							  0, 2, 0), -ERANGE);
	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pfn_sequence(ctx->pd, 0xfffff,
							  0, 1, 0), 0);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0), 0xfffff001U);
	psb_mmu_remove_pfn_sequence(ctx->pd, 0, 1);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
}

static void psb_mmu_pfn_rollback_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;
	u32 retained;

	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pfn_sequence(ctx->pd, 0x100,
							  0x400000, 1, 0), 0);
	retained = psb_mmu_test_pte(ctx->pd, 0x400000);
	KUNIT_EXPECT_EQ(test, psb_mmu_insert_pfn_sequence(ctx->pd, 0x200,
							  0x3ff000, 2, 0), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
	KUNIT_EXPECT_EQ(test, psb_mmu_test_pte(ctx->pd, 0x400000), retained);
	KUNIT_EXPECT_EQ(test, ctx->pd->tables[1]->count, 1U);
}

static void psb_mmu_remove_hole_test(struct kunit *test)
{
	struct psb_mmu_test_context *ctx = test->priv;

	KUNIT_ASSERT_EQ(test, psb_mmu_insert_pages(ctx->pd, ctx->pages,
						   0x1000, 1, 0, 0, 0), 0);
	psb_mmu_remove_pages(ctx->pd, 0x2000, 1, 0, 0);
	KUNIT_EXPECT_EQ(test, ctx->pd->tables[0]->count, 1U);
	psb_mmu_remove_pages(ctx->pd, 0x1000, 1, 0, 0);
	psb_mmu_remove_pfn_sequence(ctx->pd, 0x400000, 1);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[0], NULL);
	KUNIT_EXPECT_PTR_EQ(test, ctx->pd->tables[1], NULL);
}

static struct kunit_case psb_mmu_test_cases[] = {
	KUNIT_CASE(psb_mmu_zero_pages_test),
	KUNIT_CASE(psb_mmu_range_test),
	KUNIT_CASE(psb_mmu_last_page_test),
	KUNIT_CASE(psb_mmu_directory_boundary_test),
	KUNIT_CASE(psb_mmu_collision_rollback_test),
	KUNIT_CASE(psb_mmu_tiled_rollback_test),
	KUNIT_CASE(psb_mmu_pfn_range_test),
	KUNIT_CASE(psb_mmu_pfn_rollback_test),
	KUNIT_CASE(psb_mmu_remove_hole_test),
	{}
};

static struct kunit_suite psb_mmu_test_suite = {
	.name = "psb_mmu",
	.init = psb_mmu_test_init,
	.exit = psb_mmu_test_exit,
	.test_cases = psb_mmu_test_cases,
};

kunit_test_suite(psb_mmu_test_suite);
