// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for the IOVA allocator that need no device or IOMMU.
 */
#include <errno.h>

#include <linux/sizes.h>

#include <libvfio.h>

#include "../kselftest_harness.h"

#define GIB	(1ULL << 30)

static struct iova_allocator make_allocator(struct iommu_iova_range *range,
					    iova_t start, iova_t last)
{
	*range = (struct iommu_iova_range){
		.start = start,
		.last = last,
	};

	return (struct iova_allocator){
		.ranges = range,
		.nranges = 1,
	};
}

/*
 * A range that cannot hold one 4 GiB aligned block can still hold the three
 * 1 GiB allocations of vfio_pci_driver_test.
 */
TEST(allocations_fit_where_aligned_block_does_not)
{
	struct iommu_iova_range range;
	struct iova_allocator allocator = make_allocator(&range, GIB, 5 * GIB - 1);
	struct iova_allocator copy = allocator;
	iova_t iova;

	ASSERT_EQ(-ENOSPC, __iova_allocator_alloc(&copy, 4 * GIB, NULL));

	/* Allocating from a copy does not move the original. */
	copy = allocator;
	ASSERT_EQ(0, __iova_allocator_alloc(&copy, GIB, &iova));
	ASSERT_EQ(GIB, iova);
	ASSERT_EQ(0, __iova_allocator_alloc(&copy, GIB, &iova));
	ASSERT_EQ(2 * GIB, iova);
	ASSERT_EQ(0, __iova_allocator_alloc(&copy, GIB, &iova));
	ASSERT_EQ(3 * GIB, iova);
	ASSERT_EQ(0, allocator.range_idx);
	ASSERT_EQ(0, allocator.range_offset);

	/* The same sequence on the original gets the same addresses. */
	ASSERT_EQ(GIB, iova_allocator_alloc(&allocator, GIB));
	ASSERT_EQ(2 * GIB, iova_allocator_alloc(&allocator, GIB));
	ASSERT_EQ(3 * GIB, iova_allocator_alloc(&allocator, GIB));
}

TEST(out_of_space_is_not_invalid_argument)
{
	struct iommu_iova_range range;
	struct iova_allocator allocator = make_allocator(&range, GIB, 2 * GIB - 1);
	struct iova_allocator copy = allocator;

	/* Invalid sizes are rejected without looking at the ranges. */
	ASSERT_EQ(-EINVAL, __iova_allocator_alloc(&allocator, 0, NULL));
	ASSERT_EQ(-EINVAL, __iova_allocator_alloc(&allocator, SIZE_MAX, NULL));
	ASSERT_EQ(0, allocator.range_idx);

	/*
	 * A request that does not fit gives up the range, which is why callers
	 * that only want to know whether something fits ask a copy.
	 */
	ASSERT_EQ(-ENOSPC, __iova_allocator_alloc(&copy, 2 * GIB, NULL));
	ASSERT_EQ(-ENOSPC, __iova_allocator_alloc(&copy, SZ_4K, NULL));
	ASSERT_EQ(0, __iova_allocator_alloc(&allocator, GIB, NULL));
}

TEST_HARNESS_MAIN
