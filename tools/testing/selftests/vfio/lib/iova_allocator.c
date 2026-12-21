// SPDX-License-Identifier: GPL-2.0-only
#include <dirent.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <linux/iommufd.h>
#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/mman.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <linux/vfio.h>

#include <libvfio.h>

struct iova_allocator *iova_allocator_init(struct iommu *iommu)
{
	struct iova_allocator *allocator;
	struct iommu_iova_range *ranges;
	u32 nranges;

	ranges = iommu_iova_ranges(iommu, &nranges);
	VFIO_ASSERT_NOT_NULL(ranges);

	allocator = malloc_assert(sizeof(*allocator));

	*allocator = (struct iova_allocator){
		.ranges = ranges,
		.nranges = nranges,
		.range_idx = 0,
		.range_offset = 0,
	};

	return allocator;
}

void iova_allocator_cleanup(struct iova_allocator *allocator)
{
	free(allocator->ranges);
	free(allocator);
}

int __iova_allocator_alloc(struct iova_allocator *allocator, size_t size, iova_t *out_iova)
{
	if (!size || size > rounddown_pow_of_two(SIZE_MAX))
		return -EINVAL;

	size = roundup_pow_of_two(size);

	for (;;) {
		struct iommu_iova_range *range;
		iova_t iova, last;

		if (allocator->range_idx >= allocator->nranges)
			return -ENOSPC;

		range = &allocator->ranges[allocator->range_idx];
		iova = range->start + allocator->range_offset;

		/* Check for sufficient space at the current offset */
		if (check_add_overflow(iova, size - 1, &last) ||
		    last > range->last)
			goto next_range;

		/* Align iova to size */
		iova = last & ~(size - 1);

		/* Check for sufficient space at the aligned iova */
		if (check_add_overflow(iova, size - 1, &last) ||
		    last > range->last)
			goto next_range;

		if (last == range->last) {
			allocator->range_idx++;
			allocator->range_offset = 0;
		} else {
			allocator->range_offset = last - range->start + 1;
		}

		if (out_iova)
			*out_iova = iova;

		return 0;

next_range:
		allocator->range_idx++;
		allocator->range_offset = 0;
	}
}

iova_t iova_allocator_alloc(struct iova_allocator *allocator, size_t size)
{
	iova_t iova;
	int ret;

	ret = __iova_allocator_alloc(allocator, size, &iova);
	VFIO_ASSERT_NE(ret, -EINVAL, "Invalid size arg (%zu)\n", size);
	VFIO_ASSERT_EQ(ret, 0, "IOVA allocator out of space\n");

	return iova;
}
