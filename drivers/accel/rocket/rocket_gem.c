// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */

#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <drm/drm_timeout.h>
#include <drm/rocket_accel.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/pagemap.h>

#include "rocket_drv.h"
#include "rocket_gem.h"

static void rocket_gem_bo_free(struct drm_gem_object *obj)
{
	struct rocket_gem_object *bo = to_rocket_bo(obj);
	struct rocket_device *rdev = to_rocket_device(obj->dev);
	struct rocket_vm *vm = bo->vm;
	size_t unmapped;

	drm_WARN_ON(obj->dev, refcount_read(&bo->base.pages_use_count) > 1);

	/*
	 * create_bo error paths free the object through here with only part
	 * of the setup done: skip the unmap when the IOMMU map never
	 * happened (bo->size is only set after a successful map) and the
	 * drm_mm removal when the node was never inserted.
	 */
	if (vm) {
		if (bo->size) {
			/* Don't unmap while a core reset is asserting the
			 * AHB/AXI lines.
			 */
			scoped_guard(mutex, &rdev->reset_lock) {
				unmapped = iommu_unmap(vm->domain, bo->mm.start,
						       bo->size);
			}
			drm_WARN_ON(obj->dev, unmapped != bo->size);
		}

		if (bo->mm.mm) {
			mutex_lock(&vm->lock);
			drm_mm_remove_node(&bo->mm);
			mutex_unlock(&vm->lock);
		}

		rocket_vm_put(vm);
		bo->vm = NULL;
	}

	drm_gem_shmem_free(&bo->base);
}

static const struct drm_gem_object_funcs rocket_gem_funcs = {
	.free = rocket_gem_bo_free,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = drm_gem_shmem_object_mmap,
	.vm_ops = &drm_gem_shmem_vm_ops,
};

struct drm_gem_object *rocket_gem_create_object(struct drm_device *dev, size_t size)
{
	struct rocket_gem_object *obj;

	obj = kzalloc_obj(*obj);
	if (!obj)
		return ERR_PTR(-ENOMEM);

	obj->base.base.funcs = &rocket_gem_funcs;

	return &obj->base.base;
}

int rocket_ioctl_create_bo(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct rocket_file_priv *rocket_priv = file->driver_priv;
	struct drm_rocket_create_bo *args = data;
	struct drm_gem_shmem_object *shmem_obj;
	struct rocket_gem_object *rkt_obj;
	struct drm_gem_object *gem_obj;
	struct rocket_vm *vm;
	struct rocket_device *rdev = to_rocket_device(dev);
	struct sg_table *sgt;
	unsigned int i;
	int ret;

	/*
	 * Fail fast while a reset is pending on any core, before allocating
	 * and faulting in the shmem pages (they would be discarded on the
	 * -EAGAIN retry anyway).  The definitive check is below, under the
	 * reset lock together with the map.
	 */
	scoped_guard(mutex, &rdev->reset_lock) {
		for (i = 0; i < rdev->max_cores; i++) {
			if (atomic_read(&rdev->cores[i].reset.pending))
				return -EAGAIN;
		}
	}

	shmem_obj = drm_gem_shmem_create(dev, args->size);
	if (IS_ERR(shmem_obj))
		return PTR_ERR(shmem_obj);

	/*
	 * On SoCs whose NPU AXI master is 32-bit (dma_bits <= 32), the
	 * physical pages backing a GEM buffer must stay below 4 GiB:
	 * the NPU fetches them through the IOMMU and truncates addresses
	 * above 4 GiB.  Constrain the shmem allocation before the pages
	 * are faulted in by drm_gem_shmem_get_pages_sgt() below.  Use the
	 * soc_data cached in the DRM device (refcounted, alive while any
	 * fd is open).  The cores array is drmm-allocated for the same reason,
	 * so the reset-pending check below is also safe against unbind.
	 * Without CONFIG_ZONE_DMA32, GFP_DMA32 maps to ZONE_NORMAL and pages
	 * can land above 4 GiB, which drm_gem_get_pages() BUG_ONs on when
	 * faulting them in; fall back to GFP_DMA when only ZONE_DMA exists,
	 * and fail with -ENOMEM when there is no low-memory zone at all.
	 */
	if (rdev->soc_data->dma_bits <= 32 &&
	    totalram_pages() > (1ULL << (32 - PAGE_SHIFT))) {
		struct address_space *mapping = shmem_obj->base.filp->f_mapping;
		gfp_t mask = mapping_gfp_mask(mapping);

		if (IS_ENABLED(CONFIG_ZONE_DMA32))
			mask = (mask & ~(__GFP_DMA | __GFP_DMA32 | __GFP_HIGHMEM)) | GFP_DMA32;
		else if (IS_ENABLED(CONFIG_ZONE_DMA))
			mask = (mask & ~(__GFP_DMA | __GFP_DMA32 | __GFP_HIGHMEM)) | GFP_DMA;
		else {
			/* No low-memory zone, but RAM can exceed 4 GiB. */
			drm_gem_object_put(&shmem_obj->base);
			return -ENOMEM;
		}

		mapping_set_gfp_mask(mapping, mask);
	}

	gem_obj = &shmem_obj->base;
	rkt_obj = to_rocket_bo(gem_obj);

	vm = rocket_vm_get(rocket_priv);
	rkt_obj->vm = vm;
	rkt_obj->size = 0; /* set only after a successful IOMMU map */
	rkt_obj->offset = 0;

	sgt = drm_gem_shmem_get_pages_sgt(shmem_obj);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto err;
	}

	mutex_lock(&vm->lock);
	ret = drm_mm_insert_node_generic(&vm->mm, &rkt_obj->mm,
					 args->size, PAGE_SIZE,
					 0, 0);
	mutex_unlock(&vm->lock);
	if (ret)
		goto err;

	/*
	 * Don't program the IOMMU while a core reset is in progress:
	 * rocket_core_reset() asserts the AHB/AXI lines and concurrent IOMMU
	 * MMIO can be lost.  Hold the reset lock across the check and the map
	 * so the reset cannot start in between; fail with -EAGAIN so
	 * userspace retries.
	 */
	scoped_guard(mutex, &rdev->reset_lock) {
		for (i = 0; i < rdev->max_cores; i++) {
			if (atomic_read(&rdev->cores[i].reset.pending)) {
				ret = -EAGAIN;
				goto err;
			}
		}

		ret = iommu_map_sgtable(vm->domain,
					rkt_obj->mm.start,
					shmem_obj->sgt,
					IOMMU_READ | IOMMU_WRITE);
	}
	if (ret < 0 || ret < args->size) {
		drm_err(dev, "failed to map buffer: size=%d request_size=%u\n",
			ret, args->size);
		ret = -ENOMEM;
		goto err;
	}

	/* iommu_map_sgtable might have aligned the size */
	rkt_obj->size = ret;
	args->offset = drm_vma_node_offset_addr(&gem_obj->vma_node);
	args->dma_address = rkt_obj->mm.start;

	ret = drm_gem_handle_create(file, gem_obj, &args->handle);
	if (ret)
		goto err;

	drm_gem_object_put(gem_obj);

	return 0;

err:
	/*
	 * Free through the gem release path only: rocket_gem_bo_free()
	 * undoes the IOMMU map, the drm_mm node and the VM reference, each
	 * exactly once and only if it actually happened.  Doing any of that
	 * here as well would double-put the VM and dereference bo->vm after
	 * NULLing it (NULL pointer dereference in rocket_gem_bo_free).
	 */
	drm_gem_object_put(gem_obj);

	return ret;
}

int rocket_ioctl_prep_bo(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_rocket_prep_bo *args = data;
	unsigned long timeout = drm_timeout_abs_to_jiffies(args->timeout_ns);
	struct drm_gem_object *gem_obj;
	struct drm_gem_shmem_object *shmem_obj;
	long ret = 0;

	if (args->reserved != 0) {
		drm_dbg(dev, "Reserved field in drm_rocket_prep_bo struct should be 0.\n");
		return -EINVAL;
	}

	gem_obj = drm_gem_object_lookup(file, args->handle);
	if (!gem_obj)
		return -ENOENT;

	ret = dma_resv_wait_timeout(gem_obj->resv, DMA_RESV_USAGE_WRITE, true, timeout);
	if (!ret)
		ret = timeout ? -ETIMEDOUT : -EBUSY;
	else if (ret > 0)
		ret = 0;

	shmem_obj = &to_rocket_bo(gem_obj)->base;

	dma_sync_sgtable_for_cpu(dev->dev, shmem_obj->sgt, DMA_BIDIRECTIONAL);

	drm_gem_object_put(gem_obj);

	return ret;
}

int rocket_ioctl_fini_bo(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_rocket_fini_bo *args = data;
	struct drm_gem_shmem_object *shmem_obj;
	struct rocket_gem_object *rkt_obj;
	struct drm_gem_object *gem_obj;

	if (args->reserved != 0) {
		drm_dbg(dev, "Reserved field in drm_rocket_fini_bo struct should be 0.\n");
		return -EINVAL;
	}

	gem_obj = drm_gem_object_lookup(file, args->handle);
	if (!gem_obj)
		return -ENOENT;

	rkt_obj = to_rocket_bo(gem_obj);
	shmem_obj = &rkt_obj->base;

	dma_sync_sgtable_for_device(dev->dev, shmem_obj->sgt, DMA_BIDIRECTIONAL);

	drm_gem_object_put(gem_obj);

	return 0;
}
