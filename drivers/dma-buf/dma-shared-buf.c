// SPDX-License-Identifier: GPL-2.0-only
/*
 * struct dma_shared_buf. Memory described by its owner as a list of ranges, to
 * be mapped for whichever device needs to access it.
 */
#include <linux/dma-shared-buf.h>
#include <linux/align.h>
#include <linux/iommu.h>
#include <linux/export.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/pci-p2pdma.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

/**
 * dma_shared_buf_map - Map a dma_shared_buf for a device
 * @dev: The device to map for
 * @shared_buf: The memory to map
 * @dir: Direction of the DMA transfer
 *
 * A dma_shared_buf with a p2pdma provider goes where the P2P core directs it.
 * Bus addresses need no mapping at all, otherwise it is mapped through the host
 * bridge like system memory with DMA_ATTR_MMIO. Either way the ranges are
 * linked into a single IOVA when @dev has one and mapped one by one otherwise,
 * so the result holds one DMA range or one per range of @shared_buf.
 *
 * Nothing of @shared_buf is referenced once this returns.
 *
 * Returns: the DMA addresses, to be released with dma_shared_buf_unmap(),
 * or a negative error value wrapped into a pointer.
 */
struct dma_addr_list *
dma_shared_buf_map(struct device *dev, const struct dma_shared_buf *shared_buf,
		   enum dma_data_direction dir)
{
	struct dma_addr_list *addrs;
	size_t mapped = 0;
	size_t i;
	int ret;

	if (WARN_ON(!shared_buf->nr_ranges || shared_buf->nr_ranges > UINT_MAX))
		return ERR_PTR(-EINVAL);

	addrs = kvzalloc(struct_size(addrs, ranges, shared_buf->nr_ranges),
			 GFP_KERNEL);
	if (!addrs)
		return ERR_PTR(-ENOMEM);
	addrs->size = shared_buf->size;
	addrs->nr_ranges = shared_buf->nr_ranges;
	addrs->attrs = shared_buf->attrs;

	if (shared_buf->provider) {
		addrs->attrs |= DMA_ATTR_MMIO;
		switch (pci_p2pdma_map_type(shared_buf->provider, dev)) {
		case PCI_P2PDMA_MAP_BUS_ADDR:
			for (i = 0; i < shared_buf->nr_ranges; i++) {
				const struct phys_vec *vec =
					&shared_buf->ranges[i];

				addrs->ranges[i].addr =
					pci_p2pdma_bus_addr_map(shared_buf->provider,
								vec->paddr);
				addrs->ranges[i].len = vec->len;
			}
			addrs->bus_addr = true;
			return addrs;
		case PCI_P2PDMA_MAP_THRU_HOST_BRIDGE:
			break;
		default:
			ret = -EINVAL;
			goto err_free;
		}
	}

	if (dma_iova_try_alloc(dev, &addrs->state, 0, shared_buf->size)) {
		for (i = 0; i < shared_buf->nr_ranges; i++) {
			ret = dma_iova_link(dev, &addrs->state,
					    shared_buf->ranges[i].paddr, mapped,
					    shared_buf->ranges[i].len, dir,
					    addrs->attrs);
			if (ret)
				goto err_iova;
			mapped += shared_buf->ranges[i].len;
		}
		WARN_ON_ONCE(mapped != shared_buf->size);
		ret = dma_iova_sync(dev, &addrs->state, 0, mapped);
		if (ret)
			goto err_iova;
		addrs->ranges[0].addr = addrs->state.addr;
		addrs->ranges[0].len = mapped;
		addrs->nr_ranges = 1;
		return addrs;
	}

	for (i = 0; i < shared_buf->nr_ranges; i++) {
		dma_addr_t addr = dma_map_phys(dev, shared_buf->ranges[i].paddr,
					       shared_buf->ranges[i].len, dir,
					       addrs->attrs);

		ret = dma_mapping_error(dev, addr);
		if (ret)
			goto err_unmap;
		addrs->ranges[i].addr = addr;
		addrs->ranges[i].len = shared_buf->ranges[i].len;
	}
	return addrs;

err_unmap:
	while (i--)
		dma_unmap_phys(dev, addrs->ranges[i].addr, addrs->ranges[i].len,
			       dir, addrs->attrs);
	goto err_free;
err_iova:
	dma_iova_destroy(dev, &addrs->state, mapped, dir, addrs->attrs);
err_free:
	kvfree(addrs);
	return ERR_PTR(ret);
}

/**
 * dma_shared_buf_unmap - Unmap and free the result of dma_shared_buf_map()
 * @dev: The device the dma_shared_buf was mapped for
 * @addrs: The DMA addresses it was mapped to
 * @dir: The direction it was mapped with
 */
void dma_shared_buf_unmap(struct device *dev, struct dma_addr_list *addrs,
			  enum dma_data_direction dir)
{
	unsigned int i;

	if (addrs->bus_addr) {
		; /* Bus addresses: nothing was mapped */
	} else if (dma_use_iova(&addrs->state)) {
		dma_iova_destroy(dev, &addrs->state, addrs->size, dir,
				 addrs->attrs);
	} else {
		for (i = 0; i < addrs->nr_ranges; i++)
			dma_unmap_phys(dev, addrs->ranges[i].addr,
				       addrs->ranges[i].len, dir, addrs->attrs);
	}
	kvfree(addrs);
}

/**
 * dma_shared_buf_iommu_map - Map a window of a dma_shared_buf into an IOMMU
 *                            domain
 * @shared_buf: The memory to map
 * @domain: The domain to program
 * @iova: Where in @domain the window starts
 * @offset: Where in @shared_buf the window starts
 * @size: Length of the window
 * @prot: IOMMU_READ/IOMMU_WRITE/... for the mapping. IOMMU_MMIO is added
 *        and IOMMU_CACHE removed when @shared_buf is MMIO.
 * @gfp: Allocation flags for the page tables
 *
 * For a caller managing an IOMMU domain itself rather than mapping for a
 * device. Nothing is left mapped on failure and nothing of @shared_buf is
 * referenced once this returns. The caller undoes the mapping with
 * iommu_unmap().
 *
 * Returns: 0 on success, -EINVAL if the window is outside @shared_buf, or the
 * error from iommu_map().
 */
int dma_shared_buf_iommu_map(const struct dma_shared_buf *shared_buf,
			     struct iommu_domain *domain, unsigned long iova,
			     size_t offset, size_t size, int prot, gfp_t gfp)
{
	unsigned long start_iova = iova;
	const struct phys_vec *vec;
	size_t i;
	int ret;

	if (offset >= shared_buf->size || size > shared_buf->size - offset)
		return -EINVAL;

	if (shared_buf->provider) {
		prot &= ~IOMMU_CACHE;
		prot |= IOMMU_MMIO;
	}

	/* Seek to the range holding @offset, then map up to @size bytes */
	for (i = 0, vec = shared_buf->ranges; i < shared_buf->nr_ranges;
	     i++, vec++) {
		size_t len;

		if (offset >= vec->len) {
			offset -= vec->len;
			continue;
		}
		if (!size)
			break;

		len = min(size, vec->len - offset);
		ret = iommu_map(domain, iova, vec->paddr + offset, len, prot,
				gfp);
		if (ret)
			goto err_unmap;
		iova += len;
		size -= len;
		offset = 0;
	}
	if (WARN_ON(size)) {
		ret = -EINVAL;
		goto err_unmap;
	}
	return 0;

err_unmap:
	if (iova != start_iova)
		iommu_unmap(domain, start_iova, iova - start_iova);
	return ret;
}

#define MAX_SG_ENT_SZ ALIGN_DOWN(UINT_MAX, PAGE_SIZE)

static struct scatterlist *fill_sg_entry(struct scatterlist *sgl, size_t length,
					 dma_addr_t addr)
{
	size_t len;

	while (length) {
		len = min(length, MAX_SG_ENT_SZ);
		length -= len;
		/*
		 * The scatterlist has no CPU list, only the DMA list. Always
		 * set the page related values to NULL to ensure nothing
		 * handed the table can use them. The phys_addr based DMA API
		 * does not require the CPU list for mapping or unmapping.
		 */
		sg_set_page(sgl, NULL, 0, 0);
		sg_dma_address(sgl) = addr;
		sg_dma_len(sgl) = len;
		addr += len;
		/* Unconditionally advance. On last segment, this becomes NULL */
		sgl = sg_next(sgl);
	}

	return sgl;
}

/**
 * dma_addr_list_to_sgt - Build an sg_table over the DMA addresses of a mapped
 *                        dma_shared_buf
 * @sgt: The table to build
 * @addrs: The DMA addresses dma_shared_buf_map() returned
 *
 * For a caller which has to present the mapping as an sg_table. The table
 * carries the DMA side only. The CPU side is left empty so that nothing handed
 * the table can reach a struct page. The table does not own the mapping:
 * @addrs must stay mapped while the table is in use and is still released with
 * dma_shared_buf_unmap().
 *
 * Returns: 0 on success, in which case the table is freed with
 * dma_addr_list_free_sgt(), or a negative error value.
 */
int dma_addr_list_to_sgt(struct sg_table *sgt,
			 const struct dma_addr_list *addrs)
{
	struct scatterlist *sgl;
	unsigned int nents = 0;
	unsigned int i;
	int ret;

	for (i = 0; i < addrs->nr_ranges; i++) {
		unsigned int added = DIV_ROUND_UP(addrs->ranges[i].len,
						  MAX_SG_ENT_SZ);

		if (check_add_overflow(nents, added, &nents))
			return -E2BIG;
	}

	ret = sg_alloc_table(sgt, nents, GFP_KERNEL | __GFP_ZERO);
	if (ret)
		return ret;

	sgl = sgt->sgl;
	for (i = 0; i < addrs->nr_ranges; i++)
		sgl = fill_sg_entry(sgl, addrs->ranges[i].len,
				    addrs->ranges[i].addr);
	/* fill_sg_entry() hands back NULL once the last entry is filled */
	WARN_ON_ONCE(sgl);

	sgt->orig_nents = 0;
	return 0;
}

/**
 * dma_addr_list_free_sgt - Free a table built by dma_addr_list_to_sgt()
 * @sgt: The table
 */
void dma_addr_list_free_sgt(struct sg_table *sgt)
{
	/* sg_free_table() frees nothing for orig_nents == 0, so restore it */
	sgt->orig_nents = sgt->nents;
	sg_free_table(sgt);
}

/**
 * dma_shared_buf_from_pages - A dma_shared_buf for an array of pages
 * @pages: The pages, in order
 * @nr_pages: Number of entries in @pages
 *
 * Builds the dma_shared_buf for memory its owner holds as an array of pages.
 * Adjacent pages are merged into one range and it has no p2pdma provider and no
 * DMA attributes, which the caller may set afterwards. The pages must stay
 * where they are for as long as the dma_shared_buf is in use.
 *
 * Returns: the dma_shared_buf, which the caller frees with kvfree(), or a
 * negative error value wrapped into a pointer.
 */
struct dma_shared_buf *dma_shared_buf_from_pages(struct page **pages,
						 unsigned long nr_pages)
{
	struct dma_shared_buf *shared_buf;
	struct phys_vec *vec = NULL;
	size_t nr_ranges = 0;
	unsigned long i;

	if (!nr_pages)
		return ERR_PTR(-EINVAL);

	for (i = 0; i < nr_pages; i++)
		if (!i || page_to_pfn(pages[i]) != page_to_pfn(pages[i - 1]) + 1)
			nr_ranges++;

	shared_buf = kvmalloc(struct_size(shared_buf, ranges, nr_ranges),
			      GFP_KERNEL);
	if (!shared_buf)
		return ERR_PTR(-ENOMEM);

	shared_buf->provider = NULL;
	shared_buf->attrs = 0;
	shared_buf->size = (size_t)nr_pages << PAGE_SHIFT;
	shared_buf->nr_ranges = nr_ranges;

	for (i = 0; i < nr_pages; i++) {
		if (!i || page_to_pfn(pages[i]) != page_to_pfn(pages[i - 1]) + 1) {
			vec = vec ? vec + 1 : shared_buf->ranges;
			vec->paddr = page_to_phys(pages[i]);
			vec->len = 0;
		}
		vec->len += PAGE_SIZE;
	}

	return shared_buf;
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_from_pages, "DMA_BUF");
