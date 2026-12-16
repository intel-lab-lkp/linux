// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) Qualcomm Technologies, Inc. and/or its subsidiaries
 *
 * KUnit tests for managed memory reallocation.
 */

#include <kunit/device.h>
#include <kunit/test.h>

#include <linux/device.h>
#include <linux/slab.h>
#include <linux/string.h>

static struct device *devres_test_device(struct kunit *test, const char *name)
{
	struct device *dev;

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	return dev;
}

/*
 * Shrinking and growing back within the same allocation must zero the memory
 * that was exposed again if __GFP_ZERO is passed.
 */
static void devm_krealloc_shrink_grow_zero_test(struct kunit *test)
{
	struct device *dev = devres_test_device(test, "devres-test");
	u8 *p, *q;
	int i;

	p = devm_kzalloc(dev, 48, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	memset(p, 0xff, 48);

	q = devm_krealloc(dev, p, 40, GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_PTR_EQ(test, q, p);
	for (i = 0; i < 40; i++)
		KUNIT_EXPECT_EQ(test, p[i], 0xff);

	q = devm_krealloc(dev, p, 48, GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_PTR_EQ(test, q, p);
	for (i = 0; i < 40; i++)
		KUNIT_EXPECT_EQ(test, p[i], 0xff);
	for (i = 40; i < 48; i++)
		KUNIT_EXPECT_EQ(test, p[i], 0);
}

/*
 * Growing beyond the current allocation must move the chunk, preserve its
 * contents, zero the rest if requested and keep the new chunk managed.
 */
static void devm_krealloc_grow_move_test(struct kunit *test)
{
	struct device *dev = devres_test_device(test, "devres-test");
	u8 *p, *q;
	int i;

	p = devm_kzalloc(dev, 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	for (i = 0; i < 16; i++)
		p[i] = i;

	q = devm_krealloc(dev, p, 2048, GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, q);
	KUNIT_EXPECT_PTR_NE(test, q, p);
	for (i = 0; i < 16; i++)
		KUNIT_EXPECT_EQ(test, q[i], i);
	for (i = 16; i < 2048; i++)
		KUNIT_EXPECT_EQ(test, q[i], 0);

	/* The new chunk must have replaced the old one in the devres list. */
	kunit_warning_suppress(test) {
		p = devm_krealloc(dev, q, 32, GFP_KERNEL | __GFP_ZERO);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_ASSERT_PTR_EQ(test, p, q);
	for (i = 0; i < 16; i++)
		KUNIT_EXPECT_EQ(test, p[i], i);

	devm_kfree(dev, p);
}

/* NULL pointer: equivalent of devm_kmalloc(), the result must be managed. */
static void devm_krealloc_null_test(struct kunit *test)
{
	struct device *dev = devres_test_device(test, "devres-test");
	u8 *p, *q;
	int i;

	p = devm_krealloc(dev, NULL, 32, GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, p);
	for (i = 0; i < 32; i++)
		KUNIT_EXPECT_EQ(test, p[i], 0);

	kunit_warning_suppress(test) {
		q = devm_krealloc(dev, p, 16, GFP_KERNEL);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_PTR_EQ(test, q, p);
}

/* Zero size: the chunk is freed and ZERO_SIZE_PTR returned. */
static void devm_krealloc_zero_size_test(struct kunit *test)
{
	struct device *dev = devres_test_device(test, "devres-test");
	void *p, *q;

	p = devm_kmalloc(dev, 32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);

	q = devm_krealloc(dev, p, 0, GFP_KERNEL);
	KUNIT_EXPECT_PTR_EQ(test, q, ZERO_SIZE_PTR);
}

/*
 * A chunk managed by a different device must be rejected and left untouched,
 * even if it could be resized in place.
 */
static void devm_krealloc_wrong_device_test(struct kunit *test)
{
	struct device *dev1 = devres_test_device(test, "devres-test-1");
	struct device *dev2 = devres_test_device(test, "devres-test-2");
	u8 *p, *q;
	int i;

	p = devm_kmalloc(dev1, 48, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	memset(p, 0xff, 48);

	kunit_warning_suppress(test) {
		q = devm_krealloc(dev2, p, 40, GFP_KERNEL | __GFP_ZERO);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_NULL(test, q);

	kunit_warning_suppress(test) {
		q = devm_krealloc(dev2, p, 2048, GFP_KERNEL | __GFP_ZERO);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_NULL(test, q);

	for (i = 0; i < 48; i++)
		KUNIT_EXPECT_EQ(test, p[i], 0xff);

	/* Still managed by the original device. */
	kunit_warning_suppress(test) {
		q = devm_krealloc(dev1, p, 40, GFP_KERNEL);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 0);
	}
	KUNIT_EXPECT_PTR_EQ(test, q, p);
}

/* A chunk not managed by devres at all must be rejected and left untouched. */
static void devm_krealloc_unmanaged_test(struct kunit *test)
{
	struct device *dev = devres_test_device(test, "devres-test");
	u8 *p, *q;
	int i;

	p = kmalloc(48, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	memset(p, 0xff, 48);

	kunit_warning_suppress(test) {
		q = devm_krealloc(dev, p, 40, GFP_KERNEL | __GFP_ZERO);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
	KUNIT_EXPECT_NULL(test, q);

	for (i = 0; i < 48; i++)
		KUNIT_EXPECT_EQ(test, p[i], 0xff);

	kfree(p);
}

static struct kunit_case devm_krealloc_tests[] = {
	KUNIT_CASE(devm_krealloc_shrink_grow_zero_test),
	KUNIT_CASE(devm_krealloc_grow_move_test),
	KUNIT_CASE(devm_krealloc_null_test),
	KUNIT_CASE(devm_krealloc_zero_size_test),
	KUNIT_CASE(devm_krealloc_wrong_device_test),
	KUNIT_CASE(devm_krealloc_unmanaged_test),
	{}
};

static struct kunit_suite devm_krealloc_test_suite = {
	.name = "devm-krealloc",
	.test_cases = devm_krealloc_tests,
};

kunit_test_suite(devm_krealloc_test_suite);

MODULE_DESCRIPTION("Test module for devm_krealloc()");
MODULE_AUTHOR("Bartosz Golaszewski <bartosz.golaszewski@oss.qualcomm.com>");
MODULE_LICENSE("GPL");
