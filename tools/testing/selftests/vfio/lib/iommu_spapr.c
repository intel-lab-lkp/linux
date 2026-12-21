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
