// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/dma-mapping.h>
#include "qda_drv.h"
#include "qda_gem.h"
#include "qda_memory_dma.h"
#include "qda_memory_manager.h"
#include "qda_soc.h"

/*
 * The DSP identifies the context bank a buffer belongs to from the upper bits
 * of its address, so the stream ID is folded in when an address is handed to
 * it. @dma_addr itself stays the plain DMA API address, which is what every
 * DMA API call here needs and what the context bank's DMA mask covers.
 *
 * Every address that reaches the DSP must come from here. One handed over
 * without the stream ID resolves on the DSP to a different context bank,
 * which it then faults on, with nothing for the AP side to report because no
 * kernel-visible operation failed.
 */
dma_addr_t qda_gem_dsp_addr(struct qda_gem_obj *gem_obj)
{
	struct qda_iommu_device *iommu_dev = gem_obj->iommu_dev;

	/*
	 * A buffer only loses its context bank in qda_dma_free(), by which
	 * point nothing can still be packing it into a message.
	 */
	if (WARN_ON_ONCE(!iommu_dev))
		return gem_obj->dma_addr;

	return gem_obj->dma_addr + qda_soc_sid_offset(iommu_dev->soc_data, iommu_dev->sid);
}

/**
 * qda_dma_alloc() - Allocate a buffer from a context bank
 * @iommu_dev: Context bank to allocate from
 * @gem_obj: GEM object to back with the allocation
 * @size: Size to allocate in bytes
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_dma_alloc(struct qda_iommu_device *iommu_dev,
		  struct qda_gem_obj *gem_obj, size_t size)
{
	dma_addr_t dma_addr;
	void *virt;

	virt = dma_alloc_coherent(iommu_dev->dev, size, &dma_addr, GFP_KERNEL);
	if (!virt)
		return -ENOMEM;

	gem_obj->virt = virt;
	gem_obj->dma_addr = dma_addr;
	gem_obj->iommu_dev = iommu_dev;

	/*
	 * The buffer keeps the context bank, and the bank's device, alive for
	 * as long as it exists: the bank is not reusable while the buffer can
	 * still be named in its address space, and the device is needed to
	 * free the allocation.
	 */
	qda_iommu_device_get_buffer(iommu_dev);

	return 0;
}

/**
 * qda_dma_free() - Release a buffer back to its context bank
 * @gem_obj: GEM object to free
 */
void qda_dma_free(struct qda_gem_obj *gem_obj)
{
	struct qda_iommu_device *iommu_dev = gem_obj->iommu_dev;

	dma_free_coherent(iommu_dev->dev, gem_obj->size, gem_obj->virt, gem_obj->dma_addr);

	gem_obj->virt = NULL;
	gem_obj->dma_addr = 0;
	gem_obj->iommu_dev = NULL;

	qda_iommu_device_put_buffer(iommu_dev);
}

/**
 * qda_dma_mmap() - Map a buffer into user space
 * @gem_obj: GEM object to map
 * @vma: Virtual memory area to map into
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_dma_mmap(struct qda_gem_obj *gem_obj, struct vm_area_struct *vma)
{
	return dma_mmap_coherent(gem_obj->iommu_dev->dev, vma, gem_obj->virt,
				 gem_obj->dma_addr, gem_obj->size);
}

/**
 * qda_dma_get_sgtable() - Describe a buffer's pages for an importer
 * @gem_obj: GEM object to describe
 * @sgt: Table to fill in; the caller frees it with sg_free_table()
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_dma_get_sgtable(struct qda_gem_obj *gem_obj, struct sg_table *sgt)
{
	return dma_get_sgtable(gem_obj->iommu_dev->dev, sgt, gem_obj->virt,
			       gem_obj->dma_addr, gem_obj->size);
}
