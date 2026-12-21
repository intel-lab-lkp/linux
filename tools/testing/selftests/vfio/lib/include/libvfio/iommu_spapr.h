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

#ifdef __powerpc64__

/*
 * Query the platform's default DMA window and the DDW capabilities with
 * VFIO_IOMMU_SPAPR_TCE_GET_INFO. Returns 0 or -errno.
 */
int vfio_iommu_spapr_tce_get_default(struct iommu *iommu,
				     struct iommu_spapr_window *window);

/*
 * Initialize the sPAPR state of @iommu once the IOMMU type has been set on the
 * container. Does nothing for other IOMMU modes. Never creates a window.
 */
void iommu_spapr_init(struct iommu *iommu);

/* Return IOVA ranges of the active window. Free with free(). */
struct iommu_iova_range *iommu_spapr_iova_ranges(struct iommu *iommu,
						 u32 *nranges);

#else /* !__powerpc64__ */

static inline int
vfio_iommu_spapr_tce_get_default(struct iommu *iommu,
				 struct iommu_spapr_window *window)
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

static inline struct iommu_iova_range *
iommu_spapr_iova_ranges(struct iommu *iommu, u32 *nranges)
{
	return NULL;
}

#endif /* __powerpc64__ */

#endif /* SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_SPAPR_H */
