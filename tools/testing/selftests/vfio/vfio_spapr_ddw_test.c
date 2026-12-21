// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for the dynamic DMA window (DDW) interface of the sPAPR TCE v2 IOMMU:
 * window discovery, creation and removal. The tests do not depend on each
 * other: every test that needs a dynamic window creates one and removes it
 * again before returning. The platform's default window is never removed.
 *
 * The tests need a PCI device in an IOMMU group of a PowerPC host that
 * provides the sPAPR TCE v2 IOMMU. They are skipped everywhere else, and the
 * tests that need DDW are skipped if the platform does not support it. The
 * iova_bounds test needs neither a device nor PowerPC.
 */
#include <errno.h>
#include <string.h>

#include <libvfio.h>

#include "../kselftest_harness.h"

static const char *device_bdf;

FIXTURE(vfio_spapr_ddw_test) {
	struct iommu *iommu;
	struct vfio_pci_device *device;
	struct iommu_spapr *spapr;
};

FIXTURE_VARIANT(vfio_spapr_ddw_test) {
	const char *iommu_mode;
};

FIXTURE_VARIANT_ADD(vfio_spapr_ddw_test, vfio_spapr_tce_v2_iommu) {
	.iommu_mode = MODE_VFIO_SPAPR_TCE_V2_IOMMU,
};

FIXTURE_SETUP(vfio_spapr_ddw_test)
{
	if (!device_bdf)
		SKIP(return, "No BDF provided\n");

	self->iommu = iommu_init(variant->iommu_mode);
	self->device = vfio_pci_device_init(device_bdf, self->iommu);
	self->spapr = &self->iommu->spapr;
}

FIXTURE_TEARDOWN(vfio_spapr_ddw_test)
{
	/*
	 * Tests remove their windows themselves. Remove one that a failed test
	 * left behind so that it does not outlive the test, then check that the
	 * library state went back to the default window.
	 */
	if (self->spapr && self->spapr->ddw.valid)
		EXPECT_EQ(0, iommu_spapr_ddw_remove(self->iommu));

	if (self->spapr) {
		EXPECT_FALSE(self->spapr->ddw.valid);
		EXPECT_EQ(self->spapr->active, &self->spapr->default_window);
	}

	vfio_pci_device_cleanup(self->device);
	iommu_cleanup(self->iommu);
}

/*
 * Skip the calling test if the platform does not support dynamic windows, or
 * has no window left besides the default one, which is never removed to make
 * room for another one.
 */
static const char *ddw_unavailable(const struct iommu_spapr *spapr)
{
	if (!spapr->ddw_supported)
		return "Dynamic DMA windows not supported";

	if (spapr->max_windows <= 1)
		return "No additional dynamic DMA window available";

	return NULL;
}

#define SKIP_IF_NO_DDW(_self)						\
	do {								\
		const char *_why = ddw_unavailable((_self)->spapr);	\
									\
		if (_why)						\
			SKIP(return, "%s\n", _why);			\
	} while (0)

/* Pick a page shift for a new window, preferring the smallest supported. */
static u32 ddw_page_shift(const struct iommu_spapr *spapr)
{
	if (!spapr->pgsizes)
		return SPAPR_DEFAULT_WINDOW_PAGE_SHIFT;

	return __builtin_ctzll(spapr->pgsizes);
}

/* Start with a small window: platforms may limit the amount of TCE memory. */
static u64 ddw_size(u32 page_shift)
{
	if (page_shift >= 64)
		return 0;

	return 1ULL << min_t(u32, max_t(u32, page_shift + 8, 28), 62);
}

TEST_F(vfio_spapr_ddw_test, default_window)
{
	struct iommu_spapr_window window;
	struct iommu_iova_range *ranges;
	u32 nranges;

	/* The default window is discovered during setup. */
	ASSERT_TRUE(self->spapr->initialized);
	ASSERT_TRUE(self->spapr->default_window.valid);
	ASSERT_FALSE(self->spapr->default_window.owned);
	ASSERT_GT(self->spapr->default_window.size, 0);
	ASSERT_EQ(self->spapr->active, &self->spapr->default_window);

	/* Querying it again reports the same window. */
	ASSERT_EQ(0, vfio_iommu_spapr_tce_get_default(self->iommu, &window));
	ASSERT_EQ(window.start, self->spapr->default_window.start);
	ASSERT_EQ(window.size, self->spapr->default_window.size);

	if (self->spapr->ddw_supported) {
		ASSERT_NE(0, self->spapr->pgsizes);
		ASSERT_GE((s32)self->spapr->max_windows, 1);
	}

	/* The default window is the only source of IOVAs. */
	ranges = iommu_iova_ranges(self->iommu, &nranges);
	ASSERT_NE(NULL, ranges);
	ASSERT_EQ(1, nranges);
	ASSERT_EQ(ranges[0].start, window.start);
	ASSERT_EQ(ranges[0].last, window.start + window.size - 1);
	free(ranges);

	/* Selftest cleanup never owns, so never removes, the default window. */
	ASSERT_EQ(-ENOENT, iommu_spapr_ddw_remove(self->iommu));
	ASSERT_TRUE(self->spapr->default_window.valid);
	ASSERT_EQ(self->spapr->active, &self->spapr->default_window);
}

TEST_F(vfio_spapr_ddw_test, create_window)
{
	struct iommu_spapr *spapr = self->spapr;
	struct iommu_iova_range *ranges;
	u32 page_shift, nranges;
	u64 size;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	size = ddw_size(page_shift);

	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));

	ASSERT_TRUE(spapr->ddw.valid);
	ASSERT_TRUE(spapr->ddw.owned);
	ASSERT_EQ(spapr->ddw.size, size);
	ASSERT_EQ(spapr->ddw.page_shift, page_shift);
	ASSERT_EQ(spapr->active, &spapr->ddw);
	ASSERT_EQ(0, spapr->ddw.start & ((1ULL << page_shift) - 1));

	/* The default window is untouched and does not overlap. */
	ASSERT_TRUE(spapr->default_window.valid);
	ASSERT_FALSE(spapr->default_window.owned);
	ASSERT_FALSE(iommu_spapr_iova_inside_window(&spapr->default_window,
						    spapr->ddw.start, 1));

	/* IOVA allocation now comes from the new window. */
	ranges = iommu_iova_ranges(self->iommu, &nranges);
	ASSERT_NE(NULL, ranges);
	ASSERT_EQ(1, nranges);
	ASSERT_EQ(ranges[0].start, spapr->ddw.start);
	ASSERT_EQ(ranges[0].last, spapr->ddw.start + size - 1);
	free(ranges);

	/* Only one selftest-owned window at a time; nothing changes on failure. */
	ASSERT_EQ(-EEXIST, iommu_spapr_ddw_create(self->iommu, page_shift, size,
						  spapr->levels ?: 1));
	ASSERT_EQ(spapr->active, &spapr->ddw);

	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
}

TEST_F(vfio_spapr_ddw_test, remove_window)
{
	struct iommu_spapr *spapr = self->spapr;
	u64 start;
	u32 page_shift;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);

	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift,
					    ddw_size(page_shift),
					    spapr->levels ?: 1));
	start = spapr->ddw.start;

	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));

	/* All bookkeeping is gone and the default window is active again. */
	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_FALSE(spapr->ddw.owned);
	ASSERT_EQ(0, spapr->ddw.size);
	ASSERT_EQ(spapr->active, &spapr->default_window);

	/* The kernel agrees: the window is gone, a second removal fails. */
	ASSERT_EQ(-EINVAL, vfio_iommu_spapr_tce_remove_window(self->iommu, start));

	/* And so does the library, which has nothing left to remove. */
	ASSERT_EQ(-ENOENT, iommu_spapr_ddw_remove(self->iommu));
}

TEST_F(vfio_spapr_ddw_test, invalid_page_size)
{
	struct iommu_spapr *spapr = self->spapr;
	struct iommu_spapr_window window = {};
	u32 page_shift;
	u32 bad;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);

	/* Find a power-of-two page size that the platform does not support. */
	for (bad = 12; bad < 40; bad++) {
		if (!(spapr->pgsizes & (1ULL << bad)))
			break;
	}
	ASSERT_LT(bad, 40);

	/* The library rejects it without involving the kernel. */
	ASSERT_EQ(-EINVAL, iommu_spapr_ddw_create(self->iommu, bad,
						  ddw_size(bad),
						  spapr->levels ?: 1));
	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_EQ(spapr->active, &spapr->default_window);

	/* The kernel rejects it as well and creates nothing. */
	ASSERT_EQ(-EINVAL, vfio_iommu_spapr_tce_create_window(self->iommu, bad,
							      ddw_size(page_shift),
							      spapr->levels ?: 1,
							      &window));
	ASSERT_FALSE(window.valid);

	/* A page size that is not a valid shift at all. */
	ASSERT_EQ(-EINVAL, iommu_spapr_ddw_create(self->iommu, 64,
						  ddw_size(page_shift),
						  spapr->levels ?: 1));
	ASSERT_EQ(-EINVAL, iommu_spapr_ddw_create(self->iommu, 0,
						  ddw_size(page_shift),
						  spapr->levels ?: 1));

	/* No window was installed and a valid request still works. */
	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift,
					    ddw_size(page_shift),
					    spapr->levels ?: 1));
	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
}

TEST_F(vfio_spapr_ddw_test, invalid_window_size)
{
	struct iommu_spapr *spapr = self->spapr;
	struct iommu_spapr_window window = {};
	u32 page_shift;
	u64 size;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	size = ddw_size(page_shift);

	/* Empty, smaller than a page and not a power of two. */
	ASSERT_EQ(-EINVAL, iommu_spapr_ddw_create(self->iommu, page_shift, 0,
						  spapr->levels ?: 1));
	ASSERT_EQ(-EINVAL, iommu_spapr_ddw_create(self->iommu, page_shift,
						  1ULL << (page_shift - 1),
						  spapr->levels ?: 1));
	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_EQ(spapr->active, &spapr->default_window);

	/* Both supported platforms require a power-of-two window size. */
	ASSERT_EQ(-EINVAL, vfio_iommu_spapr_tce_create_window(self->iommu, page_shift,
							      size + (1ULL << page_shift),
							      spapr->levels ?: 1,
							      &window));
	ASSERT_FALSE(window.valid);

	/*
	 * An unsupported number of TCE table levels. Depending on the platform
	 * the kernel may account the table size before rejecting it, so only
	 * require that the request fails.
	 */
	ASSERT_NE(0, vfio_iommu_spapr_tce_create_window(self->iommu, page_shift,
							size, 1000, &window));
	ASSERT_FALSE(window.valid);

	/* Everything failed cleanly, so a valid request works. */
	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));
	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
}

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

TEST_F(vfio_spapr_ddw_test, repeated_create_remove)
{
	struct iommu_spapr *spapr = self->spapr;
	u32 page_shift;
	u64 size;
	int i;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	size = ddw_size(page_shift);

	for (i = 0; i < 16; i++) {
		ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift,
						    size, spapr->levels ?: 1));
		ASSERT_TRUE(spapr->ddw.owned);
		ASSERT_EQ(spapr->active, &spapr->ddw);

		ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
		ASSERT_FALSE(spapr->ddw.valid);
		ASSERT_EQ(spapr->active, &spapr->default_window);
	}
}

static bool is_bdf_str(const char *str)
{
	unsigned int s, b, d, f;
	int length, count;

	count = sscanf(str, "%4x:%2x:%2x.%2x%n", &s, &b, &d, &f, &length);
	return count == 4 && length == (int)strlen(str);
}

int main(int argc, char *argv[])
{
	if (getenv("VFIO_SELFTESTS_BDF") || (argc > 1 && is_bdf_str(argv[argc - 1])))
		device_bdf = vfio_selftests_get_bdf(&argc, argv);

	return test_harness_run(argc, argv);
}
