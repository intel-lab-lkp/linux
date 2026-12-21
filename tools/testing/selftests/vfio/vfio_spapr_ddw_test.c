// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for the sPAPR TCE v2 IOMMU. The iova_bounds test needs neither a
 * device nor PowerPC.
 */
#include <libvfio.h>

#include "../kselftest_harness.h"

TEST(iova_bounds)
{
	struct iommu_spapr_window window = {
		.start = 0x1000,
		.size = 0x10000,
		.page_shift = 12,
		.valid = true,
	};
	const u64 last = window.start + window.size - 1;

	/* First and last bytes, and the whole window. */
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, window.start, 1));
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, last, 1));
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, window.start, window.size));

	/* A region smaller than the window ending at the last valid address. */
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, last - 0xfff, 0x1000));

	/* A region below the window, and one that straddles its start. */
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0, 0x1000));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, window.start - 1, 2));

	/* A region beyond the window, and one that straddles its end. */
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, last + 1, 1));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, last, 2));

	/* A region larger than the window. */
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, window.start,
						    window.size + 1));

	/* Empty regions (zero-size) are never inside. */
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, window.start, 0));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0, 0));

	/* Arithmetic wraparound must not make a region look valid. */
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, ~0ULL, 2));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, ~0ULL - 0xfff, 0x2000));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0x2000, ~0ULL));

	/* Boundary at maximum representable IOVA. */
	window.start = ~0ULL - 0xfff;
	window.size = 0x1000;
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, window.start, window.size));
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, ~0ULL, 1));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, window.start, 0x1001));

	/* A window that wraps the address space is invalid, not everything. */
	window.start = ~0ULL - 0xfff;
	window.size = 0x2000;
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, window.start, 1));

	/* An invalid or empty window contains nothing. */
	window.start = 0;
	window.size = 0x10000;
	window.valid = false;
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0, 1));
	window.valid = true;
	window.size = 0;
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0, 1));

	/* Range boundary validation on larger window regions. */
	window.start = 0x10000;
	window.size = 0x100000;
	window.page_shift = 16;
	window.valid = true;
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, 0x10000, 0x10000));
	ASSERT_TRUE(iommu_spapr_iova_inside_window(&window, 0x100000, 0x10000));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0, 0x10000));
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&window, 0x110000, 0x10000));
}

TEST_HARNESS_MAIN
