// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for the sPAPR TCE v2 IOMMU: discovery, creation and removal of dynamic
 * DMA windows (DDW), mapping into them with raw ioctls and with the library's
 * helpers, and the error paths of those helpers. The tests do not depend on
 * each other: every test that needs a dynamic window creates one and removes
 * it again before returning. The platform's default window is never removed.
 *
 * The tests need a PCI device in an IOMMU group of a PowerPC host that
 * provides the sPAPR TCE v2 IOMMU. They are skipped everywhere else, and the
 * tests that need DDW are skipped if the platform does not support it. The
 * iova_bounds test needs neither a device nor PowerPC.
 */
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <linux/mman.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/vfio.h>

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

/*
 * Map and unmap with the raw VFIO ioctls. These tests are about the kernel's
 * window handling, so they use the ioctls instead of the library's mapping
 * helpers.
 *
 * The sPAPR TCE driver returns the result of its parameter checks as is, which
 * can be 1 for a rejected IOVA or vaddr, with errno left alone.
 */
static int raw_ioctl(struct iommu *iommu, unsigned long cmd, void *args)
{
	int ret = ioctl(iommu->container_fd, cmd, args);

	if (ret < 0)
		return -errno;

	return ret ? -EINVAL : 0;
}

static int raw_map(struct iommu *iommu, void *vaddr, u64 iova, u64 size)
{
	struct vfio_iommu_type1_dma_map args = {
		.argsz = sizeof(args),
		.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE,
		.vaddr = (u64)vaddr,
		.iova = iova,
		.size = size,
	};

	return raw_ioctl(iommu, VFIO_IOMMU_MAP_DMA, &args);
}

static int raw_unmap(struct iommu *iommu, u64 iova, u64 size)
{
	struct vfio_iommu_type1_dma_unmap args = {
		.argsz = sizeof(args),
		.iova = iova,
		.size = size,
	};

	return raw_ioctl(iommu, VFIO_IOMMU_UNMAP_DMA, &args);
}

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

/*
 * The kernel only maps memory that is backed by pages at least as large as the
 * TCE page size. Anonymous memory is backed by base pages, so it can only be
 * mapped into windows with a TCE page size up to the base page size.
 */
static bool ddw_anon_mappable(u32 page_shift)
{
	return (1UL << page_shift) <= (unsigned long)getpagesize();
}

/* The mapping size: aligned to the TCE and the base page size. */
static u64 ddw_map_size(u32 page_shift)
{
	return max_t(u64, max_t(u64, SZ_64K, getpagesize()), 1ULL << page_shift);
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

TEST_F(vfio_spapr_ddw_test, iova_bounds_ioctl)
{
	struct iommu_spapr *spapr = self->spapr;
	u32 page_shift;
	u64 size, map_size, iova;
	void *vaddr;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	if (!ddw_anon_mappable(page_shift))
		SKIP(return, "No base pages for TCE page size 2^%u\n", page_shift);
	size = ddw_size(page_shift);
	map_size = ddw_map_size(page_shift);

	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));

	vaddr = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
		     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	ASSERT_NE(MAP_FAILED, vaddr);
	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, map_size));

	/*
	 * Outside of the new window. The container picks the window from the
	 * start IOVA of a request, so such a request is only refused if its
	 * start is not inside the default window either. Leave out an address
	 * that the platform put there, and one whose calculation would wrap
	 * around.
	 */
	if (spapr->ddw.start >= map_size) {
		iova = spapr->ddw.start - map_size;
		if (!iommu_spapr_iova_inside_window(&spapr->default_window,
						    iova, 1))
			ASSERT_EQ(-ENXIO, raw_map(self->iommu, vaddr, iova, map_size));
	}

	if (!check_add_overflow(spapr->ddw.start, size, &iova) &&
	    !iommu_spapr_iova_inside_window(&spapr->default_window, iova, 1))
		ASSERT_EQ(-ENXIO, raw_map(self->iommu, vaddr, iova, map_size));

	/* At the window start and ending at its last valid address. */
	iova = spapr->ddw.start;
	ASSERT_EQ(0, raw_map(self->iommu, vaddr, iova, map_size));
	ASSERT_EQ(0, raw_unmap(self->iommu, iova, map_size));

	iova = spapr->ddw.start + size - map_size;
	ASSERT_EQ(0, raw_map(self->iommu, vaddr, iova, map_size));
	ASSERT_EQ(0, raw_unmap(self->iommu, iova, map_size));

	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, map_size));
	ASSERT_EQ(0, munmap(vaddr, map_size));
	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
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

TEST_F(vfio_spapr_ddw_test, map_in_window)
{
	struct iommu_spapr *spapr = self->spapr;
	u32 page_shift;
	u64 size, map_size, iova;
	void *vaddr;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	if (!ddw_anon_mappable(page_shift))
		SKIP(return, "No base pages for TCE page size 2^%u\n", page_shift);
	size = ddw_size(page_shift);
	map_size = ddw_map_size(page_shift);

	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));

	vaddr = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
		     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	ASSERT_NE(MAP_FAILED, vaddr);

	iova = spapr->ddw.start;

	/*
	 * Memory must be registered before it can be mapped. A v2 container is
	 * only enabled by the first memory registration, so with nothing
	 * registered yet the kernel refuses MAP_DMA with -EPERM. Once other
	 * memory is registered, it is -EINVAL for memory that is not.
	 */
	ASSERT_EQ(-EPERM, raw_map(self->iommu, vaddr, iova, map_size));

	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, map_size));
	ASSERT_EQ(0, raw_map(self->iommu, vaddr, iova, map_size));
	ASSERT_EQ(0, raw_unmap(self->iommu, iova, map_size));

	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, map_size));
	ASSERT_EQ(0, munmap(vaddr, map_size));

	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
	ASSERT_EQ(spapr->active, &spapr->default_window);
}

TEST_F(vfio_spapr_ddw_test, cleanup_order)
{
	struct iommu_spapr *spapr = self->spapr;
	u32 page_shift;
	u64 size, map_size;
	void *vaddr;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	if (!ddw_anon_mappable(page_shift))
		SKIP(return, "No base pages for TCE page size 2^%u\n", page_shift);
	size = ddw_size(page_shift);
	map_size = ddw_map_size(page_shift);

	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));

	vaddr = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
		     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	ASSERT_NE(MAP_FAILED, vaddr);
	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, map_size));
	ASSERT_EQ(0, raw_map(self->iommu, vaddr, spapr->ddw.start, map_size));

	/*
	 * Removing the window clears the mappings in it, so the memory can be
	 * unregistered afterwards. Unregistering it while it is still mapped is
	 * not tested: tce_iommu_unregister_pages() ignores the -EBUSY of its
	 * second mm_iommu_put() and the ioctl succeeds.
	 */
	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_EQ(spapr->active, &spapr->default_window);

	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, map_size));
	ASSERT_EQ(0, munmap(vaddr, map_size));
}

static void *mmap_anon(size_t size)
{
	void *vaddr = mmap(NULL, size, PROT_READ | PROT_WRITE,
			   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);

	VFIO_ASSERT_NE(vaddr, MAP_FAILED);
	return vaddr;
}

/*
 * Map and unmap with the library helpers, which register the memory with the
 * IOMMU as the sPAPR TCE v2 IOMMU requires. The variants run the same test in
 * the platform's default window and in a window created by the selftest.
 */
FIXTURE(vfio_spapr_dma_map_test) {
	struct iommu *iommu;
	struct vfio_pci_device *device;
	struct iova_allocator *iova_allocator;
};

FIXTURE_VARIANT(vfio_spapr_dma_map_test) {
	const char *iommu_mode;
	bool dynamic_window;
};

FIXTURE_VARIANT_ADD(vfio_spapr_dma_map_test, default_window) {
	.iommu_mode = MODE_VFIO_SPAPR_TCE_V2_IOMMU,
	.dynamic_window = false,
};

FIXTURE_VARIANT_ADD(vfio_spapr_dma_map_test, dynamic_window) {
	.iommu_mode = MODE_VFIO_SPAPR_TCE_V2_IOMMU,
	.dynamic_window = true,
};

FIXTURE_SETUP(vfio_spapr_dma_map_test)
{
	struct iommu_spapr *spapr;
	u32 page_shift;

	if (!device_bdf)
		SKIP(return, "No BDF provided\n");

	self->iommu = iommu_init(variant->iommu_mode);
	self->device = vfio_pci_device_init(device_bdf, self->iommu);
	spapr = &self->iommu->spapr;

	if (variant->dynamic_window) {
		if (!spapr->ddw_supported)
			SKIP(return, "Dynamic DMA windows not supported\n");
		if (spapr->max_windows <= 1)
			SKIP(return, "No additional dynamic DMA window available\n");

		page_shift = ddw_page_shift(spapr);
		if (!ddw_anon_mappable(page_shift))
			SKIP(return, "No base pages for TCE page size 2^%u\n", page_shift);
		ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift,
						    ddw_size(page_shift),
						    spapr->levels ?: 1));
	}

	self->iova_allocator = iova_allocator_init(self->iommu);
}

FIXTURE_TEARDOWN(vfio_spapr_dma_map_test)
{
	struct iommu_spapr *spapr = self->iommu ? &self->iommu->spapr : NULL;

	if (self->iova_allocator)
		iova_allocator_cleanup(self->iova_allocator);

	if (spapr && spapr->ddw.valid)
		EXPECT_EQ(0, iommu_spapr_ddw_remove(self->iommu));

	vfio_pci_device_cleanup(self->device);
	iommu_cleanup(self->iommu);
}

TEST_F(vfio_spapr_dma_map_test, map_unmap)
{
	struct iommu_spapr *spapr = &self->iommu->spapr;
	const u32 shift = variant->dynamic_window ?
			  ddw_page_shift(spapr) : SPAPR_DEFAULT_WINDOW_PAGE_SHIFT;
	const u64 map_size = ddw_map_size(shift);
	struct dma_region region = {};
	u64 unmapped;
	void *vaddr;

	vaddr = mmap_anon(map_size);

	region.vaddr = vaddr;
	region.size = map_size;
	region.iova = iova_allocator_alloc(self->iova_allocator, map_size);

	/* The IOVA came from the window that the variant selected. */
	ASSERT_TRUE(iommu_spapr_iova_inside_window(spapr->active, region.iova,
						   region.size));

	/* Registers the memory, then maps it. */
	ASSERT_EQ(0, __iommu_map(self->iommu, &region));
	ASSERT_TRUE(region.registered);
	ASSERT_EQ(region.iova, to_iova(self->device, vaddr));

	/* Unmaps, then unregisters the memory. */
	ASSERT_EQ(0, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(unmapped, region.size);
	ASSERT_FALSE(region.registered);
	ASSERT_NE(0, __to_iova(self->device, vaddr, NULL));

	/* Nothing is left registered. */
	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, map_size));
	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, map_size));

	ASSERT_EQ(0, munmap(vaddr, map_size));
}

TEST_F(vfio_spapr_dma_map_test, map_unmap_all)
{
	struct iommu_spapr *spapr = &self->iommu->spapr;
	const u32 shift = variant->dynamic_window ?
			  ddw_page_shift(spapr) : SPAPR_DEFAULT_WINDOW_PAGE_SHIFT;
	const u64 map_size = ddw_map_size(shift);
	struct dma_region regions[3] = {};
	u64 unmapped;
	void *vaddr;
	int i;

	vaddr = mmap_anon(ARRAY_SIZE(regions) * map_size);

	for (i = 0; i < ARRAY_SIZE(regions); i++) {
		regions[i].vaddr = vaddr + i * map_size;
		regions[i].size = map_size;
		regions[i].iova = iova_allocator_alloc(self->iova_allocator, map_size);
		ASSERT_EQ(0, __iommu_map(self->iommu, &regions[i]));
	}

	ASSERT_EQ(0, __iommu_unmap_all(self->iommu, &unmapped));
	ASSERT_EQ(unmapped, ARRAY_SIZE(regions) * map_size);
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));

	for (i = 0; i < ARRAY_SIZE(regions); i++)
		ASSERT_FALSE(regions[i].registered);

	ASSERT_EQ(0, munmap(vaddr, ARRAY_SIZE(regions) * map_size));
}

TEST_F(vfio_spapr_dma_map_test, repeated_map_unmap)
{
	struct iommu_spapr *spapr = &self->iommu->spapr;
	const u32 shift = variant->dynamic_window ?
			  ddw_page_shift(spapr) : SPAPR_DEFAULT_WINDOW_PAGE_SHIFT;
	const u64 map_size = ddw_map_size(shift);
	struct dma_region region = {};
	void *vaddr;
	int i;

	vaddr = mmap_anon(map_size);

	region.vaddr = vaddr;
	region.size = map_size;
	region.iova = iova_allocator_alloc(self->iova_allocator, map_size);

	for (i = 0; i < 32; i++) {
		ASSERT_EQ(0, __iommu_map(self->iommu, &region));
		ASSERT_EQ(region.iova, to_iova(self->device, vaddr));
		ASSERT_EQ(0, __iommu_unmap(self->iommu, &region, NULL));
		ASSERT_FALSE(region.registered);
	}

	ASSERT_EQ(0, munmap(vaddr, map_size));
}

/*
 * A window with a large TCE page size needs memory that is backed by pages at
 * least as large (the kernel refuses to map smaller backing pages). Map
 * hugetlb memory into such a window. The generic hugepage tests stay in the
 * default window, which has a fixed small page size.
 */
TEST_F(vfio_spapr_ddw_test, map_hugepage_in_window)
{
	static const struct {
		u32 shift;
		int flag;
	} sizes[] = {
		{ 30, MAP_HUGE_1GB },
		{ 24, MAP_HUGE_16MB },
		{ 21, MAP_HUGE_2MB },
	};
	struct iommu_spapr *spapr = self->spapr;
	struct dma_region region = {};
	u64 unmapped, size;
	void *vaddr = MAP_FAILED;
	u32 page_shift = 0;
	int i;

	SKIP_IF_NO_DDW(self);

	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		if (!(spapr->pgsizes & (1ULL << sizes[i].shift)))
			continue;

		page_shift = sizes[i].shift;
		vaddr = mmap(NULL, 1ULL << page_shift, PROT_READ | PROT_WRITE,
			     MAP_ANONYMOUS | MAP_PRIVATE | MAP_HUGETLB |
			     sizes[i].flag, -1, 0);
		if (vaddr != MAP_FAILED)
			break;
	}

	if (vaddr == MAP_FAILED)
		SKIP(return, "No hugetlb size usable as TCE page size available\n");

	size = 1ULL << max_t(u32, page_shift + 2, 28);
	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));

	region.vaddr = vaddr;
	region.size = 1ULL << page_shift;
	region.iova = spapr->ddw.start;

	ASSERT_EQ(0, __iommu_map(self->iommu, &region));
	ASSERT_EQ(region.iova, to_iova(self->device, vaddr));
	ASSERT_EQ(0, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(unmapped, region.size);
	ASSERT_FALSE(region.registered);

	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
	ASSERT_EQ(0, munmap(vaddr, 1ULL << page_shift));
}

/*
 * The tests below cover the error paths of the library's map and unmap
 * helpers. They run in the default window, so they do not need DDW support.
 */

/* Fail if memory is still registered: registering it again would be -EBUSY. */
static int memory_not_registered(struct iommu *iommu, void *vaddr, u64 size)
{
	int ret = vfio_iommu_spapr_register_memory(iommu, vaddr, size);

	if (ret)
		return ret;

	return vfio_iommu_spapr_unregister_memory(iommu, vaddr, size);
}

#define ASSERT_NOT_REGISTERED(_iommu, _vaddr, _size) \
	ASSERT_EQ(0, memory_not_registered(_iommu, _vaddr, _size))

TEST_F(vfio_spapr_ddw_test, map_overflow)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region region = {};
	void *vaddr = mmap_anon(SZ_128K);

	region.vaddr = vaddr;
	region.size = SZ_128K;

	/* The end address wraps around to 0. Userspace must reject the range. */
	region.iova = ~0ULL & ~(u64)(SZ_64K - 1);
	ASSERT_EQ(-EOVERFLOW, __iommu_map(self->iommu, &region));
	ASSERT_EQ(-EOVERFLOW, __iommu_unmap(self->iommu, &region, NULL));

	/* An unaligned range whose last address wraps around to exactly 0. */
	region.iova = ~0ULL - SZ_128K + 2;
	ASSERT_EQ(-EOVERFLOW, __iommu_map(self->iommu, &region));

	/* A zero-length range is invalid, and not "inside" any window. */
	region.iova = window->start;
	region.size = 0;
	ASSERT_EQ(-EINVAL, __iommu_map(self->iommu, &region));
	ASSERT_EQ(-EINVAL, __iommu_unmap(self->iommu, &region, NULL));

	/* A range larger than the window, and one past its end. */
	region.size = window->size + SZ_64K;
	ASSERT_EQ(-ENXIO, __iommu_map(self->iommu, &region));
	region.size = SZ_128K;
	region.iova = window->start + window->size;
	ASSERT_EQ(-ENXIO, __iommu_map(self->iommu, &region));

	/* Nothing was tracked or left registered by the failed attempts. */
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));
	ASSERT_FALSE(region.registered);
	ASSERT_NOT_REGISTERED(self->iommu, vaddr, SZ_128K);

	ASSERT_EQ(0, munmap(vaddr, SZ_128K));
}

TEST_F(vfio_spapr_ddw_test, map_error_preserved)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region region = {};
	void *vaddr = mmap_anon(SZ_64K);

	region.vaddr = vaddr;
	region.size = SZ_64K;

	/*
	 * Inside the window, but not aligned to the 4K IOMMU page size: userspace
	 * accepts it, registration succeeds and VFIO_IOMMU_MAP_DMA fails. The
	 * errno of the map must survive the cleanup (unregistration) that
	 * follows, which itself succeeds.
	 */
	region.iova = window->start + 1;
	ASSERT_EQ(-EINVAL, __iommu_map(self->iommu, &region));

	ASSERT_FALSE(region.registered);
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));
	ASSERT_NOT_REGISTERED(self->iommu, vaddr, SZ_64K);

	ASSERT_EQ(0, munmap(vaddr, SZ_64K));
}

/*
 * A failing REGISTER_MEMORY, MAP_DMA, UNMAP_DMA or UNREGISTER_MEMORY of the
 * library cannot be injected, and the library does not leave a window between
 * its registration and mapping for the test to change kernel state in. The
 * combination "MAP_DMA fails, then UNREGISTER_MEMORY fails" is therefore not
 * covered. What can be tested is the failure of UNREGISTER_MEMORY after a
 * successful UNMAP_DMA, which the tests below provoke by unregistering the
 * memory behind the library's back. That the library then retries successfully
 * is shown by restoring the kernel's registration, not by clearing library
 * state.
 */
TEST_F(vfio_spapr_ddw_test, unregister_failure_keeps_state)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region region = {};
	void *vaddr = mmap_anon(SZ_64K);
	u64 unmapped = ~0ULL;

	region.vaddr = vaddr;
	region.size = SZ_64K;
	region.iova = window->start;

	ASSERT_EQ(0, __iommu_map(self->iommu, &region));
	ASSERT_TRUE(region.mapped);
	ASSERT_TRUE(region.registered);
	ASSERT_FALSE(list_empty(&self->iommu->dma_regions));

	/*
	 * Make the cleanup after a successful unmap fail without any error
	 * injection: undo the kernel state behind the library's back so that
	 * the library's own unregistration finds nothing to unregister.
	 */
	ASSERT_EQ(0, raw_unmap(self->iommu, region.iova, region.size));
	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, SZ_64K));

	/*
	 * Invariant: the return value is the error of the failed unregistration
	 * and the bytes of the successful unmap are reported all the same.
	 */
	ASSERT_EQ(-ENOENT, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(SZ_64K, unmapped);

	/*
	 * Invariant: no longer mapped, and so not translated, but still
	 * registered and tracked so that the cleanup can be retried.
	 */
	ASSERT_FALSE(region.mapped);
	ASSERT_TRUE(region.registered);
	ASSERT_FALSE(list_empty(&self->iommu->dma_regions));
	ASSERT_NE(0, __iommu_hva2iova(self->iommu, vaddr, NULL));

	/* A retry fails the same way and does not unmap, or count, again. */
	unmapped = ~0ULL;
	ASSERT_EQ(-ENOENT, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(0, unmapped);
	ASSERT_FALSE(region.mapped);
	ASSERT_TRUE(region.registered);

	/* Mapping a region that is still tracked would lose its registration. */
	ASSERT_EQ(-EEXIST, __iommu_map(self->iommu, &region));
	ASSERT_TRUE(region.registered);

	/* Give the library the registration to remove, then the retry works. */
	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, SZ_64K));
	unmapped = ~0ULL;
	ASSERT_EQ(0, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(0, unmapped);
	ASSERT_FALSE(region.registered);
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));
	ASSERT_NOT_REGISTERED(self->iommu, vaddr, SZ_64K);

	ASSERT_EQ(0, munmap(vaddr, SZ_64K));
}

TEST_F(vfio_spapr_ddw_test, unmap_all_accounting_on_unregister_failure)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region regions[2] = {};
	void *vaddr = mmap_anon(2 * SZ_64K);
	u64 unmapped = ~0ULL;

	regions[0].vaddr = vaddr;
	regions[0].size = SZ_64K;
	regions[0].iova = window->start;
	ASSERT_EQ(0, __iommu_map(self->iommu, &regions[0]));

	regions[1].vaddr = vaddr + SZ_64K;
	regions[1].size = SZ_64K;
	regions[1].iova = window->start + SZ_64K;
	ASSERT_EQ(0, __iommu_map(self->iommu, &regions[1]));

	/*
	 * Make the unregistration of regions[0] fail by undoing it behind the
	 * library's back. Regions are added at the head of the list, so
	 * unmap_all visits regions[1] first and stops at regions[0].
	 */
	ASSERT_EQ(0, raw_unmap(self->iommu, regions[0].iova, regions[0].size));
	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, SZ_64K));

	/*
	 * Invariant: the error of the failed unregistration is returned, and the
	 * bytes of both regions are counted, including those of the region
	 * whose unregistration failed after its unmap succeeded.
	 */
	ASSERT_EQ(-ENOENT, __iommu_unmap_all(self->iommu, &unmapped));
	ASSERT_EQ(2 * SZ_64K, unmapped);

	/* The region that was cleaned up completely is gone... */
	ASSERT_FALSE(regions[1].mapped);
	ASSERT_FALSE(regions[1].registered);
	ASSERT_TRUE(list_empty(&regions[1].link));

	/* ...the other one is unmapped and untranslated, but pending cleanup. */
	ASSERT_FALSE(regions[0].mapped);
	ASSERT_TRUE(regions[0].registered);
	ASSERT_TRUE(list_is_singular(&self->iommu->dma_regions));
	ASSERT_EQ(&regions[0].link, self->iommu->dma_regions.next);
	ASSERT_NE(0, __iommu_hva2iova(self->iommu, vaddr, NULL));
	ASSERT_NE(0, __iommu_hva2iova(self->iommu, vaddr + SZ_64K, NULL));

	/* A retry fails again but does not count the unmapped bytes twice. */
	unmapped = ~0ULL;
	ASSERT_EQ(-ENOENT, __iommu_unmap_all(self->iommu, &unmapped));
	ASSERT_EQ(0, unmapped);
	ASSERT_TRUE(regions[0].registered);
	ASSERT_TRUE(list_is_singular(&self->iommu->dma_regions));

	/* Restore the registration the library expects, and the retry works. */
	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, SZ_64K));
	unmapped = ~0ULL;
	ASSERT_EQ(0, __iommu_unmap_all(self->iommu, &unmapped));
	ASSERT_EQ(0, unmapped);
	ASSERT_FALSE(regions[0].registered);
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));

	ASSERT_NOT_REGISTERED(self->iommu, vaddr, 2 * SZ_64K);
	ASSERT_EQ(0, munmap(vaddr, 2 * SZ_64K));
}

/* An independent unmap request, for memory the library did not register. */
TEST_F(vfio_spapr_ddw_test, unmap_untracked_range)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region region = {};
	void *vaddr = mmap_anon(SZ_64K);
	u64 unmapped = 0;

	region.vaddr = vaddr;
	region.size = SZ_64K;
	region.iova = window->start;

	/*
	 * Memory that is registered by someone else is not unregistered by an
	 * unmap of a region that the library does not track. The kernel
	 * accepts the unmap of a range that is not mapped.
	 */
	ASSERT_EQ(0, vfio_iommu_spapr_register_memory(self->iommu, vaddr, SZ_64K));
	ASSERT_EQ(0, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(SZ_64K, unmapped);
	ASSERT_EQ(-EBUSY, vfio_iommu_spapr_register_memory(self->iommu, vaddr, SZ_64K));
	ASSERT_EQ(0, vfio_iommu_spapr_unregister_memory(self->iommu, vaddr, SZ_64K));

	/* The kernel's verdict reaches the caller, here for an unaligned size. */
	region.size = 1;
	ASSERT_EQ(-EINVAL, __iommu_unmap(self->iommu, &region, &unmapped));
	ASSERT_EQ(0, unmapped);
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));

	ASSERT_EQ(0, munmap(vaddr, SZ_64K));
}

/*
 * An independently constructed region that overlaps a tracked mapping would
 * unmap in the kernel what the tracked region still reports as mapped. It is
 * refused, and the tracked mapping and its registration are not disturbed.
 */
TEST_F(vfio_spapr_ddw_test, unmap_overlapping_untracked_range)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region tracked = {}, other = {};
	void *vaddr = mmap_anon(2 * SZ_64K);
	u64 unmapped = ~0ULL;

	tracked.vaddr = vaddr;
	tracked.size = 2 * SZ_64K;
	tracked.iova = window->start;
	ASSERT_EQ(0, __iommu_map(self->iommu, &tracked));

	/* The second half of the tracked mapping, then the whole of it. */
	other.vaddr = vaddr + SZ_64K;
	other.size = SZ_64K;
	other.iova = window->start + SZ_64K;
	ASSERT_EQ(-EBUSY, __iommu_unmap(self->iommu, &other, &unmapped));
	ASSERT_EQ(0, unmapped);

	other = tracked;
	other.link = (struct list_head){};
	ASSERT_EQ(-EBUSY, __iommu_unmap(self->iommu, &other, &unmapped));
	ASSERT_EQ(0, unmapped);

	ASSERT_TRUE(tracked.mapped);
	ASSERT_TRUE(tracked.registered);
	ASSERT_TRUE(list_is_singular(&self->iommu->dma_regions));
	ASSERT_EQ(tracked.iova, to_iova(self->device, vaddr));
	ASSERT_EQ(tracked.iova + SZ_64K, to_iova(self->device, vaddr + SZ_64K));

	/* A range next to it is not an overlap. */
	other.vaddr = vaddr;
	other.size = SZ_64K;
	other.iova = window->start + 2 * SZ_64K;
	ASSERT_EQ(0, __iommu_unmap(self->iommu, &other, NULL));

	ASSERT_EQ(0, __iommu_unmap(self->iommu, &tracked, &unmapped));
	ASSERT_EQ(2 * SZ_64K, unmapped);
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));
	ASSERT_NOT_REGISTERED(self->iommu, vaddr, 2 * SZ_64K);

	ASSERT_EQ(0, munmap(vaddr, 2 * SZ_64K));
}

TEST_F(vfio_spapr_ddw_test, map_tracked_region_rejected)
{
	struct iommu_spapr_window *window = &self->spapr->default_window;
	struct dma_region region = {};
	void *vaddr = mmap_anon(SZ_64K);

	region.vaddr = vaddr;
	region.size = SZ_64K;
	region.iova = window->start;

	ASSERT_EQ(0, __iommu_map(self->iommu, &region));

	/* The mapping and its registration are not disturbed. */
	ASSERT_EQ(-EEXIST, __iommu_map(self->iommu, &region));
	ASSERT_TRUE(region.mapped);
	ASSERT_TRUE(region.registered);
	ASSERT_TRUE(list_is_singular(&self->iommu->dma_regions));
	ASSERT_EQ(region.iova, to_iova(self->device, vaddr));

	ASSERT_EQ(0, __iommu_unmap(self->iommu, &region, NULL));
	ASSERT_TRUE(list_empty(&self->iommu->dma_regions));
	ASSERT_NOT_REGISTERED(self->iommu, vaddr, SZ_64K);

	ASSERT_EQ(0, munmap(vaddr, SZ_64K));
}

/*
 * Pick an address that no window of the container contains, for a removal
 * that the kernel must refuse. The kernel removes the window that contains the
 * address, whichever it is, so the address must not lie in the default window
 * either, which the platform may allow to be removed. Address 0 is left out as
 * well: with a pending default window the kernel takes it for a request for
 * that window and returns success. Returns false if there is no such address.
 */
static bool ddw_outside_address(const struct iommu_spapr *spapr, u64 *addr)
{
	const struct iommu_spapr_window *ddw = &spapr->ddw;
	u64 cand[2];
	int i;

	/*
	 * Just above the window, and one window size below its start, unless
	 * that wraps around.
	 */
	if (check_add_overflow(ddw->start, ddw->size, &cand[0]))
		cand[0] = 0;
	cand[1] = ddw->start >= ddw->size ? ddw->start - ddw->size : 0;

	for (i = 0; i < ARRAY_SIZE(cand); i++) {
		if (!cand[i] ||
		    iommu_spapr_iova_inside_window(&spapr->default_window, cand[i], 1) ||
		    iommu_spapr_iova_inside_window(ddw, cand[i], 1))
			continue;

		*addr = cand[i];
		return true;
	}

	return false;
}

TEST_F(vfio_spapr_ddw_test, remove_failure_keeps_ownership)
{
	struct iommu_spapr *spapr = self->spapr;
	struct iommu_spapr_window saved, current;
	u32 page_shift;
	u64 bogus;
	int ret;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift,
					    ddw_size(page_shift),
					    spapr->levels ?: 1));
	saved = spapr->ddw;

	if (!ddw_outside_address(spapr, &bogus)) {
		ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
		SKIP(return, "No address outside of both windows\n");
	}

	/*
	 * Make the library ask the kernel to remove a window that does not
	 * exist, which fails, by pointing it at the wrong address. Put the
	 * address back before anything is asserted, so that a failing
	 * assertion leaves the teardown with the real window. If the kernel
	 * did remove something, the library has dropped its own bookkeeping
	 * and there is nothing to put back.
	 */
	spapr->ddw.start = bogus;
	ret = iommu_spapr_ddw_remove(self->iommu);
	if (ret)
		spapr->ddw.start = saved.start;

	ASSERT_EQ(-EINVAL, ret);

	/* The window is still live, so it stays owned and active. */
	ASSERT_TRUE(spapr->ddw.valid);
	ASSERT_TRUE(spapr->ddw.owned);
	ASSERT_EQ(saved.start, spapr->ddw.start);
	ASSERT_EQ(saved.size, spapr->ddw.size);
	ASSERT_EQ(saved.page_shift, spapr->ddw.page_shift);
	ASSERT_EQ(spapr->active, &spapr->ddw);
	ASSERT_TRUE(spapr->default_window.valid);
	ASSERT_FALSE(spapr->default_window.owned);

	/* The kernel still reports the platform default window unchanged. */
	ASSERT_EQ(0, vfio_iommu_spapr_tce_get_default(self->iommu, &current));
	ASSERT_EQ(spapr->default_window.start, current.start);
	ASSERT_EQ(spapr->default_window.size, current.size);

	/* The removal works with the right address, and only once. */
	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_EQ(spapr->active, &spapr->default_window);
	ASSERT_EQ(-EINVAL, vfio_iommu_spapr_tce_remove_window(self->iommu, saved.start));
}

TEST_F(vfio_spapr_ddw_test, failed_create_keeps_active_window)
{
	struct iommu_spapr *spapr = self->spapr;
	struct iommu_spapr_window current;
	struct iommu_iova_range *ranges;
	u32 page_shift, nranges;
	u64 size;

	SKIP_IF_NO_DDW(self);

	page_shift = ddw_page_shift(spapr);
	size = ddw_size(page_shift);

	/*
	 * A window size that is not a power of two. The library passes it on,
	 * and the PowerNV and pseries window code of the kernel both reject it
	 * with -EINVAL. The request stays small, unlike an unsupported size.
	 */
	ASSERT_EQ(-EINVAL, iommu_spapr_ddw_create(self->iommu, page_shift,
						  size + (1ULL << page_shift),
						  spapr->levels ?: 1));

	ASSERT_FALSE(spapr->ddw.valid);
	ASSERT_FALSE(spapr->ddw.owned);
	ASSERT_EQ(spapr->active, &spapr->default_window);

	/* The kernel still reports the platform default window unchanged. */
	ASSERT_EQ(0, vfio_iommu_spapr_tce_get_default(self->iommu, &current));
	ASSERT_EQ(spapr->default_window.start, current.start);
	ASSERT_EQ(spapr->default_window.size, current.size);

	/* IOVA allocation still comes from the default window. */
	ranges = iommu_iova_ranges(self->iommu, &nranges);
	ASSERT_NE(NULL, ranges);
	ASSERT_EQ(1, nranges);
	ASSERT_EQ(ranges[0].start, spapr->default_window.start);
	ASSERT_EQ(ranges[0].last,
		  spapr->default_window.start + spapr->default_window.size - 1);
	free(ranges);

	/* The platform is unharmed: a valid request still works. */
	ASSERT_EQ(0, iommu_spapr_ddw_create(self->iommu, page_shift, size,
					    spapr->levels ?: 1));
	ASSERT_EQ(0, iommu_spapr_ddw_remove(self->iommu));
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
