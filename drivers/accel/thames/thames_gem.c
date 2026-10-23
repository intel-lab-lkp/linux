// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2026 Texas Instruments Incorporated - https://www.ti.com/ */

#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/idr.h>
#include <linux/io-pgtable.h>
#include <linux/iommu.h>
#include <linux/minmax.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_timeout.h>
#include <drm/thames_accel.h>

#include "thames_abi.h"
#include "thames_device.h"
#include "thames_drv.h"
#include "thames_gem.h"

/*
 * References neither the buffer nor the Context: whichever goes first removes
 * it.
 */
struct thames_binding {
	struct thames_gem_object *bo;
	struct thames_file_priv *priv;
	struct drm_mm_node mm;
	struct list_head bo_link;
	struct list_head context_link;
};

static int thames_bo_flags_to_prot(u32 flags)
{
	int prot = IOMMU_READ | IOMMU_CACHE;

	if (!(flags & DRM_THAMES_BO_EXECUTABLE))
		prot |= IOMMU_NOEXEC;
	if (!(flags & (DRM_THAMES_BO_READ_ONLY | DRM_THAMES_BO_EXECUTABLE)))
		prot |= IOMMU_WRITE;

	return prot;
}

static size_t thames_pgsize(u64 addr, size_t size, size_t *count)
{
	size_t blk_offset = -addr % SZ_2M;

	if (blk_offset || size < SZ_2M) {
		*count = min_not_zero(blk_offset, size) / SZ_4K;
		return SZ_4K;
	}

	*count = size / SZ_2M;
	return SZ_2M;
}

static void thames_pgtable_unmap(struct io_pgtable_ops *ops, u64 dsp_va, u64 size)
{
	u64 offset = 0;

	while (offset < size) {
		size_t pgcount, unmapped;
		size_t pgsize = thames_pgsize(dsp_va + offset, size - offset, &pgcount);

		unmapped = ops->unmap_pages(ops, dsp_va + offset, pgsize, pgcount, NULL);
		if (WARN_ON(!unmapped))
			break;

		offset += unmapped;
	}
}

static int thames_pgtable_map(struct io_pgtable_ops *ops, u64 dsp_va, int prot,
			      phys_addr_t paddr, size_t size)
{
	size_t offset = 0;

	while (offset < size) {
		size_t pgcount, mapped = 0;
		size_t pgsize = thames_pgsize((dsp_va + offset) | (paddr + offset),
					      size - offset, &pgcount);
		int ret = ops->map_pages(ops, dsp_va + offset, paddr + offset, pgsize, pgcount,
					 prot, GFP_KERNEL, &mapped);

		if (!ret && !mapped)
			ret = -ENOMEM;
		if (ret) {
			thames_pgtable_unmap(ops, dsp_va, offset);
			return ret;
		}

		offset += mapped;
	}

	return 0;
}

static int thames_context_map(struct thames_file_priv *priv, u64 dsp_va, int prot,
			      phys_addr_t paddr, size_t size)
{
	unsigned int c;
	int ret;

	for (c = 0; c < priv->tdev->num_cores; c++) {
		ret = thames_pgtable_map(priv->pgtbl_ops[c], dsp_va, prot, paddr, size);
		if (ret) {
			while (c--)
				thames_pgtable_unmap(priv->pgtbl_ops[c], dsp_va, size);
			return ret;
		}
	}

	return 0;
}

static void thames_context_unmap(struct thames_file_priv *priv, u64 dsp_va, u64 size)
{
	unsigned int c;

	for (c = 0; c < priv->tdev->num_cores; c++)
		thames_pgtable_unmap(priv->pgtbl_ops[c], dsp_va, size);
}

struct thames_gem_object *thames_context_find_bo(struct thames_file_priv *priv, u64 start,
						 u64 end, u64 *offset)
{
	struct thames_binding *binding;
	struct thames_gem_object *bo;
	struct drm_mm_node *node;
	unsigned int i;

	guard(mutex)(&priv->mm_lock);

	node = __drm_mm_interval_first(&priv->mm, start, start);
	if (node == &priv->mm.head_node || node == &priv->first_page ||
	    node == &priv->user_region)
		return NULL;

	for (i = 0; i < THAMES_NUM_WINDOWS; i++) {
		if (node == &priv->window_nodes[i])
			return NULL;
	}

	binding = container_of(node, struct thames_binding, mm);
	bo = binding->bo;
	if (end > node->start + bo->base.base.size)
		return NULL;

	if (!kref_get_unless_zero(&bo->base.base.refcount))
		return NULL;

	*offset = start - node->start;

	return bo;
}

static struct thames_binding *thames_bo_find_binding(struct thames_gem_object *bo,
						     struct thames_file_priv *priv)
{
	struct thames_binding *binding;

	lockdep_assert_held(&priv->tdev->bindings_lock);

	list_for_each_entry(binding, &bo->bindings, bo_link) {
		if (binding->priv == priv)
			return binding;
	}

	return NULL;
}

u64 thames_bo_dsp_va(struct thames_gem_object *bo, struct thames_file_priv *priv)
{
	struct thames_binding *binding;

	guard(mutex)(&priv->tdev->bindings_lock);
	binding = thames_bo_find_binding(bo, priv);

	return binding ? binding->mm.start : 0;
}

/* Cyclic, so a freed ASID is not handed out again at once. */
static int thames_asid_alloc(struct thames_device *tdev)
{
	u32 max = BIT(tdev->caps.asid_bits) - 1;
	int asid = -ENOSPC;

	guard(mutex)(&tdev->asid_lock);

	if (tdev->asid_next <= max)
		asid = ida_alloc_range(&tdev->asid_ida, tdev->asid_next, max, GFP_KERNEL);
	if (asid == -ENOSPC)
		asid = ida_alloc_range(&tdev->asid_ida, 1, max, GFP_KERNEL);
	if (asid < 0)
		return asid;

	tdev->asid_next = asid + 1;

	return asid;
}

/*
 * The device has no IOMMU, so a DMA address is the physical address the page
 * tables hold.  The firmware programs a MAIR with these attribute indexes,
 * which the page table entries must use; this word is what io-pgtable-arm
 * expects, its cacheable attribute 0xff where the firmware's is 0x7d.
 */
#define THAMES_PGTABLE_MAIR_LOW	0xf404ff44u

static void thames_context_pgtable_fini(struct thames_file_priv *priv)
{
	unsigned int c;

	for (c = 0; c < THAMES_MAX_CORES; c++) {
		if (priv->pgtbl_ops[c])
			free_io_pgtable_ops(priv->pgtbl_ops[c]);
		priv->pgtbl_ops[c] = NULL;
	}
}

/*
 * Also for offline cores, so a core a reset brings back finds its page table.
 */
static int thames_context_pgtable_init(struct thames_file_priv *priv)
{
	struct thames_device *tdev = priv->tdev;
	unsigned int c;

	for (c = 0; c < tdev->num_cores; c++) {
		struct io_pgtable_cfg cfg = {
			.pgsize_bitmap = SZ_4K | SZ_2M,
			.ias = 48,
			.oas = 40,
			.coherent_walk = false,
			.iommu_dev = tdev->ddev.dev,
		};
		struct io_pgtable *iop;

		priv->pgtbl_ops[c] = alloc_io_pgtable_ops(ARM_64_LPAE_S1, &cfg, priv);
		if (!priv->pgtbl_ops[c])
			return -ENOMEM;

		iop = io_pgtable_ops_to_pgtable(priv->pgtbl_ops[c]);
		if (WARN_ON((iop->cfg.arm_lpae_s1_cfg.mair & 0xffffffffU) !=
			    THAMES_PGTABLE_MAIR_LOW))
			return -EINVAL;

		priv->page_table_base[c] = iop->cfg.arm_lpae_s1_cfg.ttbr;
	}

	return 0;
}

static struct thames_context_entry *thames_context_entry(struct thames_core *core,
							 struct thames_file_priv *priv)
{
	return &core->ipc->context_table[priv->context_id];
}

/*
 * Offline cores included: a reset brings a core back to the entries in its IPC
 * memory.
 */
#define for_each_core(tdev, core) \
	for ((core) = (tdev)->cores; (core) < (tdev)->cores + (tdev)->num_cores; (core)++)

static int thames_context_map_core_regions(struct thames_file_priv *priv)
{
	struct thames_device *tdev = priv->tdev;
	unsigned int c, i;
	int ret;

	for (c = 0; c < tdev->num_cores; c++) {
		const struct thames_core *core = &tdev->cores[c];

		for (i = 0; i < THAMES_NUM_WINDOWS; i++) {
			const struct resource *window = thames_core_window(core, i);
			int prot = IOMMU_READ | IOMMU_WRITE | IOMMU_NOEXEC;
			phys_addr_t paddr = window->start;
			u64 size = resource_size(window);

			if (i == THAMES_WINDOW_DRU) {
				prot |= IOMMU_MMIO;
				paddr += (u64)core->dru_kernel_channel_first *
					 tdev->caps.dru_channel_stride;
				size = tdev->caps.window_sizes[THAMES_WINDOW_DRU];
			} else {
				prot |= IOMMU_CACHE;
			}

			ret = thames_pgtable_map(priv->pgtbl_ops[c], thames_window_va(tdev, i),
						 prot, paddr, size);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static const struct drm_gem_object_funcs thames_gem_funcs;
static const struct drm_gem_object_funcs thames_gem_shmem_funcs;

/*
 * The allocator zeroes through the cache: clean it before the DSP can reach the
 * memory, so no dirty line is written back over the DSP's data later.
 */
static struct drm_gem_dma_object *thames_gem_create(struct drm_device *ddev, size_t size)
{
	struct device *dev = drm_dev_dma_dev(ddev);
	struct thames_gem_object *bo;
	struct drm_gem_object *obj;
	size_t offset = 0;
	int ret;

	size = PAGE_ALIGN(size);

	bo = kzalloc_obj(*bo, GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&bo->bindings);
	obj = &bo->base.base;
	obj->funcs = &thames_gem_funcs;
	bo->base.map_noncoherent = true;

	ret = drm_gem_object_init(ddev, obj, size);
	if (ret) {
		kfree(bo);
		return ERR_PTR(ret);
	}

	ret = drm_gem_create_mmap_offset(obj);
	if (ret)
		goto err_put;

	bo->alloc_size = size >= SZ_2M ? size + SZ_2M - PAGE_SIZE : size;
	bo->alloc_vaddr = dma_alloc_noncoherent(dev, bo->alloc_size, &bo->alloc_dma,
						DMA_TO_DEVICE, GFP_KERNEL | __GFP_NOWARN);
	if (!bo->alloc_vaddr) {
		ret = -ENOMEM;
		goto err_put;
	}

	if (size >= SZ_2M)
		offset = ALIGN(bo->alloc_dma, SZ_2M) - bo->alloc_dma;

	bo->base.vaddr = bo->alloc_vaddr + offset;
	bo->base.dma_addr = bo->alloc_dma + offset;

	dma_sync_single_for_device(dev, bo->alloc_dma, bo->alloc_size, DMA_TO_DEVICE);

	return &bo->base;

err_put:
	drm_gem_object_put(obj);
	return ERR_PTR(ret);
}

/*
 * The DSP reaches these pages only through the page tables, never by a DRU
 * transfer.
 */
static struct thames_gem_object *thames_gem_create_shmem(struct drm_device *ddev, size_t size)
{
	struct thames_gem_object *bo;
	struct sg_table *sgt;
	int ret;

	bo = kzalloc_obj(*bo, GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&bo->bindings);
	bo->shmem.base.funcs = &thames_gem_shmem_funcs;

	ret = drm_gem_shmem_init(ddev, &bo->shmem, PAGE_ALIGN(size));
	if (ret) {
		kfree(bo);
		return ERR_PTR(ret);
	}

	sgt = drm_gem_shmem_get_pages_sgt(&bo->shmem);
	if (IS_ERR(sgt)) {
		drm_gem_object_put(&bo->shmem.base);
		return ERR_CAST(sgt);
	}

	return bo;
}

static struct drm_gem_dma_object *thames_context_alloc_user_pages(struct thames_file_priv *priv,
								  u64 dsp_va, size_t size)
{
	int prot = IOMMU_READ | IOMMU_WRITE | IOMMU_NOEXEC | IOMMU_CACHE;
	struct drm_gem_dma_object *dma_obj;
	int ret;

	dma_obj = thames_gem_create(&priv->tdev->ddev, size);
	if (IS_ERR(dma_obj))
		return dma_obj;

	ret = thames_context_map(priv, dsp_va, prot, dma_obj->dma_addr, dma_obj->base.size);
	if (ret) {
		drm_gem_object_put(&dma_obj->base);
		return ERR_PTR(ret);
	}

	return dma_obj;
}

static int thames_context_map_user_pages(struct thames_file_priv *priv)
{
	struct drm_gem_dma_object *dma_obj;

	dma_obj = thames_context_alloc_user_pages(priv, THAMES_USER_STACK_BASE,
						  THAMES_USER_STACK_SIZE);
	if (IS_ERR(dma_obj))
		return PTR_ERR(dma_obj);
	priv->user_stack = dma_obj;

	dma_obj = thames_context_alloc_user_pages(priv, THAMES_USER_SAVE_AREA_BASE,
						  THAMES_USER_SAVE_AREA_SIZE);
	if (IS_ERR(dma_obj))
		return PTR_ERR(dma_obj);
	priv->save_area = dma_obj;

	return 0;
}

/* Only after the page tables are freed, so none maps a page given back. */
static void thames_context_free_user_pages(struct thames_file_priv *priv)
{
	if (priv->save_area)
		drm_gem_object_put(&priv->save_area->base);
	if (priv->user_stack)
		drm_gem_object_put(&priv->user_stack->base);
	priv->save_area = NULL;
	priv->user_stack = NULL;
}

/* Every core's entry: a removed mapping may still sit in either core's TLB. */
static void thames_context_bump_generation(struct thames_file_priv *priv)
{
	u64 generation = atomic64_inc_return(&priv->tdev->mapping_generation);
	struct thames_core *core;
	int idx;

	if (!drm_dev_enter(&priv->tdev->ddev, &idx))
		return;

	for_each_core(priv->tdev, core)
		WRITE_ONCE(thames_context_entry(core, priv)->mapping_generation, generation);
	/* Order the generation before the next submission. */
	wmb();

	drm_dev_exit(idx);
}

static void thames_context_write_entry(struct thames_file_priv *priv)
{
	struct thames_core *core;

	for_each_core(priv->tdev, core) {
		struct thames_context_entry *entry = thames_context_entry(core, priv);

		entry->page_table_base = priv->page_table_base[core->index];
		entry->asid = priv->asid;
	}
	thames_context_bump_generation(priv);
}

/*
 * A new generation, so the restarted firmware invalidates its TLB whatever it
 * remembers.
 */
void thames_context_rewrite_entries(struct thames_core *core)
{
	struct thames_device *tdev = core->tdev;
	struct thames_file_priv *priv;

	guard(mutex)(&tdev->contexts_lock);

	list_for_each_entry(priv, &tdev->contexts, context_node) {
		struct thames_context_entry *entry = thames_context_entry(core, priv);

		entry->page_table_base = priv->page_table_base[core->index];
		entry->asid = priv->asid;
		thames_context_bump_generation(priv);
	}
}

/* Offline cores too: their entry would otherwise name a freed page table. */
static void thames_context_clear_entry(struct thames_file_priv *priv)
{
	struct thames_core *core;
	int idx;

	if (!drm_dev_enter(&priv->tdev->ddev, &idx))
		return;

	for_each_core(priv->tdev, core)
		memset(thames_context_entry(core, priv), 0, sizeof(struct thames_context_entry));
	/* Order the cleared entry before the id is freed. */
	wmb();

	drm_dev_exit(idx);
}

#define THAMES_DSP_VA_SIZE (1ULL << 47)

static int thames_context_reserve(struct thames_file_priv *priv, struct drm_mm_node *node,
				  u64 start, u64 size)
{
	node->start = start;
	node->size = size;

	return drm_mm_reserve_node(&priv->mm, node);
}

void thames_context_va_fini(struct thames_file_priv *priv)
{
	unsigned int i;

	for (i = 0; i < THAMES_NUM_WINDOWS; i++) {
		if (drm_mm_node_allocated(&priv->window_nodes[i]))
			drm_mm_remove_node(&priv->window_nodes[i]);
	}
	if (drm_mm_node_allocated(&priv->user_region))
		drm_mm_remove_node(&priv->user_region);
	if (drm_mm_node_allocated(&priv->first_page))
		drm_mm_remove_node(&priv->first_page);

	drm_mm_takedown(&priv->mm);
}

static int thames_context_va_init(struct thames_file_priv *priv)
{
	struct thames_device *tdev = priv->tdev;
	unsigned int i;
	int ret;

	drm_mm_init(&priv->mm, 0, THAMES_DSP_VA_SIZE);

	ret = thames_context_reserve(priv, &priv->first_page, 0, PAGE_SIZE);
	if (ret)
		goto err_fini;

	ret = thames_context_reserve(priv, &priv->user_region, THAMES_USER_REGION_BASE,
				     THAMES_USER_REGION_SIZE);
	if (ret)
		goto err_fini;

	for (i = 0; i < THAMES_NUM_WINDOWS; i++) {
		ret = thames_context_reserve(priv, &priv->window_nodes[i],
					     thames_window_va(tdev, i),
					     resource_size(thames_core_window(&tdev->cores[0], i)));
		if (ret)
			goto err_fini;
	}

	return 0;

err_fini:
	thames_context_va_fini(priv);
	return ret;
}

int thames_context_create(struct thames_file_priv *priv)
{
	struct thames_device *tdev = priv->tdev;
	int ret, asid;

	ret = ida_alloc_range(&tdev->ctx_ida, 1, THAMES_MAX_CONTEXTS - 1, GFP_KERNEL);
	if (ret < 0)
		return ret;

	priv->context_id = ret;
	priv->context_serial = atomic64_inc_return(&tdev->last_context_serial);
	INIT_LIST_HEAD(&priv->bindings);

	ret = thames_context_va_init(priv);
	if (ret)
		goto err_free_id;

	ret = thames_context_pgtable_init(priv);
	if (ret)
		goto err_free_pgtable;

	ret = thames_context_map_core_regions(priv);
	if (ret)
		goto err_free_pgtable;

	ret = thames_context_map_user_pages(priv);
	if (ret)
		goto err_free_pgtable;

	asid = thames_asid_alloc(tdev);
	if (asid < 0) {
		ret = asid;
		goto err_free_pgtable;
	}
	priv->asid = asid;
	dev_dbg(tdev->ddev.dev, "Context %u: ASID %d\n", priv->context_id, asid);

	thames_context_write_entry(priv);

	scoped_guard(mutex, &tdev->contexts_lock)
		list_add_tail(&priv->context_node, &tdev->contexts);

	return 0;

err_free_pgtable:
	thames_context_pgtable_fini(priv);
	thames_context_free_user_pages(priv);
	thames_context_va_fini(priv);
err_free_id:
	ida_free(&tdev->ctx_ida, priv->context_id);
	return ret;
}

static void thames_binding_remove(struct thames_binding *binding)
{
	struct thames_file_priv *priv = binding->priv;

	lockdep_assert_held(&priv->tdev->bindings_lock);

	thames_context_unmap(priv, binding->mm.start, binding->mm.size);
	thames_context_bump_generation(priv);

	scoped_guard(mutex, &priv->mm_lock)
		drm_mm_remove_node(&binding->mm);

	list_del(&binding->bo_link);
	list_del(&binding->context_link);
	kfree(binding);
}

void thames_context_destroy(struct thames_file_priv *priv)
{
	struct thames_device *tdev = priv->tdev;
	struct thames_binding *binding, *tmp;

	/*
	 * The Context goes after its last pushed Job completed, so no Job runs
	 * on mappings removed here.
	 */
	scoped_guard(mutex, &tdev->bindings_lock) {
		list_for_each_entry_safe(binding, tmp, &priv->bindings, context_link)
			thames_binding_remove(binding);
	}

	scoped_guard(mutex, &tdev->contexts_lock)
		list_del(&priv->context_node);

	thames_context_clear_entry(priv);

	thames_context_pgtable_fini(priv);
	thames_context_free_user_pages(priv);
	ida_free(&tdev->asid_ida, priv->asid);
	ida_free(&tdev->ctx_ida, priv->context_id);

	dev_dbg(tdev->ddev.dev, "Context %u: destroyed, ASID %u back in the pool\n",
		priv->context_id, priv->asid);
}

static int thames_context_map_sgt(struct thames_file_priv *priv, u64 dsp_va, int prot,
				  struct sg_table *sgt)
{
	struct scatterlist *sg;
	u64 offset = 0;
	unsigned int i;
	int ret;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		ret = thames_context_map(priv, dsp_va + offset, prot, sg_dma_address(sg),
					 sg_dma_len(sg));
		if (ret) {
			thames_context_unmap(priv, dsp_va, offset);
			return ret;
		}

		offset += sg_dma_len(sg);
	}

	return 0;
}

static int thames_bo_bind(struct thames_file_priv *priv, struct thames_gem_object *bo,
			  u64 dsp_va)
{
	size_t size = bo->base.base.size;
	int prot = thames_bo_flags_to_prot(bo->flags);
	struct thames_binding *binding;
	int ret;

	if (!IS_ALIGNED(dsp_va, PAGE_SIZE))
		return -EINVAL;

	if (dsp_va < THAMES_BIND_VA_START || dsp_va > THAMES_BIND_VA_END ||
	    size > THAMES_BIND_VA_END - dsp_va)
		return -EINVAL;

	binding = kzalloc_obj(*binding);
	if (!binding)
		return -ENOMEM;

	binding->bo = bo;
	binding->priv = priv;
	binding->mm.start = dsp_va;
	binding->mm.size = size;

	ret = mutex_lock_interruptible(&priv->tdev->bindings_lock);
	if (ret)
		goto err_free;

	if (thames_bo_find_binding(bo, priv)) {
		ret = -EBUSY;
		goto err_unlock;
	}

	scoped_guard(mutex, &priv->mm_lock)
		ret = drm_mm_reserve_node(&priv->mm, &binding->mm);
	if (ret)
		goto err_unlock;

	if (bo->flags & DRM_THAMES_BO_CONTIGUOUS)
		ret = thames_context_map(priv, dsp_va, prot, bo->base.dma_addr, size);
	else
		ret = thames_context_map_sgt(priv, dsp_va, prot, bo->shmem.sgt);
	if (ret) {
		scoped_guard(mutex, &priv->mm_lock)
			drm_mm_remove_node(&binding->mm);
		goto err_unlock;
	}

	list_add_tail(&binding->bo_link, &bo->bindings);
	list_add_tail(&binding->context_link, &priv->bindings);
	mutex_unlock(&priv->tdev->bindings_lock);

	return 0;

err_unlock:
	mutex_unlock(&priv->tdev->bindings_lock);
err_free:
	kfree(binding);
	return ret;
}

static int thames_bo_unbind(struct thames_file_priv *priv, struct thames_gem_object *bo)
{
	struct thames_binding *binding;
	int ret;

	ret = mutex_lock_interruptible(&priv->tdev->bindings_lock);
	if (ret)
		return ret;

	binding = thames_bo_find_binding(bo, priv);
	if (binding)
		thames_binding_remove(binding);
	else
		ret = -EINVAL;

	mutex_unlock(&priv->tdev->bindings_lock);
	return ret;
}

static void thames_bo_unmap_from_device(struct thames_gem_object *bo)
{
	struct thames_device *tdev = to_thames_device(bo->base.base.dev);
	struct thames_binding *binding, *tmp;

	guard(mutex)(&tdev->bindings_lock);
	list_for_each_entry_safe(binding, tmp, &bo->bindings, bo_link)
		thames_binding_remove(binding);
}

static void thames_gem_bo_free(struct drm_gem_object *obj)
{
	struct thames_gem_object *bo = to_thames_bo(obj);

	thames_bo_unmap_from_device(bo);

	if (bo->alloc_vaddr)
		dma_free_noncoherent(drm_dev_dma_dev(obj->dev), bo->alloc_size, bo->alloc_vaddr,
				     bo->alloc_dma, DMA_TO_DEVICE);

	drm_gem_free_mmap_offset(obj);
	drm_gem_object_release(obj);
	kfree(bo);
}

static void thames_gem_shmem_bo_free(struct drm_gem_object *obj)
{
	struct thames_gem_object *bo = to_thames_bo(obj);

	thames_bo_unmap_from_device(bo);

	drm_gem_free_mmap_offset(obj);
	drm_gem_shmem_free(&bo->shmem);
}

/*
 * Installed dirty and writable: the A53s have no hardware dirty-bit management,
 * so every first write would fault.
 */
static int thames_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(obj);
	pgprot_t prot;
	int ret;

	vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
	vm_flags_mod(vma, VM_DONTDUMP | VM_DONTEXPAND, VM_PFNMAP);

	prot = vm_get_page_prot(vma->vm_flags);
	if (vma->vm_flags & VM_WRITE)
		prot = pte_pgprot(pte_mkdirty(pte_mkwrite_novma(pfn_pte(0, prot))));
	vma->vm_page_prot = prot;

	ret = dma_mmap_pages(drm_dev_dma_dev(obj->dev), vma, vma->vm_end - vma->vm_start,
			     virt_to_page(dma_obj->vaddr));
	if (ret)
		drm_gem_vm_close(vma);

	return ret;
}

/*
 * Every page installed now, dirty and writable: they are pinned for the
 * object's life, and the helper would take two faults on each.
 */
static int thames_gem_shmem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct thames_gem_object *bo = to_thames_bo(obj);
	unsigned long addr = vma->vm_start;
	struct scatterlist *sg;
	pgprot_t prot;
	unsigned int i;
	int ret;

	if (vma_is_cow_mapping(vma))
		return -EINVAL;

	vm_flags_set(vma, VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

	prot = vm_get_page_prot(vma->vm_flags);
	if (vma->vm_flags & VM_WRITE)
		prot = pte_pgprot(pte_mkdirty(pte_mkwrite_novma(pfn_pte(0, prot))));
	vma->vm_page_prot = prot;

	for_each_sgtable_sg(bo->shmem.sgt, sg, i) {
		unsigned long len = min_t(unsigned long, sg->length, vma->vm_end - addr);

		ret = remap_pfn_range(vma, addr, page_to_pfn(sg_page(sg)), len, prot);
		if (ret)
			return ret;

		addr += len;
		if (addr == vma->vm_end)
			break;
	}

	return 0;
}

/* Only the GEM reference: the pages are pinned for the object's life. */
static const struct vm_operations_struct thames_gem_shmem_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static const struct drm_gem_object_funcs thames_gem_funcs = {
	.free = thames_gem_bo_free,
	.print_info = drm_gem_dma_object_print_info,
	.get_sg_table = drm_gem_dma_object_get_sg_table,
	.vmap = drm_gem_dma_object_vmap,
	.mmap = thames_gem_mmap,
	.vm_ops = &drm_gem_dma_vm_ops,
};

static const struct drm_gem_object_funcs thames_gem_shmem_funcs = {
	.free = thames_gem_shmem_bo_free,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = thames_gem_shmem_mmap,
	.vm_ops = &thames_gem_shmem_vm_ops,
};

int thames_ioctl_bo_create(struct drm_device *ddev, void *data, struct drm_file *file)
{
	struct drm_thames_bo_create *args = data;
	struct thames_gem_object *bo;
	struct drm_gem_dma_object *mem;
	int ret;

	if (args->handle)
		return -EINVAL;

	if (!args->size)
		return -EINVAL;

	if (args->flags & ~(DRM_THAMES_BO_READ_ONLY | DRM_THAMES_BO_EXECUTABLE |
			    DRM_THAMES_BO_CONTIGUOUS))
		return -EINVAL;

	if (args->flags & DRM_THAMES_BO_CONTIGUOUS) {
		mem = thames_gem_create(ddev, args->size);
		if (IS_ERR(mem))
			return PTR_ERR(mem);
		bo = to_thames_bo(&mem->base);
	} else {
		bo = thames_gem_create_shmem(ddev, args->size);
		if (IS_ERR(bo))
			return PTR_ERR(bo);
	}

	bo->flags = args->flags;

	ret = drm_gem_handle_create(file, &bo->base.base, &args->handle);
	drm_gem_object_put(&bo->base.base);
	if (ret) {
		dev_err(ddev->dev, "Failed to create gem handle: %d", ret);
		return ret;
	}

	args->size = bo->base.base.size;

	return 0;
}

static int thames_bind_exec_op(struct drm_file *file, const struct drm_thames_bind_op *op)
{
	struct thames_file_priv *priv = file->driver_priv;
	struct drm_gem_object *obj;
	int ret;

	if (op->flags & ~DRM_THAMES_BIND_OP_UNBIND)
		return -EINVAL;

	if ((op->flags & DRM_THAMES_BIND_OP_UNBIND) && op->dsp_va)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, op->handle);
	if (!obj)
		return -ENOENT;

	if (op->flags & DRM_THAMES_BIND_OP_UNBIND)
		ret = thames_bo_unbind(priv, to_thames_bo(obj));
	else
		ret = thames_bo_bind(priv, to_thames_bo(obj), op->dsp_va);

	drm_gem_object_put(obj);

	return ret;
}

int thames_ioctl_bo_bind(struct drm_device *ddev, void *data, struct drm_file *file)
{
	struct drm_thames_bo_bind *args = data;
	struct drm_thames_bind_op *ops;
	int ret = 0;
	u32 i;

	if (args->flags || args->pad)
		return -EINVAL;

	ops = thames_get_uobj_array(&args->ops, sizeof(*ops), sizeof(*ops));
	if (IS_ERR(ops))
		return PTR_ERR(ops);

	for (i = 0; i < args->ops.count; i++) {
		ret = thames_bind_exec_op(file, &ops[i]);
		if (ret) {
			args->ops.count = i;
			break;
		}
	}

	kvfree(ops);

	return ret;
}

int thames_ioctl_bo_mmap_offset(struct drm_device *ddev, void *data, struct drm_file *file)
{
	struct drm_thames_bo_mmap_offset *args = data;
	struct drm_gem_object *obj;

	if (args->pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	args->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);

	return 0;
}

int thames_ioctl_bo_prep(struct drm_device *ddev, void *data, struct drm_file *file)
{
	struct drm_thames_bo_prep *args = data;
	struct thames_gem_object *bo;
	struct drm_gem_object *gem_obj;
	unsigned long timeout = drm_timeout_abs_to_jiffies(args->timeout_ns);
	long ret = 0;

	if (args->reserved != 0)
		return -EINVAL;

	gem_obj = drm_gem_object_lookup(file, args->handle);
	if (!gem_obj)
		return -ENOENT;

	ret = dma_resv_wait_timeout(gem_obj->resv, DMA_RESV_USAGE_READ, true, timeout);
	if (ret == 0)
		ret = timeout ? -ETIMEDOUT : -EBUSY;
	else if (ret > 0)
		ret = 0;

	bo = to_thames_bo(gem_obj);
	if (bo->flags & DRM_THAMES_BO_CONTIGUOUS)
		dma_sync_single_for_cpu(ddev->dev, bo->base.dma_addr, gem_obj->size,
					DMA_BIDIRECTIONAL);
	else
		dma_sync_sgtable_for_cpu(ddev->dev, bo->shmem.sgt, DMA_BIDIRECTIONAL);
	/* Order the cache maintenance before the CPU reads. */
	mb();

	drm_gem_object_put(gem_obj);

	return ret;
}

int thames_ioctl_bo_fini(struct drm_device *ddev, void *data, struct drm_file *file)
{
	struct drm_thames_bo_fini *args = data;
	struct thames_gem_object *bo;
	struct drm_gem_object *gem_obj;

	if (args->reserved != 0)
		return -EINVAL;

	gem_obj = drm_gem_object_lookup(file, args->handle);
	if (!gem_obj)
		return -ENOENT;

	bo = to_thames_bo(gem_obj);
	if (bo->flags & DRM_THAMES_BO_CONTIGUOUS) {
		dma_sync_single_for_device(ddev->dev, bo->base.dma_addr, gem_obj->size,
					   DMA_BIDIRECTIONAL);
	} else {
		dma_sync_sgtable_for_device(ddev->dev, bo->shmem.sgt, DMA_BIDIRECTIONAL);
	}

	/* Order the cache maintenance before the return. */
	mb();

	drm_gem_object_put(gem_obj);

	return 0;
}
