// SPDX-License-Identifier: GPL-2.0-only
/*
 * Helpers for exporters to map a buffer described as a list of physical
 * ranges, and for importers to access the result.
 */
#include <linux/dma-shared-buf.h>
#include <linux/align.h>
#include <linux/export.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/pci-p2pdma.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "dma-shared-buf-priv.h"

/**
 * struct dma_shared_buf - A buffer mapped for an importer
 * @type: What type the buffer was mapped as
 * @dev: The importing device
 * @dir: Direction of the DMA transfer
 * @addrs: The DMA addresses the memory was mapped to, used by the DMA list and
 *         sg_table types
 * @sgt: Only for the sg_table types, dma_shared_buf_map_sgt() and
 *       dma_shared_buf_map_p2p_sgt()
 * @phys: A copy of the physical ranges of the buffer, used by the
 *        DMA_SHARED_BUF_IOMMUFD type
 *
 * Represents a mapping for use with the dma-shared-buf API. Allocated by an
 * exporter when a mapping is created for a specific @type and freed by the
 * exporter when the mapping is destroyed. Generally allocated from the map()
 * callback and returned to the importer to obtain the mapping results using
 * the @type helper.
 *
 * Defined here to keep its contents private to the dma-shared-buf API.
 */
struct dma_shared_buf {
	enum dma_shared_buf_type type;
	struct device *dev;
	enum dma_data_direction dir;
	struct dma_addr_list *addrs;
	struct sg_table sgt;
	struct dma_buf_iommufd_mapping *phys;
};

/**
 * dma_shared_buf_type - The type a mapping was mapped as
 * @shared_buf: The mapping
 *
 * Used by importers to determine what type the exporter mapped and therefore
 * which helper to access the result with.
 *
 * Returns: the type.
 */
enum dma_shared_buf_type
dma_shared_buf_type(const struct dma_shared_buf *shared_buf)
{
	return shared_buf->type;
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_type, "DMA_BUF");

/*
 * Used to allocate and initialise a shared buffer with importing device
 * fields.
 */
static struct dma_shared_buf *
dma_shared_buf_alloc(enum dma_shared_buf_type type, struct device *dev,
		     enum dma_data_direction dir)
{
	struct dma_shared_buf *shared_buf;

	shared_buf = kzalloc_obj(*shared_buf);
	if (!shared_buf)
		return ERR_PTR(-ENOMEM);

	shared_buf->type = type;
	shared_buf->dev = dev;
	shared_buf->dir = dir;
	return shared_buf;
}

/* The total length of @ranges */
static int phys_vec_size(const struct phys_vec *ranges, size_t nr_ranges,
			 size_t *size)
{
	size_t i;

	*size = 0;
	for (i = 0; i < nr_ranges; i++)
		if (check_add_overflow(*size, ranges[i].len, size))
			return -EOVERFLOW;
	return 0;
}

/*
 * Map ranges for the importing device. Ranges with a p2pdma @provider go where
 * the P2P core directs them. Mapped through the host bridge like system memory
 * with DMA_ATTR_MMIO except for bus addresses which don't need mapping. Ranges
 * are linked into a single IOVA when the device has one or mapped one by one
 * otherwise.
 */
static int dma_shared_buf_map_addrs(struct dma_shared_buf *shared_buf,
				    struct p2pdma_provider *provider,
				    const struct phys_vec *ranges,
				    size_t nr_ranges, unsigned long attrs)
{
	enum dma_data_direction dir = shared_buf->dir;
	struct device *dev = shared_buf->dev;
	struct dma_addr_list *addrs;
	size_t mapped = 0;
	size_t size;
	size_t i;
	int ret;

	if (WARN_ON(!nr_ranges || nr_ranges > UINT_MAX))
		return -EINVAL;

	ret = phys_vec_size(ranges, nr_ranges, &size);
	if (ret)
		return ret;

	addrs = kvzalloc(struct_size(addrs, ranges, nr_ranges), GFP_KERNEL);
	if (!addrs)
		return -ENOMEM;
	addrs->size = size;
	addrs->nr_ranges = nr_ranges;
	addrs->attrs = attrs;

	if (provider) {
		switch (pci_p2pdma_map_type(provider, dev)) {
		case PCI_P2PDMA_MAP_BUS_ADDR:
			for (i = 0; i < nr_ranges; i++) {
				addrs->ranges[i].addr =
					pci_p2pdma_bus_addr_map(provider,
								ranges[i].paddr);
				addrs->ranges[i].len = ranges[i].len;
			}
			addrs->bus_addr = true;
			goto out;
		case PCI_P2PDMA_MAP_THRU_HOST_BRIDGE:
			addrs->attrs |= DMA_ATTR_MMIO;
			break;
		default:
			ret = -EINVAL;
			goto err_free;
		}
	}

	if (dma_iova_try_alloc(dev, &addrs->state, 0, size)) {
		for (i = 0; i < nr_ranges; i++) {
			ret = dma_iova_link(dev, &addrs->state,
					    ranges[i].paddr, mapped,
					    ranges[i].len, dir, addrs->attrs);
			if (ret)
				goto err_iova;
			mapped += ranges[i].len;
		}
		ret = dma_iova_sync(dev, &addrs->state, 0, mapped);
		if (ret)
			goto err_iova;
		addrs->ranges[0].addr = addrs->state.addr;
		addrs->ranges[0].len = mapped;
		addrs->nr_ranges = 1;
		goto out;
	}

	for (i = 0; i < nr_ranges; i++) {
		dma_addr_t addr = dma_map_phys(dev, ranges[i].paddr,
					       ranges[i].len, dir,
					       addrs->attrs);

		ret = dma_mapping_error(dev, addr);
		if (ret)
			goto err_unmap;
		addrs->ranges[i].addr = addr;
		addrs->ranges[i].len = ranges[i].len;
	}
out:
	shared_buf->addrs = addrs;
	return 0;

err_unmap:
	while (i--)
		dma_unmap_phys(dev, addrs->ranges[i].addr, addrs->ranges[i].len,
			       dir, addrs->attrs);
	goto err_free;
err_iova:
	dma_iova_destroy(dev, &addrs->state, mapped, dir, addrs->attrs);
err_free:
	kvfree(addrs);
	return ret;
}

static void dma_shared_buf_unmap_addrs(struct dma_shared_buf *shared_buf,
				       bool skip_cpu_sync)
{
	enum dma_data_direction dir = shared_buf->dir;
	struct dma_addr_list *addrs = shared_buf->addrs;
	struct device *dev = shared_buf->dev;
	unsigned long attrs = addrs->attrs;
	unsigned int i;

	if (skip_cpu_sync)
		attrs |= DMA_ATTR_SKIP_CPU_SYNC;
	else
		attrs &= ~DMA_ATTR_SKIP_CPU_SYNC;

	if (addrs->bus_addr) {
		; /* Bus addresses don't need unmapping */
	} else if (dma_use_iova(&addrs->state)) {
		dma_iova_destroy(dev, &addrs->state, addrs->size, dir, attrs);
	} else {
		for (i = 0; i < addrs->nr_ranges; i++)
			dma_unmap_phys(dev, addrs->ranges[i].addr,
				       addrs->ranges[i].len, dir, attrs);
	}
	kvfree(addrs);
	shared_buf->addrs = NULL;
}

/* Allocate a mapping of @type holding the DMA addresses of @ranges */
static struct dma_shared_buf *
dma_shared_buf_map_list(enum dma_shared_buf_type type, struct device *dev,
			enum dma_data_direction dir,
			struct p2pdma_provider *provider,
			const struct phys_vec *ranges, size_t nr_ranges,
			unsigned long attrs)
{
	struct dma_shared_buf *shared_buf;
	int ret;

	shared_buf = dma_shared_buf_alloc(type, dev, dir);
	if (IS_ERR(shared_buf))
		return shared_buf;

	ret = dma_shared_buf_map_addrs(shared_buf, provider, ranges, nr_ranges,
				       attrs);
	if (ret) {
		kfree(shared_buf);
		return ERR_PTR(ret);
	}
	return shared_buf;
}

/**
 * dma_shared_buf_map_dma_list - Map system memory to a list of DMA addresses
 * @dev: The importing device
 * @dir: Direction of the DMA transfer
 * @ranges: The physical ranges of the memory, in order
 * @nr_ranges: Number of entries in @ranges
 * @attrs: DMA attributes to map with, eg. DMA_ATTR_SKIP_CPU_SYNC when the
 *         exporter looks after CPU cache synchronisation itself
 *
 * Called by an exporter to allocate and map the dma-shared-buf to the provided
 * ranges when the importer accepts a DMA_SHARED_BUF_DMA_LIST. Freed by the
 * exporter with dma_shared_buf_unmap(). The importer reads the DMA addresses
 * to program into hardware from the mapping with dma_shared_buf_dma_list().
 *
 * Only for system memory. Buffers exported as PCI MMIO use one of the P2P
 * types instead if the importer accepts one.
 *
 * Returns: the mapping to return to an importer or an ERR_PTR on error.
 */
struct dma_shared_buf *
dma_shared_buf_map_dma_list(struct device *dev, enum dma_data_direction dir,
			    const struct phys_vec *ranges, size_t nr_ranges,
			    unsigned long attrs)
{
	return dma_shared_buf_map_list(DMA_SHARED_BUF_DMA_LIST, dev, dir, NULL,
				       ranges, nr_ranges, attrs);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_map_dma_list, "DMA_BUF");

/**
 * dma_shared_buf_map_p2p_dma_list - Map PCI MMIO to a list of DMA addresses
 * @dev: The importing device
 * @dir: Direction of the DMA transfer
 * @provider: The p2pdma provider of all of @ranges
 * @ranges: The physical ranges of the MMIO, in order
 * @nr_ranges: Number of entries in @ranges
 *
 * The P2P version of a DMA_SHARED_BUF_DMA_LIST. Exporters call this when the
 * importer can accept a DMA_SHARED_BUF_P2P_DMA_LIST type for peer to peer DMA.
 * The PCI P2P core decides based on @provider and importing @dev whether to
 * route via host bridge or directly.
 *
 * Only for MMIO. An exporter buffer in system memory must map via one of the
 * system memory types.
 *
 * Returns: the mapping to return to an importer or an ERR_PTR on error.
 */
struct dma_shared_buf *
dma_shared_buf_map_p2p_dma_list(struct device *dev, enum dma_data_direction dir,
				struct p2pdma_provider *provider,
				const struct phys_vec *ranges, size_t nr_ranges)
{
	if (WARN_ON(!provider))
		return ERR_PTR(-EINVAL);

	return dma_shared_buf_map_list(DMA_SHARED_BUF_P2P_DMA_LIST, dev, dir,
				       provider, ranges, nr_ranges, 0);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_map_p2p_dma_list, "DMA_BUF");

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
		 * set the page related values to NULL to ensure importers
		 * can't use them. The phys_addr based DMA API does not
		 * require the CPU list for mapping or unmapping.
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

/*
 * Build an sg_table from a list of DMA addresses. Only the DMA fields of the
 * table are filled in, so users of the table can't access a struct page. The
 * caller must keep @addrs mapped while the table is in use.
 */
static int dma_addr_list_to_sgt(struct sg_table *sgt,
				const struct dma_addr_list *addrs)
{
	struct scatterlist *sgl;
	unsigned int nents = 0;
	unsigned int i;
	int ret;

	for (i = 0; i < addrs->nr_ranges; i++) {
		u64 added = DIV_ROUND_UP_ULL(addrs->ranges[i].len,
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
	/* fill_sg_entry() returns NULL once the last entry is filled */
	WARN_ON_ONCE(sgl);

	sgt->orig_nents = 0;
	return 0;
}

static void dma_addr_list_free_sgt(struct sg_table *sgt)
{
	/* sg_free_table() frees nothing for orig_nents == 0, so restore it */
	sgt->orig_nents = sgt->nents;
	sg_free_table(sgt);
}

/*
 * Map in the same way as dma_shared_buf_map_list() and also build an sg_table
 * from the DMA addresses.
 */
static struct dma_shared_buf *
dma_shared_buf_map_list_sgt(enum dma_shared_buf_type type, struct device *dev,
			    enum dma_data_direction dir,
			    struct p2pdma_provider *provider,
			    const struct phys_vec *ranges, size_t nr_ranges,
			    unsigned long attrs)
{
	struct dma_shared_buf *shared_buf;
	int ret;

	shared_buf = dma_shared_buf_map_list(type, dev, dir, provider, ranges,
					     nr_ranges, attrs);
	if (IS_ERR(shared_buf))
		return shared_buf;

	ret = dma_addr_list_to_sgt(&shared_buf->sgt, shared_buf->addrs);
	if (ret) {
		/* The device has not used the mapping so there is nothing to sync */
		dma_shared_buf_unmap_addrs(shared_buf, true);
		kfree(shared_buf);
		return ERR_PTR(ret);
	}
	return shared_buf;
}

/**
 * dma_shared_buf_map_sgt - Map system memory to a legacy sg_table
 * @dev: The importing device
 * @dir: Direction of the DMA transfer
 * @ranges: The physical ranges of the memory, in order
 * @nr_ranges: Number of entries in @ranges
 * @attrs: DMA attributes to map with, eg. DMA_ATTR_SKIP_CPU_SYNC when the
 *         exporter looks after CPU cache synchronisation itself
 *
 * Called by an exporter when the importer accepts a DMA_SHARED_BUF_SGT. The
 * memory is mapped for the importing device in the same way as
 * dma_shared_buf_map_dma_list() except the result is held as an sg_table
 * rather than a list of DMA addresses. Only used by the DMA-buf core to
 * support legacy importers which don't support the dma-shared-buf API. Modern
 * importers shouldn't use sg_tables.
 *
 * Only for system memory. Buffers exported as PCI MMIO use one of the P2P
 * types instead if the importer accepts one.
 *
 * Returns: the mapping to return to an importer or an ERR_PTR on error.
 */
struct dma_shared_buf *
dma_shared_buf_map_sgt(struct device *dev, enum dma_data_direction dir,
		       const struct phys_vec *ranges, size_t nr_ranges,
		       unsigned long attrs)
{
	return dma_shared_buf_map_list_sgt(DMA_SHARED_BUF_SGT, dev, dir, NULL,
					   ranges, nr_ranges, attrs);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_map_sgt, "DMA_BUF");

/**
 * dma_shared_buf_map_p2p_sgt - Map PCI MMIO to a legacy sg_table
 * @dev: The importing device
 * @dir: Direction of the DMA transfer
 * @provider: The p2pdma provider of all of @ranges
 * @ranges: The physical ranges of the MMIO, in order
 * @nr_ranges: Number of entries in @ranges
 *
 * The P2P version of DMA_SHARED_BUF_SGT. Only for use by the DMA-buf core to
 * support legacy importers.
 *
 * Returns: the mapping to return to an importer or an ERR_PTR on error.
 */
struct dma_shared_buf *
dma_shared_buf_map_p2p_sgt(struct device *dev, enum dma_data_direction dir,
			   struct p2pdma_provider *provider,
			   const struct phys_vec *ranges, size_t nr_ranges)
{
	if (WARN_ON(!provider))
		return ERR_PTR(-EINVAL);

	return dma_shared_buf_map_list_sgt(DMA_SHARED_BUF_P2P_SGT, dev, dir,
					   provider, ranges, nr_ranges, 0);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_map_p2p_sgt, "DMA_BUF");

static struct dma_shared_buf *
dma_shared_buf_copy_ranges(enum dma_shared_buf_type type,
			   struct p2pdma_provider *provider,
			   const struct phys_vec *ranges, size_t nr_ranges)
{
	struct dma_shared_buf *shared_buf;
	struct dma_buf_iommufd_mapping *phys;
	size_t size;
	int ret;

	if (WARN_ON(!nr_ranges))
		return ERR_PTR(-EINVAL);

	ret = phys_vec_size(ranges, nr_ranges, &size);
	if (ret)
		return ERR_PTR(ret);

	shared_buf = dma_shared_buf_alloc(type, NULL, DMA_NONE);
	if (IS_ERR(shared_buf))
		return shared_buf;

	phys = kvmalloc(struct_size(phys, ranges, nr_ranges), GFP_KERNEL);
	if (!phys) {
		kfree(shared_buf);
		return ERR_PTR(-ENOMEM);
	}

	phys->size = size;
	phys->nr_ranges = nr_ranges;
	phys->mmio = !!provider;
	memcpy(phys->ranges, ranges,
	       array_size(nr_ranges, sizeof(phys->ranges[0])));
	shared_buf->phys = phys;
	return shared_buf;
}

/**
 * dma_shared_buf_map_iommufd - Give iommufd the physical ranges of a buffer
 * @provider: The p2pdma provider of all of @ranges when they are PCI MMIO,
 *            NULL for system memory
 * @ranges: The physical ranges iommufd is to map, in order
 * @nr_ranges: Number of entries in @ranges
 *
 * Only for use by the IOMMUFD importer.
 *
 * An IOMMUFD IOAS maps the buffer into every IOMMU domain attached to it, and
 * domains can be attached and detached as dictated by user-space for as long
 * as the buffer is mapped.
 *
 * The copy is good until the exporter invalidates the importer's mappings, at
 * which point iommufd unmaps it from all IOMMU domains in the IOAS.
 *
 * Returns: the mapping to return to an importer or an ERR_PTR on error.
 */
struct dma_shared_buf *
dma_shared_buf_map_iommufd(struct p2pdma_provider *provider,
			   const struct phys_vec *ranges, size_t nr_ranges)
{
	return dma_shared_buf_copy_ranges(DMA_SHARED_BUF_IOMMUFD, provider,
					  ranges, nr_ranges);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_map_iommufd, "DMA_BUF");

/**
 * dma_shared_buf_map - Helper for an exporter to call to map a buffer
 *                      according to mutually accepted types
 * @dev: The importing device
 * @dir: Direction of the DMA transfer
 * @types: Mask of enum dma_shared_buf_type describing which types the
 *         exporter accepts.
 * @provider: The p2pdma provider of all of @ranges when they are PCI MMIO,
 *            NULL for system memory
 * @ranges: The physical ranges of the buffer, in order
 * @nr_ranges: Number of entries in @ranges
 * @attrs: DMA attributes to map system memory with, as for
 *         dma_shared_buf_map_dma_list()
 *
 * Convenience function for exporters that can map more than one type. P2P
 * types are chosen in preference to system memory types when permitted.
 * Exporters with a different preference order can call the map helpers
 * directly.
 *
 * The P2P types are for MMIO only and require @provider so are skipped if none
 * is provided.
 *
 * Returns: the mapping to return to an importer, -EOPNOTSUPP if none of
 * @types can map the buffer or another ERR_PTR on error.
 */
struct dma_shared_buf *
dma_shared_buf_map(struct device *dev, enum dma_data_direction dir,
		   unsigned int types, struct p2pdma_provider *provider,
		   const struct phys_vec *ranges, size_t nr_ranges,
		   unsigned long attrs)
{
	if (types & DMA_SHARED_BUF_IOMMUFD)
		return dma_shared_buf_map_iommufd(provider, ranges, nr_ranges);

	if (provider) {
		if (types & DMA_SHARED_BUF_P2P_DMA_LIST)
			return dma_shared_buf_map_p2p_dma_list(dev, dir,
							       provider, ranges,
							       nr_ranges);
		if (types & DMA_SHARED_BUF_P2P_SGT)
			return dma_shared_buf_map_p2p_sgt(dev, dir, provider,
							  ranges, nr_ranges);

		/* MMIO is never mapped as a system memory type */
		return ERR_PTR(-EOPNOTSUPP);
	}

	if (types & DMA_SHARED_BUF_DMA_LIST)
		return dma_shared_buf_map_dma_list(dev, dir, ranges, nr_ranges,
						   attrs);
	if (types & DMA_SHARED_BUF_SGT)
		return dma_shared_buf_map_sgt(dev, dir, ranges, nr_ranges,
					      attrs);
	return ERR_PTR(-EOPNOTSUPP);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_map, "DMA_BUF");

/**
 * dma_shared_buf_unmap - Unmap and free a mapping
 * @shared_buf: The mapping to unmap
 * @skip_cpu_sync: True to unmap with DMA_ATTR_SKIP_CPU_SYNC, false to have the
 *                 DMA API synchronise the CPU caches or bounce buffers
 *
 * Called by an exporter from its unmap() callback to unmap and free a mapping
 * returned by one of the dma_shared_buf_map helpers. Only affects the DMA list
 * and sg_table types. Exporters which map with DMA_ATTR_SKIP_CPU_SYNC and
 * synchronise with begin_cpu_access() and end_cpu_access() instead should pass
 * true.
 */
void dma_shared_buf_unmap(struct dma_shared_buf *shared_buf, bool skip_cpu_sync)
{
	switch (shared_buf->type) {
	case DMA_SHARED_BUF_IOMMUFD:
		kvfree(shared_buf->phys);
		break;
	case DMA_SHARED_BUF_SGT:
	case DMA_SHARED_BUF_P2P_SGT:
		dma_addr_list_free_sgt(&shared_buf->sgt);
		fallthrough;
	case DMA_SHARED_BUF_DMA_LIST:
	case DMA_SHARED_BUF_P2P_DMA_LIST:
		dma_shared_buf_unmap_addrs(shared_buf, skip_cpu_sync);
		break;
	}
	kfree(shared_buf);
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_unmap, "DMA_BUF");

/**
 * dma_shared_buf_ranges_from_pages - Convenience helper for exporters to
 *                                    create a phys_vec from an array of pages
 * @pages: The pages, in order
 * @nr_pages: Number of entries in @pages
 * @nr_ranges: Set to the number of ranges returned
 *
 * A convenience helper for exporters that can be used to build an array of
 * physical ranges for use with the system memory helpers. Adjacent pages are
 * merged into one range and exporters must ensure the pages stay pinned for
 * as long as the ranges are in use. The caller frees the ranges with kvfree().
 *
 * Returns: the ranges or an ERR_PTR on error.
 */
struct phys_vec *dma_shared_buf_ranges_from_pages(struct page **pages,
						  unsigned long nr_pages,
						  size_t *nr_ranges)
{
	struct phys_vec *ranges;
	struct phys_vec *vec = NULL;
	unsigned long i;
	size_t nr = 0;

	if (!nr_pages)
		return ERR_PTR(-EINVAL);

	for (i = 0; i < nr_pages; i++)
		if (!i || page_to_pfn(pages[i]) != page_to_pfn(pages[i - 1]) + 1)
			nr++;

	ranges = kvmalloc_array(nr, sizeof(*ranges), GFP_KERNEL);
	if (!ranges)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < nr_pages; i++) {
		if (!i || page_to_pfn(pages[i]) != page_to_pfn(pages[i - 1]) + 1) {
			vec = vec ? vec + 1 : ranges;
			vec->paddr = page_to_phys(pages[i]);
			vec->len = 0;
		}
		vec->len += PAGE_SIZE;
	}

	*nr_ranges = nr;
	return ranges;
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_ranges_from_pages, "DMA_BUF");

/*
 * Get the sg_table of a DMA_SHARED_BUF_SGT or DMA_SHARED_BUF_P2P_SGT mapping.
 * Only used by the DMA-buf core to support legacy importers calling
 * dma_buf_map_sgt(). The table is valid until @shared_buf is unmapped.
 */
struct sg_table *dma_shared_buf_sgt(struct dma_shared_buf *shared_buf)
{
	if (WARN_ON(shared_buf->type != DMA_SHARED_BUF_SGT &&
		    shared_buf->type != DMA_SHARED_BUF_P2P_SGT))
		return NULL;

	return &shared_buf->sgt;
}

/* Get the mapping that @sgt was obtained from with dma_shared_buf_sgt() */
struct dma_shared_buf *dma_shared_buf_from_sgt(struct sg_table *sgt)
{
	return container_of(sgt, struct dma_shared_buf, sgt);
}

/**
 * dma_shared_buf_dma_list - Get the DMA address list of a mapping
 * @shared_buf: A DMA_SHARED_BUF_DMA_LIST or DMA_SHARED_BUF_P2P_DMA_LIST
 *              mapping returned by dma_buf_map_shared_buf()
 *
 * Used by importers to obtain the DMA addresses to program into hardware. The
 * addresses are in the DMA address space of the importing device and are
 * valid until @shared_buf is unmapped.
 *
 * Returns: the list of DMA addresses.
 */
const struct dma_addr_list *
dma_shared_buf_dma_list(const struct dma_shared_buf *shared_buf)
{
	if (WARN_ON(shared_buf->type != DMA_SHARED_BUF_DMA_LIST &&
		    shared_buf->type != DMA_SHARED_BUF_P2P_DMA_LIST))
		return NULL;

	return shared_buf->addrs;
}
EXPORT_SYMBOL_NS_GPL(dma_shared_buf_dma_list, "DMA_BUF");

/**
 * dma_shared_buf_iommufd_mapping - Get the physical ranges of a mapping
 * @shared_buf: A DMA_SHARED_BUF_IOMMUFD mapping returned by
 *              dma_buf_map_shared_buf()
 *
 * Only for use by the IOMMUFD importer, which maps the ranges into its IOMMU
 * domains.
 *
 * The ranges are valid until the exporter calls the invalidate_mappings()
 * callback. IOMMUFD must unmap the ranges from every IOMMU domain and unmap
 * @shared_buf before the callback returns.
 *
 * Returns: the physical ranges.
 */
const struct dma_buf_iommufd_mapping *
dma_shared_buf_iommufd_mapping(const struct dma_shared_buf *shared_buf)
{
	if (WARN_ON(shared_buf->type != DMA_SHARED_BUF_IOMMUFD))
		return NULL;

	return shared_buf->phys;
}
EXPORT_SYMBOL_FOR_MODULES(dma_shared_buf_iommufd_mapping, "iommufd");
