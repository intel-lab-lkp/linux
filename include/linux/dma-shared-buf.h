/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * struct dma_shared_buf. Memory described by its owner as a list of ranges, to
 * be mapped for whichever device needs to access it.
 */
#ifndef _LINUX_DMA_SHARED_BUF_H
#define _LINUX_DMA_SHARED_BUF_H

#include <linux/dma-mapping.h>
#include <linux/types.h>

struct iommu_domain;
struct p2pdma_provider;
struct page;
struct sg_table;

/**
 * struct dma_shared_buf - Memory to be DMA mapped, as described by its owner
 * @provider: The P2P provider of all of @ranges when they are MMIO, NULL for
 *            system memory
 * @attrs: DMA attributes to map with, eg. DMA_ATTR_SKIP_CPU_SYNC when the
 *         owner looks after CPU cache synchronisation itself. DMA_ATTR_MMIO
 *         is added when there is a @provider.
 * @size: Sum of the range lengths
 * @nr_ranges: Number of entries in @ranges
 * @ranges: The ranges, in order
 */
struct dma_shared_buf {
	struct p2pdma_provider *provider;
	unsigned long attrs;
	size_t size;
	size_t nr_ranges;
	struct phys_vec ranges[] __counted_by(nr_ranges);
};

/**
 * struct dma_addr_range - A run of addresses in a device's DMA address space
 * @addr: Start of the run
 * @len: Length of the run in bytes
 */
struct dma_addr_range {
	dma_addr_t addr;
	size_t len;
};

/**
 * struct dma_addr_list - Memory as a list of ranges of a device's DMA address
 *                        space
 * @size: Sum of the range lengths
 * @nr_ranges: Number of entries in @ranges
 * @priv: For the owner of the list, which is whoever called
 *        dma_shared_buf_map() or built the list itself
 * @state: IOVA state when the list was linked into a single IOVA
 * @attrs: The DMA attributes the list was mapped with
 * @bus_addr: True when @ranges are PCI bus addresses, which needed no mapping
 * @ranges: The DMA addresses covering the memory in order. For a mapped
 *          dma_shared_buf that is one entry per range of it, or a single
 *          entry when it was linked into one IOVA.
 *
 * Returned by dma_shared_buf_map() and released by dma_shared_buf_unmap(),
 * which is all @state, @attrs and @bus_addr are for. Anyone the owner hands
 * the list to reads @size, @nr_ranges and @ranges and nothing else.
 */
struct dma_addr_list {
	size_t size;
	unsigned int nr_ranges;
	void *priv;
	struct dma_iova_state state;
	unsigned long attrs;
	bool bus_addr;
	struct dma_addr_range ranges[] __counted_by(nr_ranges);
};

struct dma_addr_list *
dma_shared_buf_map(struct device *dev, const struct dma_shared_buf *shared_buf,
		   enum dma_data_direction dir);
void dma_shared_buf_unmap(struct device *dev, struct dma_addr_list *addrs,
			  enum dma_data_direction dir);
int dma_shared_buf_iommu_map(const struct dma_shared_buf *shared_buf,
			     struct iommu_domain *domain, unsigned long iova,
			     size_t offset, size_t size, int prot, gfp_t gfp);
int dma_addr_list_to_sgt(struct sg_table *sgt,
			 const struct dma_addr_list *addrs);
void dma_addr_list_free_sgt(struct sg_table *sgt);
struct dma_shared_buf *dma_shared_buf_from_pages(struct page **pages,
						 unsigned long nr_pages);

#endif /* _LINUX_DMA_SHARED_BUF_H */
