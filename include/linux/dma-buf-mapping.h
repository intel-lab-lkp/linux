/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * DMA BUF Mapping Helpers
 *
 */
#ifndef __DMA_BUF_MAPPING_H__
#define __DMA_BUF_MAPPING_H__
#include <linux/dma-buf.h>

struct iommu_domain;

/*
 * Importers programming an IOMMU domain themselves. Restricted to iommufd:
 * the exporter's dma_shared_buf goes into the domain through the core, so
 * neither driver sees the other's objects.
 */
bool dma_buf_iommu_mappable(struct dma_buf *dmabuf);
int dma_buf_iommu_map(struct dma_buf_attachment *attach,
		      struct iommu_domain *domain, unsigned long iova,
		      size_t offset, size_t size, int prot, gfp_t gfp);
void dma_buf_iommu_unmap(struct dma_buf_attachment *attach,
			 struct iommu_domain *domain, unsigned long iova,
			 size_t size);
#endif
