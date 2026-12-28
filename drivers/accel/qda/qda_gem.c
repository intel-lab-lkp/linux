// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>
#include "qda_drv.h"
#include "qda_gem.h"
#include "qda_memory_dma.h"
#include "qda_memory_manager.h"

static void qda_gem_free_object(struct drm_gem_object *gem_obj)
{
	struct qda_gem_obj *qda_gem_obj = to_qda_gem_obj(gem_obj);

	/*
	 * An imported buffer only holds a mapping of memory the exporter owns,
	 * so hand the mapping back rather than freeing anything. Either way the
	 * buffer stops naming its context bank here, so its claim on the bank
	 * and on the bank's device is dropped.
	 */
	if (drm_gem_is_imported(gem_obj)) {
		struct qda_iommu_device *iommu_dev = qda_gem_obj->iommu_dev;

		drm_prime_gem_destroy(gem_obj, qda_gem_obj->sgt);
		qda_gem_obj->iommu_dev = NULL;
		qda_iommu_device_put_buffer(iommu_dev);
	} else if (qda_gem_obj->virt) {
		qda_memory_manager_free(qda_gem_obj);
	}

	drm_gem_object_release(gem_obj);
	kfree(qda_gem_obj);
}

static int qda_gem_mmap_obj(struct drm_gem_object *gem_obj, struct vm_area_struct *vma)
{
	struct qda_gem_obj *qda_gem_obj = to_qda_gem_obj(gem_obj);
	int ret;

	/* Imported buffers have to be mapped through the exporter */
	if (drm_gem_is_imported(gem_obj))
		return -EINVAL;

	/* The fake offset only identifies the object, it does not index into it */
	vma->vm_pgoff = 0;

	ret = qda_dma_mmap(qda_gem_obj, vma);
	if (ret)
		return ret;

	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

	return 0;
}

/*
 * drm_gem_mmap_obj() takes a reference on the object for the mapping and
 * leaves vm_ops to manage it: close drops it when the mapping goes away, and
 * open takes another when the VMA is split or inherited across fork. Without
 * these the reference taken on every mmap() is never released.
 */
static const struct vm_operations_struct qda_gem_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

/*
 * Lets another context bank map this buffer when a session imports the
 * dma-buf this object was exported as: see qda_gem_prime_import().
 */
static struct sg_table *qda_gem_get_sg_table(struct drm_gem_object *gem_obj)
{
	struct qda_gem_obj *qda_gem_obj = to_qda_gem_obj(gem_obj);
	struct sg_table *sgt;
	int ret;

	if (drm_gem_is_imported(gem_obj))
		return ERR_PTR(-EOPNOTSUPP);

	sgt = kzalloc_obj(*sgt);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	ret = qda_dma_get_sgtable(qda_gem_obj, sgt);
	if (ret) {
		kfree(sgt);
		return ERR_PTR(ret);
	}

	return sgt;
}

const struct drm_gem_object_funcs qda_gem_object_funcs = {
	.free = qda_gem_free_object,
	.get_sg_table = qda_gem_get_sg_table,
	.mmap = qda_gem_mmap_obj,
	.vm_ops = &qda_gem_vm_ops,
};

/**
 * qda_gem_create_object() - Allocate a buffer the DSP can access
 * @drm_dev: DRM device
 * @iommu_mgr: Memory manager to allocate from
 * @size: Requested size in bytes
 * @session: Session the buffer belongs to
 *
 * Return: The new GEM object on success, ERR_PTR on failure
 */
struct drm_gem_object *qda_gem_create_object(struct drm_device *drm_dev,
					     struct qda_memory_manager *iommu_mgr,
					     u64 size, struct qda_session *session)
{
	struct qda_gem_obj *qda_gem_obj;
	size_t aligned_size;
	int ret;

	/*
	 * Rounding up must not wrap, and the result has to be representable
	 * as the size_t the allocator takes, so that no caller is given a
	 * buffer smaller than the one it asked for.
	 */
	if (size > SIZE_MAX - (PAGE_SIZE - 1))
		return ERR_PTR(-EINVAL);

	aligned_size = PAGE_ALIGN((size_t)size);
	if (!aligned_size)
		return ERR_PTR(-EINVAL);

	qda_gem_obj = kzalloc_obj(*qda_gem_obj);
	if (!qda_gem_obj)
		return ERR_PTR(-ENOMEM);

	ret = drm_gem_object_init(drm_dev, &qda_gem_obj->base, aligned_size);
	if (ret) {
		kfree(qda_gem_obj);
		return ERR_PTR(ret);
	}

	qda_gem_obj->base.funcs = &qda_gem_object_funcs;
	qda_gem_obj->size = aligned_size;

	ret = qda_memory_manager_alloc(iommu_mgr, qda_gem_obj, session);
	if (ret) {
		drm_gem_object_release(&qda_gem_obj->base);
		kfree(qda_gem_obj);
		return ERR_PTR(ret);
	}

	return &qda_gem_obj->base;
}

/**
 * qda_gem_create_handle() - Give user space a handle to a GEM object
 * @file_priv: DRM file to install the handle in
 * @gem_obj: Object to install
 * @handle: Returned handle
 *
 * Consumes the caller's reference on @gem_obj: the handle holds one of its
 * own, so on success the object stays alive until user space closes it, and
 * on failure it is destroyed here.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_gem_create_handle(struct drm_file *file_priv, struct drm_gem_object *gem_obj, u32 *handle)
{
	int ret;

	ret = drm_gem_handle_create(file_priv, gem_obj, handle);
	drm_gem_object_put(gem_obj);

	return ret;
}
