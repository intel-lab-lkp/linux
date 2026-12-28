/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#ifndef __QDA_GEM_H__
#define __QDA_GEM_H__

#include <linux/dma-mapping.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>

struct qda_iommu_device;
struct qda_memory_manager;
struct qda_session;

/**
 * struct qda_gem_obj - A buffer the DSP can access
 */
struct qda_gem_obj {
	/** @base: DRM GEM object base; must be first member */
	struct drm_gem_object base;
	/**
	 * @iommu_dev: Context bank this buffer is mapped into. The buffer
	 * holds a counted reference on it, and through it on its device, so
	 * both outlive the buffer however the two are torn down.
	 */
	struct qda_iommu_device *iommu_dev;
	/** @virt: Kernel virtual address of the buffer */
	void *virt;
	/**
	 * @dma_addr: Plain DMA API address of the buffer. The stream ID that
	 * tells the DSP which context bank this is only gets folded in when an
	 * address is handed to it; see qda_gem_dsp_addr().
	 */
	dma_addr_t dma_addr;
	/** @size: Size of the buffer in bytes */
	size_t size;
};

/**
 * to_qda_gem_obj - Cast a drm_gem_object pointer to qda_gem_obj
 * @gem_obj: Pointer to the embedded drm_gem_object
 */
#define to_qda_gem_obj(gem_obj) container_of(gem_obj, struct qda_gem_obj, base)

struct drm_gem_object *qda_gem_create_object(struct drm_device *drm_dev,
					     struct qda_memory_manager *iommu_mgr,
					     u64 size, struct qda_session *session);
int qda_gem_create_handle(struct drm_file *file_priv, struct drm_gem_object *gem_obj, u32 *handle);

#endif /* __QDA_GEM_H__ */
