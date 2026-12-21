/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_SPAPR_H
#define SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_SPAPR_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#include <linux/overflow.h>
#include <linux/types.h>

struct iommu;
struct iommu_iova_range;
struct dma_region;

/* Page size of the default window, which the kernel creates with 4K pages. */
#define SPAPR_DEFAULT_WINDOW_PAGE_SHIFT	12

/*
 * A DMA window of the sPAPR TCE v2 IOMMU.
 *
 * @owned is true for a window created by the selftest, which is the only kind
 * of window the selftest may remove. The platform's default window is never
 * owned by the selftest.
 */
struct iommu_spapr_window {
	u64 start;
	u64 size;
	u32 page_shift;
	bool valid;
	bool owned;
};

/*
 * sPAPR TCE v2 state of a struct iommu.
 *
 * @default_window is the window provided by the platform. @ddw is the dynamic
 * window created by the selftest, if any. @active is the window used for IOVA
 * allocation: NULL until the IOMMU is initialized, then either &@default_window
 * or &@ddw.
 */
struct iommu_spapr {
	bool initialized;
	bool ddw_supported;
	u64 pgsizes;
	u32 max_windows;
	u32 levels;
	struct iommu_spapr_window default_window;
	struct iommu_spapr_window ddw;
	struct iommu_spapr_window *active;
};

static inline bool
iommu_spapr_window_last(const struct iommu_spapr_window *window, u64 *last)
{
	/* A window of one byte has no range with start < last. */
	if (!window->valid || window->size < 2)
		return false;

	return !check_add_overflow(window->start, window->size - 1, last);
}

/*
 * Return true if [@iova, @iova + @size) is a non-empty range that lies fully
 * inside @window. Safe against arithmetic overflow.
 */
static inline bool
iommu_spapr_iova_inside_window(const struct iommu_spapr_window *window,
			       u64 iova, u64 size)
{
	u64 window_end, last;

	if (!size || !iommu_spapr_window_last(window, &window_end))
		return false;

	if (check_add_overflow(iova, size - 1, &last))
		return false;

	return iova >= window->start && last <= window_end;
}

#ifdef __powerpc64__

/*
 * Query the platform's default DMA window and the DDW capabilities with
 * VFIO_IOMMU_SPAPR_TCE_GET_INFO. Returns 0 or -errno.
 */
int vfio_iommu_spapr_tce_get_default(struct iommu *iommu,
				     struct iommu_spapr_window *window);

/*
 * Create a window of @size bytes with 1 << @page_shift sized pages and @levels
 * TCE table levels with VFIO_IOMMU_SPAPR_TCE_CREATE. On success the window is
 * returned in @window. On failure nothing is stored in @window. Returns 0 or
 * -errno.
 */
int vfio_iommu_spapr_tce_create_window(struct iommu *iommu, u32 page_shift,
				       u64 size, u32 levels,
				       struct iommu_spapr_window *window);

/*
 * Remove the window starting at @start_addr with VFIO_IOMMU_SPAPR_TCE_REMOVE.
 * Returns 0 or -errno.
 */
int vfio_iommu_spapr_tce_remove_window(struct iommu *iommu, u64 start_addr);

/*
 * Register/unregister the memory range [vaddr, vaddr + size) with
 * VFIO_IOMMU_SPAPR_REGISTER_MEMORY/UNREGISTER_MEMORY. Memory must be registered
 * before it can be mapped. Returns 0 or -errno.
 */
int vfio_iommu_spapr_register_memory(struct iommu *iommu, void *vaddr,
				     u64 size);
int vfio_iommu_spapr_unregister_memory(struct iommu *iommu, void *vaddr,
				       u64 size);

/*
 * Initialize the sPAPR state of @iommu once the IOMMU type has been set on the
 * container. Does nothing for other IOMMU modes. Never creates a window.
 */
void iommu_spapr_init(struct iommu *iommu);

/*
 * Create a dynamic window and make it the active window. The selftest owns the
 * new window. Only one selftest-owned window may exist at a time. On failure
 * the active window is unchanged. Returns 0 or -errno.
 */
int iommu_spapr_ddw_create(struct iommu *iommu, u32 page_shift, u64 size,
			   u32 levels);

/*
 * Remove the window created by iommu_spapr_ddw_create() and make the default
 * window active again. If the kernel fails to remove the window, the window
 * stays owned and active so that removal can be retried. Never removes the
 * default window. Returns 0 or -errno.
 */
int iommu_spapr_ddw_remove(struct iommu *iommu);

/*
 * Return the largest page shift supported by the platform for dynamic windows,
 * or 0 if none is supported.
 */
u32 iommu_spapr_ddw_max_page_shift(const struct iommu *iommu);

/* Return IOVA ranges of the active window. Free with free(). */
struct iommu_iova_range *iommu_spapr_iova_ranges(struct iommu *iommu,
						 u32 *nranges);

/*
 * Map @region into the active window. The memory of @region is registered
 * first, as required by the sPAPR TCE v2 IOMMU, and left unregistered again
 * if mapping fails. A region that does not lie inside the active window is
 * rejected before anything is registered: -EOVERFLOW if the range wraps around
 * the address space, -ENXIO if it is outside the window and -EINVAL if it is
 * empty. Returns 0 or -errno; the errno of the failing step is returned.
 */
int iommu_spapr_map(struct iommu *iommu, struct dma_region *region);

/*
 * Unmap @region and unregister its memory. Once the unmap succeeded the region
 * is not tracked as mapped any more, even if unregistering fails; the error of
 * unregistering is returned and region->registered stays set so that calling
 * this function again retries it.
 *
 * A region that is not tracked is an independent request, which is passed to
 * the kernel as is and does not touch memory registration. It must not overlap
 * a tracked mapping, which is refused with -EBUSY.
 */
int iommu_spapr_unmap(struct iommu *iommu, struct dma_region *region,
		      u64 *unmapped);

/*
 * Unmap and unregister every tracked region. Stops at the first error, which
 * is returned together with the number of bytes unmapped so far.
 */
int iommu_spapr_unmap_all(struct iommu *iommu, u64 *unmapped);

#else /* !__powerpc64__ */

static inline int
vfio_iommu_spapr_tce_get_default(struct iommu *iommu,
				 struct iommu_spapr_window *window)
{
	return -EOPNOTSUPP;
}

static inline int
vfio_iommu_spapr_tce_create_window(struct iommu *iommu, u32 page_shift,
				   u64 size, u32 levels,
				   struct iommu_spapr_window *window)
{
	return -EOPNOTSUPP;
}

static inline int vfio_iommu_spapr_tce_remove_window(struct iommu *iommu,
						     u64 start_addr)
{
	return -EOPNOTSUPP;
}

static inline int vfio_iommu_spapr_register_memory(struct iommu *iommu,
						   void *vaddr, u64 size)
{
	return -EOPNOTSUPP;
}

static inline int vfio_iommu_spapr_unregister_memory(struct iommu *iommu,
						     void *vaddr, u64 size)
{
	return -EOPNOTSUPP;
}

static inline void iommu_spapr_init(struct iommu *iommu)
{
}

static inline int iommu_spapr_ddw_create(struct iommu *iommu, u32 page_shift,
					 u64 size, u32 levels)
{
	return -EOPNOTSUPP;
}

static inline int iommu_spapr_ddw_remove(struct iommu *iommu)
{
	return -EOPNOTSUPP;
}

static inline u32 iommu_spapr_ddw_max_page_shift(const struct iommu *iommu)
{
	return 0;
}

static inline struct iommu_iova_range *
iommu_spapr_iova_ranges(struct iommu *iommu, u32 *nranges)
{
	return NULL;
}

static inline int iommu_spapr_map(struct iommu *iommu, struct dma_region *region)
{
	return -EOPNOTSUPP;
}

static inline int iommu_spapr_unmap(struct iommu *iommu,
				    struct dma_region *region, u64 *unmapped)
{
	return -EOPNOTSUPP;
}

static inline int iommu_spapr_unmap_all(struct iommu *iommu, u64 *unmapped)
{
	return -EOPNOTSUPP;
}

#endif /* __powerpc64__ */

#endif /* SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_SPAPR_H */
