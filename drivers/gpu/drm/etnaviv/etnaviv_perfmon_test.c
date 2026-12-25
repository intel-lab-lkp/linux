// SPDX-License-Identifier: GPL-2.0

#include <kunit/test.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "etnaviv_perfmon.h"

static void etnaviv_perfmon_offset_bounds_test(struct kunit *test)
{
	const u32 offset = PAGE_SIZE / sizeof(u32);
	struct page *page;
	struct page *pages[1];
	u32 value = 1;
	void *vaddr;
	int ret;

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page) {
		KUNIT_FAIL(test, "failed to allocate backing page");
		return;
	}

	pages[0] = page;
	vaddr = vmap(pages, ARRAY_SIZE(pages), VM_MAP, PAGE_KERNEL);
	if (!vaddr) {
		__free_page(page);
		KUNIT_FAIL(test, "failed to map backing page");
		return;
	}

	KUNIT_EXPECT_FALSE(test, etnaviv_pm_offset_in_bounds(PAGE_SIZE, offset));
	KUNIT_EXPECT_TRUE(test,
			  etnaviv_pm_offset_in_bounds(PAGE_SIZE, offset - 1));

	ret = copy_to_kernel_nofault((u32 *)vaddr + offset, &value, sizeof(value));
	KUNIT_EXPECT_EQ(test, ret, -EFAULT);

	vunmap(vaddr);
	__free_page(page);
}

static struct kunit_case etnaviv_perfmon_test_cases[] = {
	KUNIT_CASE(etnaviv_perfmon_offset_bounds_test),
	{}
};

static struct kunit_suite etnaviv_perfmon_test_suite = {
	.name = "etnaviv-perfmon-offset",
	.test_cases = etnaviv_perfmon_test_cases,
};

kunit_test_suite(etnaviv_perfmon_test_suite);
