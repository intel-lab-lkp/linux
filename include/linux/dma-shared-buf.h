/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers for exporters to map a buffer described as a list of physical
 * ranges, and for importers to access the result.
 */
#ifndef _LINUX_DMA_SHARED_BUF_H
#define _LINUX_DMA_SHARED_BUF_H

#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/types.h>

struct device;
struct dma_shared_buf;
struct p2pdma_provider;
struct page;

/**
 * struct dma_addr_list - A list of DMA address ranges for a device
 * @size: Sum of the range lengths
 * @nr_ranges: Number of entries in @ranges
 * @bus_addr: True when @ranges are PCI bus addresses
 * @state: IOVA state, used when the ranges were linked into a single IOVA
 * @attrs: The DMA attributes the list was mapped with
 * @ranges: The DMA addresses of the buffer, in order
 *
 * Represents a buffer mapped for an importing device. Created by
 * dma_shared_buf_map_dma_list() and dma_shared_buf_map_p2p_dma_list() and
 * obtained by importers with dma_shared_buf_dma_list(). Importers only use
 * @size, @nr_ranges and @ranges. The other fields are private to the
 * dma-shared-buf API.
 */
struct dma_addr_list {
	size_t size;
	unsigned int nr_ranges;
	bool bus_addr;
	struct dma_iova_state state;
	unsigned long attrs;
	struct dma_vec ranges[] __counted_by(nr_ranges);
};

/**
 * struct dma_buf_iommufd_mapping - The physical ranges of a buffer
 * @size: Sum of the range lengths
 * @nr_ranges: Number of entries in @ranges
 * @mmio: True when @ranges are MMIO rather than system memory
 * @ranges: The physical ranges, in order
 *
 * Represents a buffer to map into IOMMU domains. Only for use by the IOMMUFD
 * importer, which obtains it with dma_shared_buf_iommufd_mapping().
 */
struct dma_buf_iommufd_mapping {
	size_t size;
	size_t nr_ranges;
	bool mmio;
	struct phys_vec ranges[] __counted_by(nr_ranges);
};

/**
 * enum dma_shared_buf_type - The types a buffer can be mapped as
 * @DMA_SHARED_BUF_DMA_LIST: System memory mapped as a struct dma_addr_list
 *                            for the importing device. Mapped by exporters
 *                            with dma_shared_buf_map_dma_list() and accessed
 *                            by importers with dma_shared_buf_dma_list().
 * @DMA_SHARED_BUF_SGT: System memory mapped as a legacy sg_table for the
 *                       importing device. Only used by the DMA-buf core to
 *                       support legacy importers calling dma_buf_map_sgt().
 *                       Mapped by exporters with dma_shared_buf_map_sgt().
 * @DMA_SHARED_BUF_P2P_DMA_LIST: The P2P version of DMA_SHARED_BUF_DMA_LIST
 *                                for PCI MMIO. Mapped by exporters with
 *                                dma_shared_buf_map_p2p_dma_list() and
 *                                accessed by importers with
 *                                dma_shared_buf_dma_list().
 * @DMA_SHARED_BUF_P2P_SGT: The P2P version of DMA_SHARED_BUF_SGT for PCI
 *                           MMIO. Mapped by exporters with
 *                           dma_shared_buf_map_p2p_sgt().
 * @DMA_SHARED_BUF_IOMMUFD: The physical ranges of the buffer. Only for use by
 *                           the IOMMUFD importer, which maps them into its
 *                           IOMMU domains. Mapped by exporters with
 *                           dma_shared_buf_map_iommufd() and accessed by
 *                           IOMMUFD with dma_shared_buf_iommufd_mapping().
 *
 * Each type is a separate bit so importers can pass a mask of the types they
 * accept to dma_buf_map_shared_buf(). The exporter maps one of the accepted
 * types in its map() callback, or fails if it can't map any of them, and the
 * importer determines which type was mapped with dma_shared_buf_type().
 *
 * A buffer is either system memory or PCI MMIO when it is mapped, so an
 * importer able to handle both must accept both a system memory type and its
 * P2P version.
 */
enum dma_shared_buf_type {
	DMA_SHARED_BUF_DMA_LIST		= BIT(0),
	DMA_SHARED_BUF_SGT		= BIT(1),
	DMA_SHARED_BUF_P2P_DMA_LIST	= BIT(2),
	DMA_SHARED_BUF_P2P_SGT		= BIT(3),
	DMA_SHARED_BUF_IOMMUFD		= BIT(4),
};

/* Helpers for exporters to map a buffer from their map() callback */
struct dma_shared_buf *
dma_shared_buf_map_dma_list(struct device *dev, enum dma_data_direction dir,
			    const struct phys_vec *ranges, size_t nr_ranges,
			    unsigned long attrs);
struct dma_shared_buf *
dma_shared_buf_map_sgt(struct device *dev, enum dma_data_direction dir,
		       const struct phys_vec *ranges, size_t nr_ranges,
		       unsigned long attrs);
struct dma_shared_buf *
dma_shared_buf_map_p2p_dma_list(struct device *dev, enum dma_data_direction dir,
				struct p2pdma_provider *provider,
				const struct phys_vec *ranges, size_t nr_ranges);
struct dma_shared_buf *
dma_shared_buf_map_p2p_sgt(struct device *dev, enum dma_data_direction dir,
			   struct p2pdma_provider *provider,
			   const struct phys_vec *ranges, size_t nr_ranges);
struct dma_shared_buf *
dma_shared_buf_map_iommufd(struct p2pdma_provider *provider,
			   const struct phys_vec *ranges, size_t nr_ranges);
struct dma_shared_buf *
dma_shared_buf_map(struct device *dev, enum dma_data_direction dir,
		   unsigned int types, struct p2pdma_provider *provider,
		   const struct phys_vec *ranges, size_t nr_ranges,
		   unsigned long attrs);
void dma_shared_buf_unmap(struct dma_shared_buf *shared_buf,
			  bool skip_cpu_sync);
struct phys_vec *dma_shared_buf_ranges_from_pages(struct page **pages,
						  unsigned long nr_pages,
						  size_t *nr_ranges);

/* Helpers for importers to access what dma_buf_map_shared_buf() returned */
enum dma_shared_buf_type
dma_shared_buf_type(const struct dma_shared_buf *shared_buf);
const struct dma_addr_list *
dma_shared_buf_dma_list(const struct dma_shared_buf *shared_buf);
const struct dma_buf_iommufd_mapping *
dma_shared_buf_iommufd_mapping(const struct dma_shared_buf *shared_buf);

#endif /* _LINUX_DMA_SHARED_BUF_H */
