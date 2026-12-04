// SPDX-License-Identifier: GPL-2.0+
/*
 * Test cases for API provided by resource.c and ioport.h
 */

#include <kunit/test.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/memblock.h>
#include <linux/pfn.h>

#include "resource_internal.h"

#define R0_START	0x0000
#define R0_END		0xffff
#define R1_START	0x1234
#define R1_END		0x2345
#define R2_START	0x4567
#define R2_END		0x5678
#define R3_START	0x6789
#define R3_END		0x789a
#define R4_START	0x2000
#define R4_END		0x7000

static struct resource r0 = { .start = R0_START, .end = R0_END };
static struct resource r1 = { .start = R1_START, .end = R1_END };
static struct resource r2 = { .start = R2_START, .end = R2_END };
static struct resource r3 = { .start = R3_START, .end = R3_END };
static struct resource r4 = { .start = R4_START, .end = R4_END };

struct result {
	struct resource *r1;
	struct resource *r2;
	struct resource r;
	bool ret;
};

static struct result results_for_union[] = {
	{
		.r1 = &r1, .r2 = &r0, .r.start = R0_START, .r.end = R0_END, .ret = true,
	}, {
		.r1 = &r2, .r2 = &r0, .r.start = R0_START, .r.end = R0_END, .ret = true,
	}, {
		.r1 = &r3, .r2 = &r0, .r.start = R0_START, .r.end = R0_END, .ret = true,
	}, {
		.r1 = &r4, .r2 = &r0, .r.start = R0_START, .r.end = R0_END, .ret = true,
	}, {
		.r1 = &r2, .r2 = &r1, .ret = false,
	}, {
		.r1 = &r3, .r2 = &r1, .ret = false,
	}, {
		.r1 = &r4, .r2 = &r1, .r.start = R1_START, .r.end = R4_END, .ret = true,
	}, {
		.r1 = &r2, .r2 = &r3, .ret = false,
	}, {
		.r1 = &r2, .r2 = &r4, .r.start = R4_START, .r.end = R4_END, .ret = true,
	}, {
		.r1 = &r3, .r2 = &r4, .r.start = R4_START, .r.end = R3_END, .ret = true,
	},
};

static struct result results_for_intersection[] = {
	{
		.r1 = &r1, .r2 = &r0, .r.start = R1_START, .r.end = R1_END, .ret = true,
	}, {
		.r1 = &r2, .r2 = &r0, .r.start = R2_START, .r.end = R2_END, .ret = true,
	}, {
		.r1 = &r3, .r2 = &r0, .r.start = R3_START, .r.end = R3_END, .ret = true,
	}, {
		.r1 = &r4, .r2 = &r0, .r.start = R4_START, .r.end = R4_END, .ret = true,
	}, {
		.r1 = &r2, .r2 = &r1, .ret = false,
	}, {
		.r1 = &r3, .r2 = &r1, .ret = false,
	}, {
		.r1 = &r4, .r2 = &r1, .r.start = R4_START, .r.end = R1_END, .ret = true,
	}, {
		.r1 = &r2, .r2 = &r3, .ret = false,
	}, {
		.r1 = &r2, .r2 = &r4, .r.start = R2_START, .r.end = R2_END, .ret = true,
	}, {
		.r1 = &r3, .r2 = &r4, .r.start = R3_START, .r.end = R4_END, .ret = true,
	},
};

static void resource_do_test(struct kunit *test, bool ret, struct resource *r,
			     bool exp_ret, struct resource *exp_r,
			     struct resource *r1, struct resource *r2)
{
	KUNIT_EXPECT_EQ_MSG(test, ret, exp_ret, "Resources %pR %pR", r1, r2);
	KUNIT_EXPECT_EQ_MSG(test, r->start, exp_r->start, "Start elements are not equal");
	KUNIT_EXPECT_EQ_MSG(test, r->end, exp_r->end, "End elements are not equal");
}

static void resource_do_union_test(struct kunit *test, struct result *r)
{
	struct resource result;
	bool ret;

	memset(&result, 0, sizeof(result));
	ret = resource_union(r->r1, r->r2, &result);
	resource_do_test(test, ret, &result, r->ret, &r->r, r->r1, r->r2);

	memset(&result, 0, sizeof(result));
	ret = resource_union(r->r2, r->r1, &result);
	resource_do_test(test, ret, &result, r->ret, &r->r, r->r2, r->r1);
}

static void resource_test_union(struct kunit *test)
{
	struct result *r = results_for_union;
	unsigned int i = 0;

	do {
		resource_do_union_test(test, &r[i]);
	} while (++i < ARRAY_SIZE(results_for_union));
}

static void resource_do_intersection_test(struct kunit *test, struct result *r)
{
	struct resource result;
	bool ret;

	memset(&result, 0, sizeof(result));
	ret = resource_intersection(r->r1, r->r2, &result);
	resource_do_test(test, ret, &result, r->ret, &r->r, r->r1, r->r2);

	memset(&result, 0, sizeof(result));
	ret = resource_intersection(r->r2, r->r1, &result);
	resource_do_test(test, ret, &result, r->ret, &r->r, r->r2, r->r1);
}

static void resource_test_intersection(struct kunit *test)
{
	struct result *r = results_for_intersection;
	unsigned int i = 0;

	do {
		resource_do_intersection_test(test, &r[i]);
	} while (++i < ARRAY_SIZE(results_for_intersection));
}

/*
 * The test resource tree for region_intersects() test:
 *
 * BASE-BASE+1M-1 : Test System RAM 0
 *		  # hole 0 (BASE+1M-BASE+2M)
 * BASE+2M-BASE+3M-1 : Test CXL Window 0
 * BASE+3M-BASE+4M-1 : Test System RAM 1
 * BASE+4M-BASE+7M-1 : Test CXL Window 1
 *   BASE+4M-BASE+5M-1 : Test System RAM 2
 *     BASE+4M+128K-BASE+4M+256K-1: Test Code
 *   BASE+5M-BASE+6M-1 : Test System RAM 3
 */
#define RES_TEST_RAM0_OFFSET	0
#define RES_TEST_RAM0_SIZE	SZ_1M
#define RES_TEST_HOLE0_OFFSET	(RES_TEST_RAM0_OFFSET + RES_TEST_RAM0_SIZE)
#define RES_TEST_HOLE0_SIZE	SZ_1M
#define RES_TEST_WIN0_OFFSET	(RES_TEST_HOLE0_OFFSET + RES_TEST_HOLE0_SIZE)
#define RES_TEST_WIN0_SIZE	SZ_1M
#define RES_TEST_RAM1_OFFSET	(RES_TEST_WIN0_OFFSET + RES_TEST_WIN0_SIZE)
#define RES_TEST_RAM1_SIZE	SZ_1M
#define RES_TEST_WIN1_OFFSET	(RES_TEST_RAM1_OFFSET + RES_TEST_RAM1_SIZE)
#define RES_TEST_WIN1_SIZE	(SZ_1M * 3)
#define RES_TEST_RAM2_OFFSET	RES_TEST_WIN1_OFFSET
#define RES_TEST_RAM2_SIZE	SZ_1M
#define RES_TEST_CODE_OFFSET	(RES_TEST_RAM2_OFFSET + SZ_128K)
#define RES_TEST_CODE_SIZE	SZ_128K
#define RES_TEST_RAM3_OFFSET	(RES_TEST_RAM2_OFFSET + RES_TEST_RAM2_SIZE)
#define RES_TEST_RAM3_SIZE	SZ_1M
#define RES_TEST_TOTAL_SIZE	((RES_TEST_WIN1_OFFSET + RES_TEST_WIN1_SIZE))

KUNIT_DEFINE_ACTION_WRAPPER(kfree_wrapper, kfree, const void *);

static void remove_free_resource(void *ctx)
{
	struct resource *res = (struct resource *)ctx;

	remove_resource(res);
	kfree(res);
}

static void resource_test_add_action_or_abort(
	struct kunit *test, void (*action)(void *), void *ctx)
{
	KUNIT_ASSERT_EQ_MSG(test, 0,
			    kunit_add_action_or_reset(test, action, ctx),
			    "Fail to add action");
}

static void resource_test_request_region(struct kunit *test, struct resource *parent,
					 resource_size_t start, resource_size_t size,
					 const char *name, unsigned long flags)
{
	struct resource *res;

	res = __request_region(parent, start, size, name, flags);
	KUNIT_ASSERT_NOT_NULL(test, res);
	resource_test_add_action_or_abort(test, remove_free_resource, res);
}

static void resource_test_insert_resource(struct kunit *test, struct resource *parent,
					  resource_size_t start, resource_size_t size,
					  const char *name, unsigned long flags)
{
	struct resource *res;

	res = kzalloc_obj(*res);
	KUNIT_ASSERT_NOT_NULL(test, res);

	res->name = name;
	res->start = start;
	res->end = start + size - 1;
	res->flags = flags;
	if (insert_resource(parent, res)) {
		resource_test_add_action_or_abort(test, kfree_wrapper, res);
		KUNIT_FAIL_AND_ABORT(test, "Fail to insert resource %pR\n", res);
	}

	resource_test_add_action_or_abort(test, remove_free_resource, res);
}

static void resource_test_region_intersects(struct kunit *test)
{
	unsigned long flags =  IORESOURCE_SYSTEM_RAM | IORESOURCE_BUSY;
	struct resource *parent;
	resource_size_t start;

	if (!IS_ENABLED(CONFIG_GET_FREE_REGION))
		kunit_skip(test, "CONFIG_GET_FREE_REGION is disabled");

	/* Find an iomem_resource hole to hold test resources */
	parent = alloc_free_mem_region(&iomem_resource, RES_TEST_TOTAL_SIZE, SZ_1M,
				       "test resources");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	start = parent->start;
	resource_test_add_action_or_abort(test, remove_free_resource, parent);

	resource_test_request_region(test, parent, start + RES_TEST_RAM0_OFFSET,
				     RES_TEST_RAM0_SIZE, "Test System RAM 0", flags);
	resource_test_insert_resource(test, parent, start + RES_TEST_WIN0_OFFSET,
				      RES_TEST_WIN0_SIZE, "Test CXL Window 0",
				      IORESOURCE_MEM);
	resource_test_request_region(test, parent, start + RES_TEST_RAM1_OFFSET,
				     RES_TEST_RAM1_SIZE, "Test System RAM 1", flags);
	resource_test_insert_resource(test, parent, start + RES_TEST_WIN1_OFFSET,
				      RES_TEST_WIN1_SIZE, "Test CXL Window 1",
				      IORESOURCE_MEM);
	resource_test_request_region(test, parent, start + RES_TEST_RAM2_OFFSET,
				     RES_TEST_RAM2_SIZE, "Test System RAM 2", flags);
	resource_test_insert_resource(test, parent, start + RES_TEST_CODE_OFFSET,
				      RES_TEST_CODE_SIZE, "Test Code", flags);
	resource_test_request_region(test, parent, start + RES_TEST_RAM3_OFFSET,
				     RES_TEST_RAM3_SIZE, "Test System RAM 3", flags);
	kunit_release_action(test, remove_free_resource, parent);

	KUNIT_EXPECT_EQ(test, REGION_INTERSECTS,
			region_intersects(start + RES_TEST_RAM0_OFFSET, PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_INTERSECTS,
			region_intersects(start + RES_TEST_RAM0_OFFSET +
					  RES_TEST_RAM0_SIZE - PAGE_SIZE, 2 * PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_DISJOINT,
			region_intersects(start + RES_TEST_HOLE0_OFFSET, PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_DISJOINT,
			region_intersects(start + RES_TEST_HOLE0_OFFSET +
					  RES_TEST_HOLE0_SIZE - PAGE_SIZE, 2 * PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_MIXED,
			region_intersects(start + RES_TEST_WIN0_OFFSET +
					  RES_TEST_WIN0_SIZE - PAGE_SIZE, 2 * PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_INTERSECTS,
			region_intersects(start + RES_TEST_RAM1_OFFSET +
					  RES_TEST_RAM1_SIZE - PAGE_SIZE, 2 * PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_INTERSECTS,
			region_intersects(start + RES_TEST_RAM2_OFFSET +
					  RES_TEST_RAM2_SIZE - PAGE_SIZE, 2 * PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_INTERSECTS,
			region_intersects(start + RES_TEST_CODE_OFFSET, PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_INTERSECTS,
			region_intersects(start + RES_TEST_RAM2_OFFSET,
					  RES_TEST_RAM2_SIZE + PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
	KUNIT_EXPECT_EQ(test, REGION_MIXED,
			region_intersects(start + RES_TEST_RAM3_OFFSET,
					  RES_TEST_RAM3_SIZE + PAGE_SIZE,
					  IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE));
}

static struct kunit_case resource_test_cases[] = {
	KUNIT_CASE(resource_test_union),
	KUNIT_CASE(resource_test_intersection),
	KUNIT_CASE(resource_test_region_intersects),
	{}
};

static struct kunit_suite resource_test_suite = {
	.name = "resource",
	.test_cases = resource_test_cases,
};
kunit_test_suite(resource_test_suite);

#if IS_BUILTIN(CONFIG_RESOURCE_KUNIT_TEST)
/*
 * The functions below are __init, so these cases run in an init-section suite
 * and only when the test is built in.  Each case builds the same tree twice,
 * once the way the architectures used to and once with the hint, and checks
 * that the two match.
 */
struct hint_range {
	resource_size_t start, end;
};

/* Frees every child below @root; they are all kmalloc'ed. */
static void __init hint_free_tree(struct resource *root)
{
	struct resource *p = root->child, *next;

	root->child = NULL;
	for (; p; p = next) {
		next = p->sibling;
		hint_free_tree(p);
		kfree(p);
	}
}

struct hint_roots {
	struct resource *res;
	unsigned int nr;
};

/* Runs when the case ends, also after a failed assertion. */
static void __init hint_cleanup(void *data)
{
	struct hint_roots *roots = data;
	unsigned int k;

	for (k = 0; k < roots->nr; k++)
		hint_free_tree(&roots->res[k]);
}

static struct resource * __init hint_alloc_roots(struct kunit *test,
						 const struct hint_range *mem,
						 unsigned int nr)
{
	struct hint_roots *roots;
	unsigned int k;

	roots = kunit_kzalloc(test, sizeof(*roots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, roots);
	roots->res = kunit_kcalloc(test, nr, sizeof(*roots->res), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, roots->res);
	roots->nr = nr;
	for (k = 0; k < nr; k++) {
		resource_size_t size = mem[k].end - mem[k].start + 1;

		roots->res[k] = DEFINE_RES_MEM_NAMED(mem[k].start, size, "mem");
	}
	resource_test_add_action_or_abort(test, hint_cleanup, roots);
	return roots->res;
}

/* Request a kmalloc'ed [start, end] named "pre" under @a and under @b. */
static void __init hint_add_pre(struct kunit *test, struct resource *a,
				struct resource *b, resource_size_t start,
				resource_size_t end)
{
	struct resource *root[] = { a, b }, *r;
	int i, ret;

	for (i = 0; i < 2; i++) {
		r = kzalloc_obj(*r);
		KUNIT_ASSERT_NOT_NULL(test, r);
		*r = DEFINE_RES_MEM_NAMED(start, end - start + 1, "pre");
		ret = request_resource(root[i], r);
		if (ret)
			kfree(r);
		KUNIT_ASSERT_EQ(test, 0, ret);
	}
}

static void __init hint_expect_same(struct kunit *test, struct resource *a,
				    struct resource *b)
{
	struct resource *pa, *pb;

	for (pa = a->child, pb = b->child; pa && pb;
	     pa = pa->sibling, pb = pb->sibling) {
		KUNIT_EXPECT_EQ(test, pa->start, pb->start);
		KUNIT_EXPECT_EQ(test, pa->end, pb->end);
		KUNIT_EXPECT_STREQ(test, pa->name, pb->name);
		KUNIT_EXPECT_PTR_EQ(test, pb->parent, b);
		hint_expect_same(test, pa, pb);
	}
	KUNIT_EXPECT_NULL(test, pa);
	KUNIT_EXPECT_NULL(test, pb);
}

struct hint_case {
	const char *desc;
	struct hint_range pre[2];
	unsigned int npre;
	struct hint_range r[5];
	unsigned int n;
	bool tail;
};

static const struct hint_case hint_cases[] = {
	{ "ascending", {}, 0,
	  { { 0x0000, 0x0fff }, { 0x2000, 0x2fff }, { 0x3000, 0x3fff },
	    { 0x8000, 0x80ff }, { 0x9000, 0xffff } }, 5, true },
	{ "pre-existing children", { { 0x1800, 0x27ff }, { 0x6000, 0x6fff } }, 2,
	  { { 0x1000, 0x1fff }, { 0x2000, 0x3fff }, { 0x5000, 0x7fff },
	    { 0x6100, 0x61ff }, { 0x8000, 0x8fff } }, 5, false },
	{ "overlapping the hint", {}, 0,
	  { { 0x1000, 0x1fff }, { 0x1000, 0x1fff }, { 0x1000, 0x2fff },
	    { 0x2000, 0x3fff }, { 0x4000, 0x4fff } }, 5, false },
	{ "unsorted", {}, 0,
	  { { 0x9000, 0x9fff }, { 0x5000, 0x5fff }, { 0x7000, 0x7fff },
	    { 0x1000, 0x1fff }, { 0x0000, 0x0fff } }, 5, false },
};

static void hint_case_desc(const struct hint_case *c, char *desc)
{
	strscpy(desc, c->desc, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(hint, hint_cases, hint_case_desc);

static void __init resource_test_hint(struct kunit *test)
{
	static const struct hint_range root = { 0, SZ_64K - 1 };
	const struct hint_case *c = test->param_value;
	struct resource *a, *b, *hint = NULL;
	unsigned int i;

	a = hint_alloc_roots(test, &root, 1);
	b = hint_alloc_roots(test, &root, 1);
	for (i = 0; i < c->npre; i++)
		hint_add_pre(test, a, b, c->pre[i].start, c->pre[i].end);

	for (i = 0; i < c->n; i++) {
		reserve_region_with_split(a, c->r[i].start, c->r[i].end, "r");
		/* @b is not in the resource tree, so resource_lock is not needed. */
		__reserve_region_with_split(b, c->r[i].start, c->r[i].end, "r",
					    &hint);

		/* The hint is a child of @b starting no higher than r[i].end. */
		KUNIT_ASSERT_NOT_NULL(test, hint);
		KUNIT_EXPECT_PTR_EQ(test, hint->parent, b);
		KUNIT_EXPECT_LE(test, hint->start, c->r[i].end);
		if (c->tail)
			KUNIT_EXPECT_NULL(test, hint->sibling);
	}
	hint_expect_same(test, a, b);
}

static void __init resource_test_hint_absorbed(struct kunit *test)
{
	/* A range that a child covers moves the hint onto that child. */
	static const struct hint_range root = { 0, SZ_64K - 1 };
	struct resource *a, *b, *pre, *hint = NULL;

	a = hint_alloc_roots(test, &root, 1);
	b = hint_alloc_roots(test, &root, 1);
	hint_add_pre(test, a, b, 0x6000, 0x6fff);
	pre = b->child;

	__reserve_region_with_split(b, 0x5000, 0x5fff, "r", &hint);
	KUNIT_ASSERT_NOT_NULL(test, hint);
	KUNIT_EXPECT_PTR_EQ(test, hint->sibling, pre);
	__reserve_region_with_split(b, 0x6100, 0x61ff, "r", &hint);
	KUNIT_EXPECT_PTR_EQ(test, hint, pre);
	__reserve_region_with_split(b, 0x6200, 0x62ff, "r", &hint);
	KUNIT_EXPECT_PTR_EQ(test, hint, pre);
}

static void __init resource_test_memblock_walk(struct kunit *test)
{
	/*
	 * Memory resources out of order: a range spans two of them, no range
	 * reaches one, one overlaps another, one has a child already, and an
	 * inverted and a wrapping one must be skipped.
	 */
	static struct memblock_region regions[] __initdata = {
		{ .base = 1 * PAGE_SIZE, .size = PAGE_SIZE },
		{ .base = 3 * PAGE_SIZE, .size = 2 * PAGE_SIZE },
		{ .base = 7 * PAGE_SIZE + PAGE_SIZE / 2, .size = PAGE_SIZE / 16 },
		{ .base = 10 * PAGE_SIZE, .size = PAGE_SIZE / 16 },
		{ .base = 12 * PAGE_SIZE, .size = 4 * PAGE_SIZE },
	};
	static struct memblock_type type __initdata = {
		.regions = regions,
		.cnt = ARRAY_SIZE(regions),
		.max = ARRAY_SIZE(regions),
		.name = "test",
	};
#define P(n) ((resource_size_t)(n) * PAGE_SIZE)
	static const struct hint_range mem[] __initconst = {
		{ P(14), P(17) - 1 }, { P(9), P(10) - 1 }, { P(4), P(8) - 1 },
		{ P(11), P(14) - 1 }, { P(0), P(4) - 1 }, { P(2), P(6) - 1 },
		{ P(32), P(32) - 1 }, { 0, ~(resource_size_t)0 },
	};
#undef P
	const unsigned int nr = ARRAY_SIZE(mem);
	phys_addr_t r_start, r_end;
	struct resource *a, *b;
	unsigned int k;
	u64 i;

	a = hint_alloc_roots(test, mem, nr);
	b = hint_alloc_roots(test, mem, nr);
	hint_add_pre(test, &a[2], &b[2], 4 * PAGE_SIZE + PAGE_SIZE / 4,
		     4 * PAGE_SIZE + PAGE_SIZE / 2 - 1);

	/* The loop the helper replaces, on the six valid resources. */
	for (k = 0; k < nr - 2; k++) {
		__for_each_mem_range(i, &type, NULL, NUMA_NO_NODE, MEMBLOCK_NONE,
				     &r_start, &r_end, NULL) {
			resource_size_t start, end;

			start = max(PFN_PHYS(PFN_DOWN(r_start)), a[k].start);
			end = min(PFN_PHYS(PFN_UP(r_end)) - 1, a[k].end);
			if (start > a[k].end || end < a[k].start)
				continue;
			reserve_region_with_split(&a[k], start, end, "r");
		}
	}
	__reserve_memblock_resources(&type, b, nr, "r");

	for (k = 0; k < nr; k++)
		hint_expect_same(test, &a[k], &b[k]);
	KUNIT_EXPECT_NOT_NULL(test, b[0].child);
	KUNIT_EXPECT_NULL(test, b[1].child);
	KUNIT_EXPECT_NOT_NULL(test, b[3].child);
}

static struct kunit_case __refdata resource_init_test_cases[] = {
	KUNIT_CASE_PARAM(resource_test_hint, hint_gen_params),
	KUNIT_CASE(resource_test_hint_absorbed),
	KUNIT_CASE(resource_test_memblock_walk),
	{}
};

static struct kunit_suite resource_init_test_suite = {
	.name = "resource_init",
	.test_cases = resource_init_test_cases,
};
kunit_test_init_section_suite(resource_init_test_suite);
#endif /* IS_BUILTIN(CONFIG_RESOURCE_KUNIT_TEST) */

MODULE_DESCRIPTION("I/O Port & Memory Resource manager unit tests");
MODULE_LICENSE("GPL");
