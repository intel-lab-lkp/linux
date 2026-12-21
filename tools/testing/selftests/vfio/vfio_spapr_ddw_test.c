// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for the sPAPR TCE v2 IOMMU: discovery, creation and removal of dynamic
 * DMA windows (DDW), and mapping into them with raw ioctls and with the
 * library's helpers. The tests do not depend on each other: every test that
 * needs a dynamic window creates one and removes it again before returning. The
 * platform's default window is never removed.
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
