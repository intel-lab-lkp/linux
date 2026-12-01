// SPDX-License-Identifier: GPL-2.0-only
/*
 * DMA BUF Mapping Helpers
 *
 */
#include <linux/dma-buf-mapping.h>
#include <linux/dma-resv.h>
#include <linux/iommu.h>
#include <linux/overflow.h>
#include <linux/align.h>

#define MAX_SG_ENT_SZ ALIGN_DOWN(UINT_MAX, PAGE_SIZE)

static struct scatterlist *fill_sg_entry(struct scatterlist *sgl, size_t length,
					 dma_addr_t addr)
{
	size_t len;

	while (length) {
		len = min(length, MAX_SG_ENT_SZ);
		length -= len;
		/*
		 * DMABUF abuses scatterlist to create a scatterlist
		 * that does not have any CPU list, only the DMA list.
		 * Always set the page related values to NULL to ensure
		 * importers can't use it. The phys_addr based DMA API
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

static unsigned int calc_sg_nents(struct dma_iova_state *state,
				  struct phys_vec *phys_vec, size_t nr_ranges,
				  size_t size)
{
	unsigned int nents = 0;
	size_t i;

	if (!state || !dma_use_iova(state)) {
		for (i = 0; i < nr_ranges; i++) {
			unsigned int added = DIV_ROUND_UP(phys_vec[i].len, MAX_SG_ENT_SZ);

			if (check_add_overflow(nents, added, &nents))
				return 0;
		}
	} else {
		/*
		 * In IOVA case, there is only one SG entry which spans
		 * for whole IOVA address space, but we need to make sure
		 * that it fits sg->length, maybe we need more.
		 */
		nents = DIV_ROUND_UP(size, MAX_SG_ENT_SZ);
	}

	return nents;
}

/**
 * struct dma_buf_dma - holds DMA mapping information
 * @sgt:    Scatter-gather table
 * @state:  DMA IOVA state relevant in IOMMU-based DMA
 * @size:   Total size of DMA transfer
 */
struct dma_buf_dma {
	struct sg_table sgt;
	struct dma_iova_state *state;
	size_t size;
};

/**
 * dma_buf_phys_vec_to_sgt - Returns the scatterlist table of the attachment
 * from arrays of physical vectors. This funciton is intended for MMIO memory
 * only.
 * @attach:	[in]	attachment whose scatterlist is to be returned
 * @provider:	[in]	p2pdma provider
 * @phys_vec:	[in]	array of physical vectors
 * @nr_ranges:	[in]	number of entries in phys_vec array
 * @size:	[in]	total size of phys_vec
 * @dir:	[in]	direction of DMA transfer
 *
 * Returns sg_table containing the scatterlist to be returned; returns ERR_PTR
 * on error. May return -EINTR if it is interrupted by a signal.
 *
 * On success, the DMA addresses and lengths in the returned scatterlist are
 * PAGE_SIZE aligned.
 *
 * A mapping must be unmapped by using dma_buf_free_sgt().
 *
 * NOTE: This function is intended for exporters. If direct traffic routing is
 * mandatory exporter should call routing pci_p2pdma_map_type() before calling
 * this function.
 */
struct sg_table *dma_buf_phys_vec_to_sgt(struct dma_buf_attachment *attach,
					 struct p2pdma_provider *provider,
					 struct phys_vec *phys_vec,
					 size_t nr_ranges, size_t size,
					 enum dma_data_direction dir)
{
	struct dma_buf_dma *dma;
	struct scatterlist *sgl;
	size_t mapped_len = 0;
	unsigned int nents;
	dma_addr_t addr;
	size_t i;
	int ret;

	if (WARN_ON(!attach || !attach->dmabuf || !provider))
		/* This function is supposed to work on MMIO memory only */
		return ERR_PTR(-EINVAL);

	dma_resv_assert_held(attach->dmabuf->resv);

	dma = kzalloc_obj(*dma);
	if (!dma)
		return ERR_PTR(-ENOMEM);

	switch (pci_p2pdma_map_type(provider, attach->dev)) {
	case PCI_P2PDMA_MAP_BUS_ADDR:
		/*
		 * There is no need in IOVA at all for this flow.
		 */
		break;
	case PCI_P2PDMA_MAP_THRU_HOST_BRIDGE:
		dma->state = kzalloc_obj(*dma->state);
		if (!dma->state) {
			ret = -ENOMEM;
			goto err_free_dma;
		}

		dma_iova_try_alloc(attach->dev, dma->state, 0, size);
		break;
	default:
		ret = -EINVAL;
		goto err_free_dma;
	}

	nents = calc_sg_nents(dma->state, phys_vec, nr_ranges, size);

	/* sg_alloc_table will cleanly fail and return -EINVAL if nents == 0 */
	ret = sg_alloc_table(&dma->sgt, nents, GFP_KERNEL | __GFP_ZERO);
	if (ret)
		goto err_free_state;

	sgl = dma->sgt.sgl;

	for (i = 0; i < nr_ranges; i++) {
		if (!dma->state) {
			addr = pci_p2pdma_bus_addr_map(provider,
						       phys_vec[i].paddr);
		} else if (dma_use_iova(dma->state)) {
			ret = dma_iova_link(attach->dev, dma->state,
					    phys_vec[i].paddr, mapped_len,
					    phys_vec[i].len, dir,
					    DMA_ATTR_MMIO);
			if (ret)
				goto err_unmap_dma;

			mapped_len += phys_vec[i].len;
		} else {
			addr = dma_map_phys(attach->dev, phys_vec[i].paddr,
					    phys_vec[i].len, dir,
					    DMA_ATTR_MMIO);
			ret = dma_mapping_error(attach->dev, addr);
			if (ret)
				goto err_unmap_dma;
		}

		if (!dma->state || !dma_use_iova(dma->state))
			sgl = fill_sg_entry(sgl, phys_vec[i].len, addr);
	}

	if (dma->state && dma_use_iova(dma->state)) {
		WARN_ON_ONCE(mapped_len != size);
		ret = dma_iova_sync(attach->dev, dma->state, 0, mapped_len);
		if (ret)
			goto err_unmap_dma;

		sgl = fill_sg_entry(sgl, mapped_len, dma->state->addr);
	}

	dma->size = size;

	/*
	 * No CPU list included — set orig_nents = 0 so others can detect
	 * this via SG table (use nents only).
	 */
	dma->sgt.orig_nents = 0;


	/*
	 * SGL must be NULL to indicate that SGL is the last one
	 * and we allocated correct number of entries in sg_alloc_table()
	 */
	WARN_ON_ONCE(sgl);
	return &dma->sgt;

err_unmap_dma:
	if (!i || !dma->state) {
		; /* Do nothing */
	} else if (dma_use_iova(dma->state)) {
		dma_iova_destroy(attach->dev, dma->state, mapped_len, dir,
				 DMA_ATTR_MMIO);
	} else {
		for_each_sgtable_dma_sg(&dma->sgt, sgl, i)
			dma_unmap_phys(attach->dev, sg_dma_address(sgl),
				       sg_dma_len(sgl), dir, DMA_ATTR_MMIO);
	}
	sg_free_table(&dma->sgt);
err_free_state:
	kfree(dma->state);
err_free_dma:
	kfree(dma);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_phys_vec_to_sgt, "DMA_BUF");

/**
 * dma_buf_free_sgt- unmaps the buffer
 * @attach:	[in]	attachment to unmap buffer from
 * @sgt:	[in]	scatterlist info of the buffer to unmap
 * @dir:	[in]	direction of DMA transfer
 *
 * This unmaps a DMA mapping for @attached obtained
 * by dma_buf_phys_vec_to_sgt().
 */
void dma_buf_free_sgt(struct dma_buf_attachment *attach, struct sg_table *sgt,
		      enum dma_data_direction dir)
{
	struct dma_buf_dma *dma = container_of(sgt, struct dma_buf_dma, sgt);
	int i;

	dma_resv_assert_held(attach->dmabuf->resv);

	if (!dma->state) {
		; /* Do nothing */
	} else if (dma_use_iova(dma->state)) {
		dma_iova_destroy(attach->dev, dma->state, dma->size, dir,
				 DMA_ATTR_MMIO);
	} else {
		struct scatterlist *sgl;

		for_each_sgtable_dma_sg(sgt, sgl, i)
			dma_unmap_phys(attach->dev, sg_dma_address(sgl),
				       sg_dma_len(sgl), dir, DMA_ATTR_MMIO);
	}

	/* Restore the allocation count cleared for the DMA-only table. */
	sgt->orig_nents = sgt->nents;
	sg_free_table(sgt);
	kfree(dma->state);
	kfree(dma);

}
EXPORT_SYMBOL_NS_GPL(dma_buf_free_sgt, "DMA_BUF");

/*
 * IOMMU domain importers
 *
 * An importer that programs an IOMMU domain itself hands over the domain and
 * an IOVA window, the exporter hands over its dma_shared_buf, and the core,
 * which sees both, has it programmed into the domain. Neither side sees
 * the other's data. Only exporters handing out a dma_shared_buf can be mapped
 * this way, and only iommufd may ask.
 */

/**
 * dma_buf_iommu_mappable - Can the buffer be mapped into an IOMMU domain
 * @dmabuf: the buffer
 *
 * Lets an importer fail at import time rather than when a domain is first
 * filled.
 *
 * Returns: true when the exporter hands out a dma_shared_buf, so
 * dma_buf_iommu_map() can work.
 */
bool dma_buf_iommu_mappable(struct dma_buf *dmabuf)
{
	return dmabuf->ops->map_dma_shared_buf;
}
EXPORT_SYMBOL_FOR_MODULES(dma_buf_iommu_mappable, "iommufd");

/**
 * dma_buf_iommu_map - Map a window of the buffer into an IOMMU domain
 * @attach: the attachment
 * @domain: the domain to program
 * @iova: where in @domain the window starts
 * @offset: where in the buffer the window starts
 * @size: length of the window
 * @prot: IOMMU_READ/IOMMU_WRITE/... for the mapping. IOMMU_MMIO is added
 *        and IOMMU_CACHE removed when the buffer is MMIO.
 * @gfp: allocation flags for the page tables
 *
 * Called with the dma_resv lock held and the attachment pinned. Asks the
 * exporter for its dma_shared_buf, has the part of it inside the window
 * programmed into @domain and releases it again: nothing about the
 * buffer's addresses is kept between calls. The importer undoes the mapping
 * with dma_buf_iommu_unmap(), which it must do before the exporter revokes,
 * i.e. from its invalidate_mappings().
 *
 * The buffer's DMA_RESV_USAGE_KERNEL fences are waited for before the domain
 * is programmed, as the importer has no way to wait for them once the memory
 * is reachable through @domain.
 *
 * Returns: 0 on success, -EOPNOTSUPP if the exporter does not hand out a
 * dma_shared_buf or the buffer is MMIO and the importer does not allow
 * peer2peer, -EINVAL if the window is outside the buffer, -ERESTARTSYS if the
 * fence wait is interrupted by a signal, or the error from the exporter or
 * iommu_map().
 */
int dma_buf_iommu_map(struct dma_buf_attachment *attach,
		      struct iommu_domain *domain, unsigned long iova,
		      size_t offset, size_t size, int prot, gfp_t gfp)
{
	const struct dma_buf_ops *ops = attach->dmabuf->ops;
	struct dma_shared_buf *shared_buf;
	long wait;
	int ret;

	dma_resv_assert_held(attach->dmabuf->resv);

	if (!ops->map_dma_shared_buf)
		return -EOPNOTSUPP;

	shared_buf = ops->map_dma_shared_buf(attach);
	if (!shared_buf)
		return -ENOMEM;
	if (IS_ERR(shared_buf))
		return PTR_ERR(shared_buf);

	if (shared_buf->provider && !attach->peer2peer) {
		ret = -EOPNOTSUPP;
		goto out_unmap_list;
	}

	/*
	 * The exporter may still be moving the buffer to where it was pinned,
	 * wait until that is finished.
	 */
	wait = dma_resv_wait_timeout(attach->dmabuf->resv,
				     DMA_RESV_USAGE_KERNEL, true,
				     MAX_SCHEDULE_TIMEOUT);
	if (wait < 0) {
		ret = wait;
		goto out_unmap_list;
	}

	ret = dma_shared_buf_iommu_map(shared_buf, domain, iova, offset,
				       size, prot, gfp);

out_unmap_list:
	ops->unmap_dma_shared_buf(attach, shared_buf);
	return ret;
}
EXPORT_SYMBOL_FOR_MODULES(dma_buf_iommu_map, "iommufd");

/**
 * dma_buf_iommu_unmap - Undo dma_buf_iommu_map() for a window
 * @attach: the attachment the window was mapped for
 * @domain: the domain it was mapped into
 * @iova: where in @domain the window starts
 * @size: length of the window
 *
 * The exporter is not involved and no lock is needed: this only unmaps the
 * IOVA range. It exists so the importer never operates on a buffer's domain
 * mappings itself, and must be called before the exporter revokes the
 * buffer, so from the importer's invalidate_mappings().
 */
void dma_buf_iommu_unmap(struct dma_buf_attachment *attach,
			 struct iommu_domain *domain, unsigned long iova,
			 size_t size)
{
	size_t unmapped = iommu_unmap(domain, iova, size);

	/* Anything else is a bug here or in the IOMMU driver */
	WARN_ON(unmapped != size);
}
EXPORT_SYMBOL_FOR_MODULES(dma_buf_iommu_unmap, "iommufd");
