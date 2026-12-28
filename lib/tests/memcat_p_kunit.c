// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for memcat_p() in lib/memcat_p.c
 */
#include <kunit/test.h>
#include <linux/slab.h>
#include <linux/string.h>

struct test_struct {
	int		num;
	unsigned int	magic;
};

#define MAGIC		0xf00ff00f
/* Size of each of the NULL-terminated input arrays */
#define INPUT_MAX	128
/* Expected number of non-NULL elements in the output array */
#define EXPECT		(INPUT_MAX * 2 - 2)

static void memcat_p_test_merge(struct kunit *test)
{
	struct test_struct **in0, **in1, **out, **p;
	int i, r, total = 0;

	in0 = kunit_kcalloc(test, INPUT_MAX, sizeof(*in0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in0);

	in1 = kunit_kcalloc(test, INPUT_MAX, sizeof(*in1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in1);

	for (i = 0, r = 1; i < INPUT_MAX - 1; i++) {
		in0[i] = kunit_kmalloc(test, sizeof(**in0), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, in0[i]);

		in1[i] = kunit_kmalloc(test, sizeof(**in1), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, in1[i]);

		/* lifted from test_sort.c */
		r = (r * 725861) % 6599;
		in0[i]->num = r;
		in1[i]->num = -r;
		in0[i]->magic = MAGIC;
		in1[i]->magic = MAGIC;
	}

	in0[i] = NULL;
	in1[i] = NULL;

	out = memcat_p(in0, in1);
	KUNIT_ASSERT_NOT_NULL(test, out);

	for (i = 0, p = out; *p && (i < INPUT_MAX * 2 - 1); p++, i++) {
		total += (*p)->num;
		KUNIT_EXPECT_EQ_MSG(test, (*p)->magic, MAGIC,
				    "wrong magic at %d", i);
	}

	KUNIT_EXPECT_EQ(test, total, 0);
	KUNIT_EXPECT_EQ(test, i, EXPECT);

	for (i = 0; i < INPUT_MAX - 1; i++) {
		KUNIT_EXPECT_PTR_EQ_MSG(test, out[i], in0[i],
					"wrong element order at %d", i);
		KUNIT_EXPECT_PTR_EQ_MSG(test, out[i + INPUT_MAX - 1], in1[i],
					"wrong element order at %d",
					i + INPUT_MAX - 1);
	}

	kfree(out);
}

static void memcat_p_test_empty(struct kunit *test)
{
	int a = 1, b = 2;
	int *non_empty[] = { &a, &b, NULL };
	int *empty[] = { NULL };
	int **out;

	/* Empty first array */
	out = memcat_p(empty, non_empty);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_PTR_EQ(test, out[0], &a);
	KUNIT_EXPECT_PTR_EQ(test, out[1], &b);
	KUNIT_EXPECT_NULL(test, out[2]);
	kfree(out);

	/* Empty second array */
	out = memcat_p(non_empty, empty);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_PTR_EQ(test, out[0], &a);
	KUNIT_EXPECT_PTR_EQ(test, out[1], &b);
	KUNIT_EXPECT_NULL(test, out[2]);
	kfree(out);

	/* Both arrays empty */
	out = memcat_p(empty, empty);
	KUNIT_ASSERT_NOT_NULL(test, out);
	KUNIT_EXPECT_NULL(test, out[0]);
	kfree(out);
}

static struct kunit_case memcat_p_test_cases[] = {
	KUNIT_CASE(memcat_p_test_merge),
	KUNIT_CASE(memcat_p_test_empty),
	{}
};

static struct kunit_suite memcat_p_test_suite = {
	.name = "memcat_p",
	.test_cases = memcat_p_test_cases,
};

kunit_test_suite(memcat_p_test_suite);

MODULE_DESCRIPTION("KUnit tests for memcat_p() in lib/memcat_p.c");
MODULE_LICENSE("GPL");
