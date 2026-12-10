// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014, The Linux Foundation. All rights reserved.
 */
#include <linux/atomic.h>
#include <linux/bsearch.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mem_encrypt.h>
#include <linux/sched.h>
#include <linux/set_memory.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/vmalloc.h>
#include <linux/pagewalk.h>

#include <asm/cacheflush.h>
#include <asm/pgtable-prot.h>
#include <asm/set_memory.h>
#include <asm/tlbflush.h>
#include <asm/kfence.h>

struct page_change_data {
	pgprot_t set_mask;
	pgprot_t clear_mask;
};

static ptval_t set_pageattr_masks(ptval_t val, struct mm_walk *walk)
{
	struct page_change_data *masks = walk->private;

	/*
	 * Some users clear and set bits which alias each other (e.g. PTE_NG and
	 * PTE_PRESENT_INVALID). It is therefore important that we always clear
	 * first then set.
	 */
	val &= ~(pgprot_val(masks->clear_mask));
	val |= (pgprot_val(masks->set_mask));

	return val;
}

static int pageattr_pud_entry(pud_t *pud, unsigned long addr,
			      unsigned long next, struct mm_walk *walk)
{
	pud_t val = pudp_get(pud);

	if (pud_leaf(val)) {
		if (WARN_ON_ONCE((next - addr) != PUD_SIZE))
			return -EINVAL;
		val = __pud(set_pageattr_masks(pud_val(val), walk));
		set_pud(pud, val);
		walk->action = ACTION_CONTINUE;
	}

	return 0;
}

static int pageattr_pmd_entry(pmd_t *pmd, unsigned long addr,
			      unsigned long next, struct mm_walk *walk)
{
	pmd_t val = pmdp_get(pmd);

	if (pmd_leaf(val)) {
		if (WARN_ON_ONCE((next - addr) != PMD_SIZE))
			return -EINVAL;
		val = __pmd(set_pageattr_masks(pmd_val(val), walk));
		set_pmd(pmd, val);
		walk->action = ACTION_CONTINUE;
	}

	return 0;
}

static int pageattr_pte_entry(pte_t *pte, unsigned long addr,
			      unsigned long next, struct mm_walk *walk)
{
	pte_t val = __ptep_get(pte);

	val = __pte(set_pageattr_masks(pte_val(val), walk));
	__set_pte(pte, val);

	return 0;
}

static const struct mm_walk_ops pageattr_ops = {
	.pud_entry	= pageattr_pud_entry,
	.pmd_entry	= pageattr_pmd_entry,
	.pte_entry	= pageattr_pte_entry,
};

bool rodata_full __ro_after_init = true;

bool can_set_direct_map(void)
{
	/*
	 * rodata_full, DEBUG_PAGEALLOC and a Realm guest all require linear
	 * map to be mapped at page granularity, so that it is possible to
	 * protect/unprotect single pages.
	 *
	 * KFENCE pool requires page-granular mapping if initialized late.
	 *
	 * Realms need to make pages shared/protected at page granularity.
	 */
	return rodata_full || debug_pagealloc_enabled() ||
		arm64_kfence_can_set_direct_map() || is_realm_world();
}

static int __init direct_map_is_ptemap_pud_entry(pud_t *pud, unsigned long addr,
						 unsigned long next,
						 struct mm_walk *walk)
{
	if (pud_leaf(pudp_get(pud)))
		return -EINVAL;

	return 0;
}

static int __init direct_map_is_ptemap_pmd_entry(pmd_t *pmd, unsigned long addr,
						 unsigned long next,
						 struct mm_walk *walk)
{
	if (pmd_leaf(pmdp_get(pmd)))
		return -EINVAL;

	return 0;
}

static int __init direct_map_is_ptemap_pte_entry(pte_t *pte, unsigned long addr,
						 unsigned long next,
						 struct mm_walk *walk)
{
	pte_t val = __ptep_get(pte);

	if (!pte_present(val) || pte_cont(val))
		return -EINVAL;

	return 0;
}

static int __init direct_map_is_ptemap_pte_hole(unsigned long addr,
						unsigned long next, int depth,
						struct mm_walk *walk)
{
	return -EINVAL;
}

static const struct mm_walk_ops direct_map_is_ptemap_ops __initconst = {
	.pud_entry	= direct_map_is_ptemap_pud_entry,
	.pmd_entry	= direct_map_is_ptemap_pmd_entry,
	.pte_entry	= direct_map_is_ptemap_pte_entry,
	.pte_hole	= direct_map_is_ptemap_pte_hole,
};

bool __init direct_map_is_ptemap(struct page *page, unsigned long numpages)
{
	unsigned long addr, end;

	if (!pfn_valid(page_to_pfn(page)) || !numpages)
		return false;

	addr = (unsigned long)page_address(page);
	end = addr + PAGE_SIZE * numpages;

	/*
	 * Called during boot before runtime linear-map splitting, so it is
	 * safe to walk the page-table lockless.
	 */
	return !walk_kernel_page_table_range_lockless(addr, end,
						      &direct_map_is_ptemap_ops,
						      NULL, NULL);
}

static int __update_range_prot(unsigned long start, unsigned long size,
			       pgprot_t set_mask, pgprot_t clear_mask)
{
	struct page_change_data data;
	int ret;

	data.set_mask = set_mask;
	data.clear_mask = clear_mask;

	lazy_mmu_mode_enable();

	/*
	 * The caller must ensure that the range we are operating on does not
	 * partially overlap a block mapping, or a cont mapping. Any such case
	 * must be eliminated by splitting the mapping.
	 */
	ret = walk_kernel_page_table_range_lockless(start, start + size,
						    &pageattr_ops, NULL, &data);
	lazy_mmu_mode_disable();

	return ret;
}

static int update_range_prot(unsigned long start, unsigned long size,
			     pgprot_t set_mask, pgprot_t clear_mask)
{
	int ret;

	ret = split_kernel_leaf_mapping(start, start + size);
	if (WARN_ON_ONCE(ret))
		return ret;

	return __update_range_prot(start, size, set_mask, clear_mask);
}

static int __change_memory_common(unsigned long start, unsigned long size,
				  pgprot_t set_mask, pgprot_t clear_mask)
{
	int ret;

	ret = update_range_prot(start, size, set_mask, clear_mask);

	/*
	 * If the memory is being switched from present-invalid to valid without
	 * changing any other bits then a TLBI isn't required as a non-valid
	 * entry cannot be cached in the TLB.
	 */
	if (pgprot_val(set_mask) != PTE_PRESENT_VALID_KERNEL ||
	    pgprot_val(clear_mask) != PTE_PRESENT_INVALID)
		flush_tlb_kernel_range(start, start + size);
	return ret;
}

static int change_memory_common(unsigned long addr, int numpages,
				pgprot_t set_mask, pgprot_t clear_mask)
{
	unsigned long start = addr;
	unsigned long size = PAGE_SIZE * numpages;
	unsigned long end = start + size;
	struct vm_struct *area;
	int ret;

	if (!PAGE_ALIGNED(addr)) {
		start &= PAGE_MASK;
		end = start + size;
		WARN_ON_ONCE(1);
	}

	/*
	 * Kernel VA mappings are always live, and splitting live section
	 * mappings into page mappings may cause TLB conflicts. This means
	 * we have to ensure that changing the permission bits of the range
	 * we are operating on does not result in such splitting.
	 *
	 * Let's restrict ourselves to mappings created by vmalloc (or vmap).
	 * Disallow VM_ALLOW_HUGE_VMAP mappings to guarantee that only page
	 * mappings are updated and splitting is never needed.
	 *
	 * So check whether the [addr, addr + size) interval is entirely
	 * covered by precisely one VM area that has the VM_ALLOC flag set.
	 */
	area = find_vm_area((void *)addr);
	if (!area ||
	    ((unsigned long)kasan_reset_tag((void *)end) >
	     (unsigned long)kasan_reset_tag(area->addr) + area->size) ||
	    ((area->flags & (VM_ALLOC | VM_ALLOW_HUGE_VMAP)) != VM_ALLOC))
		return -EINVAL;

	if (!numpages)
		return 0;

	/*
	 * If we are manipulating read-only permissions, apply the same
	 * change to the linear mapping of the pages that back this VM area.
	 */
	if (rodata_full && (pgprot_val(set_mask) == PTE_RDONLY ||
			    pgprot_val(clear_mask) == PTE_RDONLY)) {
		unsigned long idx = ((unsigned long)kasan_reset_tag((void *)start) -
				     (unsigned long)kasan_reset_tag(area->addr))
				    >> PAGE_SHIFT;
		for (; numpages; idx++, numpages--) {
			ret = __change_memory_common((u64)page_address(area->pages[idx]),
						     PAGE_SIZE, set_mask, clear_mask);
			if (ret)
				return ret;
		}
	}

	/*
	 * Get rid of potentially aliasing lazily unmapped vm areas that may
	 * have permissions set that deviate from the ones we are setting here.
	 */
	vm_unmap_aliases();

	return __change_memory_common(start, size, set_mask, clear_mask);
}

int set_memory_ro(unsigned long addr, int numpages)
{
	return change_memory_common(addr, numpages,
					__pgprot(PTE_RDONLY),
					__pgprot(PTE_WRITE));
}

int set_memory_rw(unsigned long addr, int numpages)
{
	return change_memory_common(addr, numpages,
					__pgprot(PTE_WRITE),
					__pgprot(PTE_RDONLY));
}

int set_memory_nx(unsigned long addr, int numpages)
{
	return change_memory_common(addr, numpages,
					__pgprot(PTE_PXN),
					__pgprot(PTE_MAYBE_GP));
}

int set_memory_x(unsigned long addr, int numpages)
{
	return change_memory_common(addr, numpages,
					__pgprot(PTE_MAYBE_GP),
					__pgprot(PTE_PXN));
}

int set_memory_valid(unsigned long addr, int numpages, int enable)
{
	if (enable)
		return __change_memory_common(addr, PAGE_SIZE * numpages,
					__pgprot(PTE_PRESENT_VALID_KERNEL),
					__pgprot(PTE_PRESENT_INVALID));
	else
		return __change_memory_common(addr, PAGE_SIZE * numpages,
					__pgprot(PTE_PRESENT_INVALID),
					__pgprot(PTE_PRESENT_VALID_KERNEL));
}

static int __set_direct_map_invalid_noflush(struct page *page,
					    unsigned int numpages)
{
	pgprot_t clear_mask = __pgprot(PTE_PRESENT_VALID_KERNEL);
	pgprot_t set_mask = __pgprot(PTE_PRESENT_INVALID);

	return __update_range_prot((unsigned long)page_address(page),
				   PAGE_SIZE * numpages, set_mask, clear_mask);
}

int set_direct_map_invalid_noflush(struct page *page, unsigned int numpages)
{
	unsigned long start = (unsigned long)page_address(page);
	int ret;

	if (!can_set_direct_map())
		return 0;

	ret = split_kernel_leaf_mapping(start, start + PAGE_SIZE * numpages);
	if (WARN_ON_ONCE(ret))
		return ret;

	return __set_direct_map_invalid_noflush(page, numpages);
}

static int __set_direct_map_default_noflush(struct page *page,
					    unsigned int numpages)
{
	pgprot_t set_mask = __pgprot(PTE_PRESENT_VALID_KERNEL | PTE_WRITE);
	pgprot_t clear_mask = __pgprot(PTE_PRESENT_INVALID | PTE_RDONLY);

	return __update_range_prot((unsigned long)page_address(page),
				   PAGE_SIZE * numpages, set_mask, clear_mask);
}

int set_direct_map_default_noflush(struct page *page, unsigned int numpages)
{
	unsigned long start = (unsigned long)page_address(page);
	int ret;

	if (!can_set_direct_map())
		return 0;

	ret = split_kernel_leaf_mapping(start, start + PAGE_SIZE * numpages);
	if (WARN_ON_ONCE(ret))
		return ret;

	return __set_direct_map_default_noflush(page, numpages);
}

#define DIRECT_MAP_ZAP_DISABLED	-1

struct ptemap_range {
	phys_addr_t start;
	phys_addr_t end;
};

static struct ptemap_range *ptemap_ranges __ro_after_init;
static unsigned int nr_ptemap_ranges __ro_after_init;
static atomic_t direct_map_zapped;

static int ptemap_range_cmp(const void *key, const void *elem)
{
	const struct ptemap_range *req = key;
	const struct ptemap_range *r = elem;

	if (req->start < r->start)
		return -1;
	if (req->start >= r->end)
		return 1;
	return 0;
}

static bool is_ptemap_range(struct page *page, unsigned int nr)
{
	phys_addr_t start = page_to_phys(page);
	phys_addr_t end = start + ((phys_addr_t)nr << PAGE_SHIFT);
	struct ptemap_range key = { .start = start, .end = end };
	const struct ptemap_range *r;

	r = bsearch(&key, ptemap_ranges, nr_ptemap_ranges,
		    sizeof(*ptemap_ranges), ptemap_range_cmp);
	return r && end <= r->end;
}

/**
 * zap_direct_map() - Remove a page range from the kernel direct map
 * @page:	First page of the memory region
 * @nr:		Number of pages
 *
 * Cleans and invalidates caches and removes the memory range from the kernel
 * direct map to prevent speculative CPU accesses. Must be paired with
 * restore_direct_map().
 *
 * Context: Process context. May sleep.
 * Return:
 * * 0		- Success.
 * * -EINVAL	- Invalid @page or @nr is 0.
 * * -ENODEV	- Direct map cannot be modified and no MEMBLOCK_PTEMAP regions.
 * * -EFAULT	- MEMBLOCK_PTEMAP regions exist, but [@page, @page + @nr) is
 *		  outside them.
 * * -EBUSY	- Direct map zapping is temporarily disabled (hibernation).
 */
int zap_direct_map(struct page *page, unsigned int nr)
{
	unsigned long start, end;
	bool in_ptemap;
	int ret;

	might_sleep();

	if (!page || !nr)
		return -EINVAL;

	in_ptemap = is_ptemap_range(page, nr);
	if (!in_ptemap && !can_set_direct_map())
		return nr_ptemap_ranges ? -EFAULT : -ENODEV;

	/* Provides full ordering */
	if (!atomic_add_unless(&direct_map_zapped, 1, DIRECT_MAP_ZAP_DISABLED))
		return -EBUSY;

	start = (unsigned long)page_address(page);
	end = start + ((unsigned long)nr << PAGE_SHIFT);

	/* Flush any lazy vmap TLB aliases left from a previous use */
	vm_unmap_aliases();

	dcache_clean_inval_poc(start, end);

	if (in_ptemap)
		ret = __set_direct_map_invalid_noflush(page, nr);
	else
		ret = set_direct_map_invalid_noflush(page, nr);

	if (ret) {
		atomic_dec(&direct_map_zapped);
		return ret;
	}

	flush_tlb_kernel_range(start, end);

	return 0;
}
EXPORT_SYMBOL_GPL(zap_direct_map);

/**
 * restore_direct_map() - Restore a zapped page range in the direct map
 * @page:	First page of the memory region
 * @nr:		Number of pages
 *
 * Restores the default kernel direct mapping and invalidates caches for a range
 * previously zapped with zap_direct_map().
 *
 * Context: Any context.
 */
void restore_direct_map(struct page *page, unsigned int nr)
{
	unsigned long start, end;

	if (WARN_ON_ONCE(!page || !nr))
		return;

	if (WARN_ON_ONCE(!is_ptemap_range(page, nr) && !can_set_direct_map()))
		return;

	if (WARN_ON_ONCE(__set_direct_map_default_noflush(page, nr)))
		return;

	start = (unsigned long)page_address(page);
	end = start + ((unsigned long)nr << PAGE_SHIFT);

	/*
	 * In zap_direct_map(), between dcache_clean_inval_poc() and the TLBI,
	 * CPUs still have valid cacheable mappings and can speculatively
	 * allocate clean cache lines. Invalidate them before the memory is
	 * reused.
	 */
	dcache_inval_poc(start, end);

	WARN_ON_ONCE(atomic_dec_return_release(&direct_map_zapped) < 0);
}
EXPORT_SYMBOL_GPL(restore_direct_map);

static int direct_map_pm_notify(struct notifier_block *nb,
				unsigned long mode, void *data)
{
	/* Prevent hibernation while unmapped pages may be inaccessible */
	switch (mode) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		if (atomic_cmpxchg_acquire(&direct_map_zapped, 0,
					   DIRECT_MAP_ZAP_DISABLED))
			return notifier_from_errno(-EBUSY);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		atomic_cmpxchg(&direct_map_zapped, DIRECT_MAP_ZAP_DISABLED, 0);
		break;
	}

	return NOTIFY_DONE;
}

static struct notifier_block direct_map_pm_nb = {
	.notifier_call	= direct_map_pm_notify,
};

static int __init zap_direct_map_init_ranges(void)
{
	struct memblock_region *r;
	unsigned int nr = 0;

	for_each_mem_region(r) {
		if (memblock_is_ptemap(r))
			nr++;
	}

	if (!nr)
		return 0;

	ptemap_ranges = kzalloc_objs(*ptemap_ranges, nr);
	if (!ptemap_ranges)
		return -ENOMEM;

	for_each_mem_region(r) {
		phys_addr_t start, end;

		if (!memblock_is_ptemap(r))
			continue;

		start = PAGE_ALIGN(r->base);
		end = PAGE_ALIGN_DOWN(r->base + r->size);
		if (start >= end)
			continue;

		if (!direct_map_is_ptemap(phys_to_page(start),
					  (end - start) >> PAGE_SHIFT)) {
			pr_warn("direct_map: ignoring %pa..%pa: not PTE-mapped\n",
				&start, &end);
			continue;
		}

		if (nr_ptemap_ranges &&
		    ptemap_ranges[nr_ptemap_ranges - 1].end == start) {
			ptemap_ranges[nr_ptemap_ranges - 1].end = end;
		} else {
			ptemap_ranges[nr_ptemap_ranges].start = start;
			ptemap_ranges[nr_ptemap_ranges].end = end;
			nr_ptemap_ranges++;
		}
	}

	if (!nr_ptemap_ranges) {
		kfree(ptemap_ranges);
		ptemap_ranges = NULL;
	}

	return 0;
}

static int __init zap_direct_map_init(void)
{
	int ret;

	ret = zap_direct_map_init_ranges();
	if (ret)
		pr_warn("direct_map: failed to initialize PTEMAP ranges: %d\n",
			ret);

	register_pm_notifier(&direct_map_pm_nb);

	return 0;
}
early_initcall(zap_direct_map_init);

int __set_memory_enc_dec(unsigned long addr, int numpages, bool encrypt)
{
	unsigned long set_prot = 0, clear_prot = 0;
	phys_addr_t start, end;
	int ret;

	if (!is_realm_world())
		return 0;

	if (!__is_lm_address(addr))
		return -EINVAL;

	start = __virt_to_phys(addr);
	end = start + numpages * PAGE_SIZE;

	if (encrypt)
		clear_prot = PROT_NS_SHARED;
	else
		set_prot = PROT_NS_SHARED;

	/*
	 * Break the mapping before we make any changes to avoid stale TLB
	 * entries or Synchronous External Aborts caused by RIPAS_EMPTY
	 */
	ret = __change_memory_common(addr, PAGE_SIZE * numpages,
				     __pgprot(set_prot | PTE_PRESENT_INVALID),
				     __pgprot(clear_prot | PTE_PRESENT_VALID_KERNEL));

	if (ret)
		return ret;

	if (encrypt)
		ret = rsi_set_memory_range_protected(start, end);
	else
		ret = rsi_set_memory_range_shared(start, end);

	if (ret)
		return ret;

	return __change_memory_common(addr, PAGE_SIZE * numpages,
				      __pgprot(PTE_PRESENT_VALID_KERNEL),
				      __pgprot(PTE_PRESENT_INVALID));
}

#ifdef CONFIG_DEBUG_PAGEALLOC
void __kernel_map_pages(struct page *page, int numpages, int enable)
{
	if (!can_set_direct_map())
		return;

	set_memory_valid((unsigned long)page_address(page), numpages, enable);
}
#endif /* CONFIG_DEBUG_PAGEALLOC */

/*
 * This function is used to determine if a linear map page has been marked as
 * not-valid. Walk the page table and check the PTE_VALID bit.
 *
 * Because this is only called on the kernel linear map,  p?d_sect() implies
 * p?d_present(). When debug_pagealloc is enabled, sections mappings are
 * disabled.
 */
bool kernel_page_present(struct page *page)
{
	pgd_t *pgdp;
	p4d_t *p4dp;
	pud_t *pudp, pud;
	pmd_t *pmdp, pmd;
	pte_t *ptep;
	unsigned long addr = (unsigned long)page_address(page);

	pgdp = pgd_offset_k(addr);
	if (pgd_none(READ_ONCE(*pgdp)))
		return false;

	p4dp = p4d_offset(pgdp, addr);
	if (p4d_none(READ_ONCE(*p4dp)))
		return false;

	pudp = pud_offset(p4dp, addr);
	pud = READ_ONCE(*pudp);
	if (pud_none(pud))
		return false;
	if (pud_leaf(pud))
		return pud_valid(pud);

	pmdp = pmd_offset(pudp, addr);
	pmd = READ_ONCE(*pmdp);
	if (pmd_none(pmd))
		return false;
	if (pmd_leaf(pmd))
		return pmd_valid(pmd);

	ptep = pte_offset_kernel(pmdp, addr);
	return pte_valid(__ptep_get(ptep));
}
