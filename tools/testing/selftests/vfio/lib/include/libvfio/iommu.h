/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_H
#define SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_H

#include <linux/list.h>
#include <linux/types.h>
#include <linux/vfio.h>

#include <libvfio/assert.h>
#include <libvfio/iommu_spapr.h>

typedef u64 iova_t;

struct iommu_mode {
	const char *name;
	const char *container_path;
	unsigned long iommu_type;
};

struct dma_region {
	struct list_head link;
	void *vaddr;
	iova_t iova;
	u64 size;

	/*
	 * Set while the region is DMA mapped into the IOMMU.
	 */
	bool mapped;

	/*
	 * Set while the memory of this region is registered with the IOMMU,
	 * which the sPAPR TCE v2 IOMMU requires before the memory can be
	 * mapped. Managed by __iommu_map() and __iommu_unmap(). A region that
	 * is no longer mapped but is still registered, because unregistering
	 * failed, can be passed to __iommu_unmap() again to retry.
	 */
	bool registered;
};

struct iommu {
	const struct iommu_mode *mode;
	int container_fd;
	int iommufd;
	u32 ioas_id;
	struct list_head dma_regions;
	struct iommu_spapr spapr;
};

static inline bool iommu_is_spapr(const struct iommu *iommu)
{
	return iommu->mode->iommu_type == VFIO_SPAPR_TCE_v2_IOMMU;
}

/*
 * Return true if the running kernel supports @iommu_mode. Fails the test if
 * @iommu_mode is not a known mode.
 */
bool iommu_mode_supported(const char *iommu_mode);

/*
 * Return the IOMMU mode to use for tests that are not replicated across all
 * modes. Honors $VFIO_SELFTESTS_IOMMU_MODE and otherwise picks the first
 * supported mode. Skips the test if no suitable mode is supported.
 */
const char *iommu_default_mode(void);

/*
 * Initialize an IOMMU of mode @iommu_mode (or iommu_default_mode() if NULL).
 * Skips the test if the mode is not supported by the running kernel.
 */
struct iommu *iommu_init(const char *iommu_mode);
void iommu_cleanup(struct iommu *iommu);

/*
 * Map and unmap with the VFIO_IOMMU_MAP_DMA/UNMAP_DMA ioctls of the legacy
 * container. Returns 0 or -errno. These do not track @region. Shared by the
 * Type1 and sPAPR TCE v2 backends, which use the same ioctl layout.
 */
int vfio_iommu_map(struct iommu *iommu, struct dma_region *region);
int vfio_iommu_unmap(struct iommu *iommu, struct dma_region *region,
		     u64 *unmapped);

/*
 * Return true if one of the IOVA ranges of @iommu can hold @size bytes. Tests
 * that allocate large IOVA regions can use this to skip on IOMMUs with a small
 * IOVA space, e.g. the sPAPR default window.
 */
bool iommu_iova_range_fits(struct iommu *iommu, u64 size);

/*
 * Return true if @region is on the list of regions that @iommu tracks. A region
 * is tracked from a successful map until it is unmapped and, for the sPAPR TCE
 * v2 IOMMU, unregistered. Only the address of @region is looked at.
 */
bool iommu_region_tracked(const struct iommu *iommu,
			  const struct dma_region *region);

/*
 * Map @region. Returns -EEXIST, and leaves @region and the tracking state as
 * they are, if @region is already tracked. @iommu keeps a pointer to @region
 * while it is tracked, so @region must stay valid until it is unmapped.
 */
int __iommu_map(struct iommu *iommu, struct dma_region *region);

static inline void iommu_map(struct iommu *iommu, struct dma_region *region)
{
	VFIO_ASSERT_EQ(__iommu_map(iommu, region), 0);
}

int __iommu_unmap(struct iommu *iommu, struct dma_region *region, u64 *unmapped);

static inline void iommu_unmap(struct iommu *iommu, struct dma_region *region)
{
	VFIO_ASSERT_EQ(__iommu_unmap(iommu, region, NULL), 0);
}

int __iommu_unmap_all(struct iommu *iommu, u64 *unmapped);

static inline void iommu_unmap_all(struct iommu *iommu)
{
	VFIO_ASSERT_EQ(__iommu_unmap_all(iommu, NULL), 0);
}

int __iommu_hva2iova(struct iommu *iommu, void *vaddr, iova_t *iova);
iova_t iommu_hva2iova(struct iommu *iommu, void *vaddr);

struct iommu_iova_range *iommu_iova_ranges(struct iommu *iommu, u32 *nranges);

#define MODE_VFIO_TYPE1_IOMMU "vfio_type1_iommu"
#define MODE_VFIO_TYPE1V2_IOMMU "vfio_type1v2_iommu"
#define MODE_IOMMUFD_COMPAT_TYPE1 "iommufd_compat_type1"
#define MODE_IOMMUFD_COMPAT_TYPE1V2 "iommufd_compat_type1v2"
#define MODE_VFIO_SPAPR_TCE_V2_IOMMU "vfio_spapr_tce_v2_iommu"
#define MODE_IOMMUFD "iommufd"

/*
 * Generator for VFIO selftests fixture variants that replicate across all
 * possible IOMMU modes. Tests must define FIXTURE_VARIANT_ADD_IOMMU_MODE()
 * which should then use FIXTURE_VARIANT_ADD() to create the variant.
 */
#define FIXTURE_VARIANT_ADD_ALL_IOMMU_MODES(...) \
FIXTURE_VARIANT_ADD_IOMMU_MODE(vfio_type1_iommu, ##__VA_ARGS__); \
FIXTURE_VARIANT_ADD_IOMMU_MODE(vfio_type1v2_iommu, ##__VA_ARGS__); \
FIXTURE_VARIANT_ADD_IOMMU_MODE(vfio_spapr_tce_v2_iommu, ##__VA_ARGS__); \
FIXTURE_VARIANT_ADD_IOMMU_MODE(iommufd_compat_type1, ##__VA_ARGS__); \
FIXTURE_VARIANT_ADD_IOMMU_MODE(iommufd_compat_type1v2, ##__VA_ARGS__); \
FIXTURE_VARIANT_ADD_IOMMU_MODE(iommufd, ##__VA_ARGS__)

#endif /* SELFTESTS_VFIO_LIB_INCLUDE_LIBVFIO_IOMMU_H */
