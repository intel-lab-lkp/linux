// SPDX-License-Identifier: GPL-2.0-only
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <sys/ioctl.h>

#include <linux/overflow.h>
#include <linux/types.h>
#include <linux/vfio.h>

#include <libvfio.h>

int vfio_iommu_spapr_tce_get_default(struct iommu *iommu,
				     struct iommu_spapr_window *window)
{
	struct vfio_iommu_spapr_tce_info info = {
		.argsz = sizeof(info),
	};
	struct iommu_spapr *spapr = &iommu->spapr;

	if (ioctl(iommu->container_fd, VFIO_IOMMU_SPAPR_TCE_GET_INFO, &info))
		return -errno;

	*window = (struct iommu_spapr_window){
		.start = info.dma32_window_start,
		.size = info.dma32_window_size,
		.page_shift = SPAPR_DEFAULT_WINDOW_PAGE_SHIFT,
		.valid = info.dma32_window_size > 0,
		.owned = false,
	};

	spapr->ddw_supported = false;
	spapr->pgsizes = 0;
	spapr->max_windows = 0;
	spapr->levels = 0;

	if (info.flags & VFIO_IOMMU_SPAPR_INFO_DDW) {
		spapr->pgsizes = info.ddw.pgsizes;
		spapr->max_windows = info.ddw.max_dynamic_windows_supported;
		spapr->levels = info.ddw.levels;

		/*
		 * max_dynamic_windows_supported is the number of DMA windows
		 * the container can have, which includes the default window:
		 *
		 *  - PowerNV always reports IOMMU_TABLE_GROUP_MAX_TABLES (2).
		 *  - pseries reports (u32)-1 if DDW does not apply to the
		 *    device, 1 if the hypervisor has no window left besides the
		 *    default one, and 2 otherwise.
		 *
		 * So any value > 0 as an s32 together with page sizes means
		 * that DDW is supported, but a value of 1 leaves no room for
		 * an additional window.
		 */
		spapr->ddw_supported = (s32)spapr->max_windows > 0 &&
				       spapr->pgsizes != 0;
	}

	return 0;
}

int vfio_iommu_spapr_tce_create_window(struct iommu *iommu, u32 page_shift,
				       u64 size, u32 levels,
				       struct iommu_spapr_window *window)
{
	struct vfio_iommu_spapr_tce_create args = {
		.argsz = sizeof(args),
		.page_shift = page_shift,
		.window_size = size,
		.levels = levels,
	};

	if (ioctl(iommu->container_fd, VFIO_IOMMU_SPAPR_TCE_CREATE, &args))
		return -errno;

	*window = (struct iommu_spapr_window){
		.start = args.start_addr,
		.size = size,
		.page_shift = page_shift,
		.valid = true,
		.owned = true,
	};

	return 0;
}

int vfio_iommu_spapr_tce_remove_window(struct iommu *iommu, u64 start_addr)
{
	struct vfio_iommu_spapr_tce_remove args = {
		.argsz = sizeof(args),
		.start_addr = start_addr,
	};

	if (ioctl(iommu->container_fd, VFIO_IOMMU_SPAPR_TCE_REMOVE, &args))
		return -errno;

	return 0;
}

static int __vfio_iommu_spapr_register(struct iommu *iommu, unsigned long cmd,
				       void *vaddr, u64 size)
{
	struct vfio_iommu_spapr_register_memory args = {
		.argsz = sizeof(args),
		.vaddr = (u64)vaddr,
		.size = size,
	};

	if (ioctl(iommu->container_fd, cmd, &args))
		return -errno;

	return 0;
}

int vfio_iommu_spapr_register_memory(struct iommu *iommu, void *vaddr,
				     u64 size)
{
	return __vfio_iommu_spapr_register(iommu,
					   VFIO_IOMMU_SPAPR_REGISTER_MEMORY,
					   vaddr, size);
}

int vfio_iommu_spapr_unregister_memory(struct iommu *iommu, void *vaddr,
				       u64 size)
{
	return __vfio_iommu_spapr_register(iommu,
					   VFIO_IOMMU_SPAPR_UNREGISTER_MEMORY,
					   vaddr, size);
}

void iommu_spapr_init(struct iommu *iommu)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	struct iommu_spapr *spapr = &iommu->spapr;
	int ret;

	if (!iommu_is_spapr(iommu))
		return;

	/* Several threads may set up devices that share one IOMMU. */
	pthread_mutex_lock(&lock);

	if (!spapr->initialized) {
		ret = vfio_iommu_spapr_tce_get_default(iommu, &spapr->default_window);
		VFIO_ASSERT_EQ(ret, 0, "VFIO_IOMMU_SPAPR_TCE_GET_INFO failed\n");
		if (!spapr->default_window.valid) {
			fprintf(stderr,
				"Platform reports an empty default DMA window, skipping test.\n");
			pthread_mutex_unlock(&lock);
			exit(KSFT_SKIP);
		}

		spapr->active = &spapr->default_window;
		spapr->initialized = true;
	}

	pthread_mutex_unlock(&lock);
}

u32 iommu_spapr_ddw_max_page_shift(const struct iommu *iommu)
{
	const struct iommu_spapr *spapr = &iommu->spapr;

	if (!spapr->ddw_supported || !spapr->pgsizes)
		return 0;

	return 63 - __builtin_clzll(spapr->pgsizes);
}

int iommu_spapr_ddw_create(struct iommu *iommu, u32 page_shift, u64 size,
			   u32 levels)
{
	struct iommu_spapr *spapr = &iommu->spapr;
	struct iommu_spapr_window window;
	u64 default_last, last;
	int ret;

	VFIO_ASSERT_TRUE(spapr->initialized, "sPAPR IOMMU is not initialized\n");

	if (!spapr->ddw_supported)
		return -EOPNOTSUPP;

	/*
	 * If the platform only supports 1 window in total, the default window
	 * already occupies it, leaving no additional dynamic window available.
	 * The default window is never removed to make room.
	 */
	if (spapr->max_windows <= 1)
		return -ENOSPC;

	/* Only one selftest-owned window at a time. */
	if (spapr->ddw.valid)
		return -EEXIST;

	if (page_shift >= 64 || !(spapr->pgsizes & (1ULL << page_shift)))
		return -EINVAL;

	if (!size || size < (1ULL << page_shift))
		return -EINVAL;

	ret = vfio_iommu_spapr_tce_create_window(iommu, page_shift, size, levels,
						 &window);
	if (ret)
		return ret;

	/*
	 * The kernel now owns a window on our behalf. Record it right away so
	 * that it can be removed, whatever the checks below conclude.
	 */
	spapr->ddw = window;

	if (!iommu_spapr_window_last(&window, &last) ||
	    !iommu_spapr_window_last(&spapr->default_window, &default_last))
		goto bad_window;

	/* The new window must not overlap the platform's default window. */
	if (window.start <= default_last && spapr->default_window.start <= last)
		goto bad_window;

	spapr->active = &spapr->ddw;
	return 0;

bad_window:
	/* Hand the unusable window back; it is never made active. */
	ret = vfio_iommu_spapr_tce_remove_window(iommu, window.start);
	if (!ret)
		spapr->ddw = (struct iommu_spapr_window){};

	return ret ?: -EOVERFLOW;
}

int iommu_spapr_ddw_remove(struct iommu *iommu)
{
	struct iommu_spapr *spapr = &iommu->spapr;
	int ret;

	/* Only windows created by the selftest may be removed. */
	if (!spapr->ddw.valid || !spapr->ddw.owned)
		return -ENOENT;

	ret = vfio_iommu_spapr_tce_remove_window(iommu, spapr->ddw.start);
	if (ret)
		return ret;

	spapr->ddw = (struct iommu_spapr_window){};
	spapr->active = &spapr->default_window;

	return 0;
}

struct iommu_iova_range *iommu_spapr_iova_ranges(struct iommu *iommu,
						 u32 *nranges)
{
	const struct iommu_spapr_window *window = iommu->spapr.active;
	struct iommu_iova_range *ranges;
	u64 last;

	VFIO_ASSERT_NOT_NULL(window, "sPAPR IOMMU is not initialized\n");
	VFIO_ASSERT_TRUE(iommu_spapr_window_last(window, &last), "Active window is invalid\n");

	ranges = calloc_assert(1, sizeof(*ranges));
	ranges[0] = (struct iommu_iova_range){
		.start = window->start,
		.last = last,
	};

	*nranges = 1;
	return ranges;
}

/*
 * Return true if [@iova, @last] overlaps a region that is mapped. The ranges of
 * tracked regions do not wrap around, which iommu_spapr_map() checked.
 */
static bool spapr_range_overlaps_mapping(const struct iommu *iommu, u64 iova,
					 u64 last)
{
	const struct dma_region *curr;

	list_for_each_entry(curr, &iommu->dma_regions, link) {
		if (!curr->mapped)
			continue;

		if (iova <= curr->iova + curr->size - 1 && curr->iova <= last)
			return true;
	}

	return false;
}

/* Check @region against the active window, see iommu_spapr_map(). */
static int spapr_region_check(const struct iommu *iommu,
			      const struct dma_region *region)
{
	u64 last;

	if (!region->size)
		return -EINVAL;

	if (check_add_overflow(region->iova, region->size - 1, &last))
		return -EOVERFLOW;

	if (!iommu_spapr_iova_inside_window(iommu->spapr.active, region->iova,
					    region->size))
		return -ENXIO;

	return 0;
}

int iommu_spapr_map(struct iommu *iommu, struct dma_region *region)
{
	int ret;

	ret = spapr_region_check(iommu, region);
	if (ret)
		return ret;

	/* __iommu_map() has rejected a tracked region, so this one is new. */
	INIT_LIST_HEAD(&region->link);
	region->mapped = false;
	region->registered = false;

	ret = vfio_iommu_spapr_register_memory(iommu, region->vaddr, region->size);
	if (ret)
		return ret;

	region->registered = true;

	/* vfio_iommu_map() returns the errno of the ioctl, which is kept in ret. */
	ret = vfio_iommu_map(iommu, region);
	if (!ret) {
		region->mapped = true;
		list_add(&region->link, &iommu->dma_regions);
		return 0;
	}

	if (!vfio_iommu_spapr_unregister_memory(iommu, region->vaddr, region->size))
		region->registered = false;
	else
		list_add(&region->link, &iommu->dma_regions);

	return ret;
}

int iommu_spapr_unmap(struct iommu *iommu, struct dma_region *region,
		      u64 *unmapped)
{
	u64 last;
	int ret;

	if (unmapped)
		*unmapped = 0;

	if (!region->size)
		return -EINVAL;

	if (check_add_overflow(region->iova, region->size - 1, &last))
		return -EOVERFLOW;

	/*
	 * A region that is not tracked is an independent unmap request, e.g.
	 * for a range that was never mapped. Let the kernel judge it like the
	 * other backends do, and do not touch memory registration, which this
	 * request has not made. Unmapping part of a tracked mapping this way
	 * would leave the region marked as mapped, so it is refused: unmap
	 * the region that was mapped instead.
	 */
	if (!iommu_region_tracked(iommu, region)) {
		if (spapr_range_overlaps_mapping(iommu, region->iova, last))
			return -EBUSY;

		return vfio_iommu_unmap(iommu, region, unmapped);
	}

	/* If the region is currently mapped, unmap it first. */
	if (region->mapped) {
		ret = vfio_iommu_unmap(iommu, region, unmapped);
		if (ret)
			return ret;

		region->mapped = false;
	}

	if (!region->registered) {
		list_del_init(&region->link);
		return 0;
	}

	ret = vfio_iommu_spapr_unregister_memory(iommu, region->vaddr, region->size);
	if (ret)
		return ret;

	region->registered = false;
	list_del_init(&region->link);
	return 0;
}

int iommu_spapr_unmap_all(struct iommu *iommu, u64 *unmapped)
{
	struct dma_region *curr, *next;
	u64 total = 0, region_unmapped = 0;
	int ret = 0;

	list_for_each_entry_safe(curr, next, &iommu->dma_regions, link) {
		region_unmapped = 0;
		ret = iommu_spapr_unmap(iommu, curr, &region_unmapped);
		total += region_unmapped;
		if (ret)
			break;
	}

	if (unmapped)
		*unmapped = total;

	return ret;
}
