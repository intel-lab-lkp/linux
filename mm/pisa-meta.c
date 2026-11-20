// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA two-level metadata tables: @pisa_pfn2slot and @pisa_meta_array.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 *
 * Metadata is split into two tables to keep fast-path PFN membership checks
 * compact and cache-friendly while allocating full 256-byte per-page metadata
 * only for active and reservoir PISA pages:
 *
 * 1. @pisa_pfn2slot[pfn >> PISA_ORDER] (4 bytes per PISA_SIZE physical frame):
 *    Each u32 entry packs status flags (PISA_ACTIVE, PISA_QUARANTINED,
 *    PISA_DECRYPTED) in the low _PISA_SLOT_SHIFT (3) bits and a 1-based compact
 *    slot index (1 .. @pisa_nr_slots) in bits [31:3] (0 = not a PISA frame).
 *
 *    One PTE page of @pisa_pfn2slot holds 1,024 entries covering 2GB of
 *    physical address space:
 *    - At pisa_meta_init(), leaf PTEs for the entire 256GB KVA range (covering
 *      57-bit physical space, @_PISA_MAX_FRAMES; 1GB and 49-bit with
 *      KASAN_VMALLOC) are mapped to the shared
 *      read-only zero page (PAGE_KERNEL_RO) using a single shared PTE table
 *      (@pisa_zero_ptes) across PMD holes (1TB physical) and a single
 *      shared PMD table (@pisa_zero_pmds) across 1GB PUD holes (512TB
 *      physical). Every 2GB chunk overlapping present system RAM is backed with
 *      a writable PTE page before @pisa_key is enabled (and on MEM_GOING_ONLINE
 *      for hotplugged RAM).
 *    - Any PFN < @_PISA_MAX_FRAMES (including MMIO/sparse holes) can therefore be
 *      read directly without a chunk bitmap or runtime TLB shootdowns, and
 *      is_pisa_pfn() reduces to a single bounds-checked u32 load.
 *
 * 2. @pisa_meta_array[slot] (256 bytes per slot, 16 slots per PTE page):
 *    Indexed by the 0-based compact @slot in [0, @pisa_nr_slots), which also
 *    serves as the page's offset, in PISA_SIZE units, in every domain's PISA IOVA window.
 *    Its PTE page tables are preallocated at pisa_meta_init(), and backing
 *    pages are installed lazily on first allocation of a slot in each 16-slot
 *    chunk.
 *
 * Memory footprint for 57-bit physical address space and 128K PISA pages:
 *   - @pisa_pfn2slot KVA reservation: 256GB (PUD-aligned)
 *   - @pisa_pfn2slot page tables: 2 PTE pages shared + 1 per 1TB slice with RAM
 *   - @pisa_pfn2slot RAM backing pages: 2KB per 1GB of present RAM (2MB / 1TB)
 *   - @pisa_meta_array PTE tables (128K slots = 32MB KVA): 64KB
 *   - @pisa_meta_array backing pages (on demand): 1 PTE page per 16 slots (32MB at 128K)
 */

#include <linux/bitmap.h>
#include <linux/cache.h>
#include <linux/cacheflush.h>
#include <linux/pisa.h>
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/jiffies.h>
#include <linux/memblock.h>
#include <linux/memory.h>
#include <linux/moduleparam.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pgalloc.h>
#include <linux/pgtable.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <asm/tlbflush.h>

#include "pisa-priv.h"

static_assert(_PISA_META_SIZE <= PAGE_SIZE);
static_assert(PISA_SIZE <= SZ_2M);
static_assert(PISA_BLOCKS(0) <= _PISA_MAX_BLOCKS);
static_assert(PISA_ORDER <= MAX_PAGE_ORDER);
static_assert(PISA_SHIFT <= SUBSECTION_SHIFT);

/* log2(sizeof(u32)): 4 bytes per PISA frame in @pisa_pfn2slot. */
#define PISA_PFN2SLOT_SHIFT		2
/* Base-page order covered by one PTE page of @pisa_pfn2slot (1024 PISA frames, 2GB). */
#define PISA_PFN2SLOT_CHUNK_ORDER	(PISA_ORDER + PAGE_SHIFT - PISA_PFN2SLOT_SHIFT)
/* Total KVA size of @pisa_pfn2slot (2^36 frames * 4B = 256GB). */
#define PISA_PFN2SLOT_SIZE		(_PISA_MAX_FRAMES << PISA_PFN2SLOT_SHIFT)
/* Number of 256B struct pisa_meta entries per PTE page (16). */
#define PISA_META_PER_PAGE	(PAGE_SIZE >> _PISA_META_SHIFT)
/* Max 1-based slot index representable in the upper (32 - _PISA_SLOT_SHIFT) bits. */
#define PISA_MAX_SLOTS		((1U << (32 - _PISA_SLOT_SHIFT)) - 1)

/* Enabled by pisa_meta_init() to activate fast-path hooks. */
DEFINE_STATIC_KEY_FALSE(pisa_key);
EXPORT_SYMBOL(pisa_key);

static unsigned int pisa_compact __read_mostly;
unsigned int pisa_target_usage_percent __read_mostly;
unsigned int pisa_old_ms __read_mostly;

/* Enabled when pisa.compact > 0 or pisa.target_usage_percent > 0. */
DEFINE_STATIC_KEY_FALSE(pisa_recycle_check_key);
EXPORT_SYMBOL(pisa_recycle_check_key);

static int pisa_recycle_param_set(const char *val, const struct kernel_param *kp)
{
	int ret;

	ret = (kp->arg == &pisa_target_usage_percent) ?
	      param_set_uint_minmax(val, kp, 0, 100) : param_set_uint(val, kp);

	if (!ret) {
		if (pisa_compact || pisa_target_usage_percent)
			static_branch_enable(&pisa_recycle_check_key);
		else
			static_branch_disable(&pisa_recycle_check_key);
	}
	return ret;
}

static const struct kernel_param_ops pisa_recycle_param_ops = {
	.set = pisa_recycle_param_set,
	.get = param_get_uint,
};

/* Stop recycling partial-page blocks when free blocks exceed @pisa_compact PISA pages. */
module_param_cb(compact, &pisa_recycle_param_ops, &pisa_compact, 0644);
/* Stop recycling partial pages older than @pisa_old_ms when usage < @pisa_target_usage_percent%. */
module_param_cb(target_usage_percent, &pisa_recycle_param_ops, &pisa_target_usage_percent, 0644);
module_param_cb(old_ms, &pisa_recycle_param_ops, &pisa_old_ms, 0644);

/*
 * Number of compact metadata / PISA-page IOVA slots (half of physical RAM). Each
 * PISA page holds one slot in [0, pisa_nr_slots), indexing @pisa_meta_array[slot]
 * and mapping at slot * PISA_SIZE in each domain's PISA window.
 */
unsigned int pisa_nr_slots __read_mostly;
/* One bit per slot, set while a PISA page holds the slot. */
unsigned long *pisa_slot_bitmap __read_mostly;

/* Indirection table from PISA frame (pfn >> PISA_ORDER) to (slot + 1) | flags. */
u32 *pisa_pfn2slot __read_mostly;
EXPORT_SYMBOL(pisa_pfn2slot);

/* Compact metadata table, indexed by @slot in [0, @pisa_nr_slots). */
struct pisa_meta *pisa_meta_array __read_mostly;

/* Shared sink entry returned for unbacked or out-of-range PFNs. */
static struct pisa_meta pisa_meta_nil __read_mostly = {
	.base_pfn = ULONG_MAX,
};

/* Shared read-only page tables mapping unbacked @pisa_pfn2slot holes to ZERO_PAGE. */
static pte_t *pisa_zero_ptes __read_mostly;
static pmd_t *pisa_zero_pmds __read_mostly;

/* Protects init and hotplug page-table population. */
static DEFINE_MUTEX(pisa_meta_mutex);
/* Protects slot allocation/release and on-demand @pisa_meta_array PTE install. */
static DEFINE_SPINLOCK(pisa_slot_lock);
static unsigned int pisa_slot_hint;	/* no free slot below this */

/*
 * Size the global PISA page budget (@pisa_max_pages, default 12.5% of RAM) and
 * the compact slot / per-domain IOVA window (@pisa_nr_slots, half of RAM).
 */
void pisa_slots_configure(void)
{
	unsigned long max_slots = min_t(unsigned long, totalram_pages() >> (PISA_ORDER + 1),
					PISA_MAX_SLOTS);

	if (!pisa_max_pages)
		pisa_max_pages = pisa_default_max_pages();
	pisa_max_pages = min(pisa_max_pages, max_slots);
	pisa_nr_slots = max_slots;
}

/* Return metadata for @pfn, or shared sink @pisa_meta_nil (flags == 0) if unbacked. */
struct pisa_meta *pisa_meta_of_pfn(unsigned long pfn)
{
	u32 slot = pisa_pfn_flags(pfn) >> _PISA_SLOT_SHIFT;

	if (unlikely(!slot || slot > pisa_nr_slots))
		return &pisa_meta_nil;

	return &pisa_meta_array[slot - 1];
}

bool __is_pisa_direct(phys_addr_t phys, size_t size)
{
	u32 flags = pisa_pfn_flags(PHYS_PFN(phys));

	/*
	 * Only decrypted active pages can bypass swiotlb bouncing, and the
	 * transfer must not straddle the end of the PISA frame.
	 */
	return (flags & (PISA_ACTIVE | PISA_DECRYPTED)) ==
	       (PISA_ACTIVE | PISA_DECRYPTED) &&
	       (phys & (PISA_SIZE - 1)) + size <= PISA_SIZE;
}

#ifdef CONFIG_ARM64
/* For __pte_to_phys(): true if @phys is in a decrypted PISA page. */
bool __pisa_phys_decrypted(phys_addr_t phys)
{
	return pisa_pfn_flags(PHYS_PFN(phys)) & PISA_DECRYPTED;
}
EXPORT_SYMBOL(__pisa_phys_decrypted);
#endif

/*
 * Update @meta's position on @pa's lists under @pa->lock. When all blocks
 * become available (avail == bpp), either queues @meta to @pisa_free_list (and
 * returns true so the caller schedules reclaim) or moves it to @pa->idle.
 */
bool pisa_place_meta(struct pisa_meta *meta)
{
	struct pisa_alloc *pa = meta->pa;
	unsigned int avail = pisa_meta_avail(meta), bpp = PISA_BLOCKS(pa->order);
	u8 to_list;

	lockdep_assert_held(&pa->lock);

	/* A compaction target stays parked until pisa_user_scrub_alloc() is done. */
	if (meta->on_list & PISA_LIST_HOLD)
		return false;

	if (avail == bpp) {
		/* All blocks free: retire immediately if quarantined or over idle cap with idle_ms == 0. */
		if (pa->num_idle_pages >= pa->max_idle_pages)
			WRITE_ONCE(pa->idle_jiffies, jiffies);
		if (unlikely(meta->flags & PISA_QUARANTINED) ||
		    (pa->num_idle_pages >= pa->max_idle_pages && !READ_ONCE(pisa_idle_ms))) {
			WRITE_ONCE(meta->on_list, PISA_LIST_NONE);
			list_del_init(&meta->list);
			llist_add(&meta->llnode, &pisa_free_list);
			return true;
		}
		pa->num_idle_pages++;
		/* Clean pages go to the head of @idle, dirty pages to the tail. */
		to_list = PISA_LIST_IDLE | (meta->nr_dirty ? PISA_LIST_SPARSE : 0);
	} else if (!avail || unlikely(meta->flags & PISA_QUARANTINED)) {
		/* Quarantined pages stay on pa->full until all blocks drain. */
		to_list = PISA_LIST_FULL;
	} else {
		/*
		 * Classify partial pages with hysteresis: >= 75% free is sparse
		 * (tail of partial list, eligible to drain), <= 50% free is dense
		 * (head of partial list, preferred for allocation). In between,
		 * keep the current dense/sparse state.
		 */
		/* Blocks that the scrubber is zeroing are free: count them here. */
		unsigned int nfree = avail + meta->nr_scrub;

		to_list = meta->nr_clean ? PISA_LIST_CLEAN : PISA_LIST_DIRTY;
		if (nfree >= bpp - (bpp >> 2))
			to_list |= PISA_LIST_SPARSE;
		else if (nfree > (bpp >> 1))
			to_list |= meta->on_list & PISA_LIST_SPARSE;
	}

	/* Done draining once idle or dense (on @idle, PISA_LIST_SPARSE only means dirty). */
	if ((avail == bpp || !(to_list & PISA_LIST_SPARSE)) && READ_ONCE(meta->drain))
		WRITE_ONCE(meta->drain, false);

	if (to_list != meta->on_list) {
		struct list_head *head;

		WRITE_ONCE(meta->on_list, to_list);
		switch (to_list & PISA_LIST_MASK) {
		case PISA_LIST_FULL:
			head = &pa->full;
			break;
		case PISA_LIST_IDLE:
			head = &pa->idle;
			break;
		case PISA_LIST_CLEAN:
			head = &pa->partial;
			break;
		default:
			head = &pa->partial_dirty;
			break;
		}
		if (to_list & PISA_LIST_SPARSE)
			list_move_tail(&meta->list, head);
		else
			list_move(&meta->list, head);
	}
	return avail == bpp && pa->num_idle_pages > pa->max_idle_pages;
}

/*
 * __pisa_page_can_recycle - Check if a block can stay cached in a caller pool
 * @page: Block head page
 *
 * Called on the recycle fast path (per-CPU cache, TX page_frag) while the
 * caller still owns @page (so its PISA page cannot be retired).
 *
 * Allow recycling when:
 * - @meta is dense (not on a sparse partial list),
 * - @meta is not already marked @drain and was recently allocated (within
 *   @pisa_old_ms), or
 * - unused blocks in @pa are within @pisa_compact * bpp or used capacity is
 *   at least @pisa_target_usage_percent%.
 * Otherwise mark @meta->drain and refuse recycling until @meta drains to idle
 * or becomes dense again on allocation.
 *
 * Return: true if @page can be recycled in place, false if it should be
 * released back to its allocator so sparse PISA pages can drain.
 */
static bool pisa_meta_can_recycle(struct pisa_meta *meta)
{
	unsigned int compact, target_pct, old_ms;
	unsigned long bpp, in_use, free_blocks, max_age;
	const struct pisa_alloc *pa;
	long held;

	/* Let a quarantined page drain: never recycle its blocks in place. */
	if (unlikely(READ_ONCE(meta->flags) & PISA_QUARANTINED))
		return false;

	/* Blocks freed from a compaction target go back to it, not to a cache. */
	if (READ_ONCE(meta->on_list) & PISA_LIST_HOLD)
		return false;

	if (!(READ_ONCE(meta->on_list) & PISA_LIST_SPARSE))
		return true;

	if (READ_ONCE(meta->drain))
		return false;

	old_ms = READ_ONCE(pisa_old_ms);
	if (old_ms) {
		max_age = msecs_to_jiffies(min(old_ms, PISA_OLD_MS_MAX));
		if (!time_after(jiffies, READ_ONCE(meta->alloc_jiffies) + max_age))
			return true;
	}

	pa = READ_ONCE(meta->pa);
	if (!pa || READ_ONCE(meta->list.prev) == &pa->partial ||
	    READ_ONCE(meta->list.prev) == &pa->partial_dirty)
		return true;

	bpp = PISA_BLOCKS(pa->order);
	held = pisa_alloc_held_pages(pa);
	in_use = READ_ONCE(pa->blocks_in_use);
	free_blocks = held > 0 && (unsigned long)held * bpp > in_use ?
		      (unsigned long)held * bpp - in_use : 0;

	compact = READ_ONCE(pisa_compact);
	target_pct = READ_ONCE(pisa_target_usage_percent);
	if ((!compact && !target_pct) ||
	    (compact && free_blocks <= (unsigned long)compact * bpp) ||
	    (target_pct && in_use * 100 >= (unsigned long)held * bpp * target_pct)) {
		WRITE_ONCE(meta->alloc_jiffies, jiffies);
		return true;
	}

	WRITE_ONCE(meta->drain, true);
	/* Let scrub migration move out what the callers still hold on @meta. */
	if (READ_ONCE(pisa_scrub_migrate))
		pisa_schedule_scrub(pa->nid);
	return false;
}

bool __pisa_page_can_recycle(const struct page *page)
{
	unsigned long pfn = page_to_pfn(page);

	return !is_pisa_pfn(pfn) || pisa_meta_can_recycle(pisa_meta_of_pfn(pfn));
}
EXPORT_SYMBOL(__pisa_page_can_recycle);

/* PTE for @addr in a vmalloc metadata table, or NULL if not allocated. */
static pte_t *pisa_meta_pte(unsigned long addr)
{
	pgd_t *pgd = pgd_offset_k(addr);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;

	if (pgd_none(pgdp_get(pgd)))
		return NULL;
	p4d = p4d_offset(pgd, addr);
	if (p4d_none(p4dp_get(p4d)))
		return NULL;
	pud = pud_offset(p4d, addr);
	if (pud_none(pudp_get(pud)))
		return NULL;
	pmd = pmd_offset(pud, addr);
	if (pmd_none(pmdp_get(pmd)))
		return NULL;
	return pte_offset_kernel(pmd, addr);
}

static void pisa_zero_tables_free(void)
{
	if (pisa_zero_pmds)
		pmd_free(&init_mm, pisa_zero_pmds);
	if (pisa_zero_ptes)
		pte_free_kernel(&init_mm, pisa_zero_ptes);
	pisa_zero_pmds = NULL;
	pisa_zero_ptes = NULL;
}

/*
 * Allocate two shared page-table pages for unbacked @pisa_pfn2slot ranges:
 * - @pisa_zero_ptes (covers one PMD of KVA / 1TB physical): 512 read-only ZERO_PAGE PTEs.
 * - @pisa_zero_pmds (covers 1GB KVA / 512TB physical): 512 PMDs -> @pisa_zero_ptes.
 */
static int pisa_zero_tables_init(void)
{
	pisa_zero_ptes = pte_alloc_one_kernel(&init_mm);
	pisa_zero_pmds = pmd_alloc_one(&init_mm, 0);
	if (!pisa_zero_ptes || !pisa_zero_pmds) {
		pisa_zero_tables_free();
		return -ENOMEM;
	}

	for (unsigned int i = 0; i < PTRS_PER_PTE; i++)
		set_pte(&pisa_zero_ptes[i], mk_pte(ZERO_PAGE(0), PAGE_KERNEL_RO));

	for (unsigned int i = 0; i < PTRS_PER_PMD; i++)
		pmd_populate_kernel(&init_mm, &pisa_zero_pmds[i], pisa_zero_ptes);
	return 0;
}

/*
 * Map the PUD-aligned 256GB KVA range of @pisa_pfn2slot to ZERO_PAGE
 * by pointing every 1GB PUD entry at @pisa_zero_pmds.
 */
static int pisa_pfn2slot_init_zero(unsigned long start)
{
	unsigned long end = start + PISA_PFN2SLOT_SIZE, addr;
	int ret = -ENOMEM;

	for (addr = start; addr < end; addr += PUD_SIZE) {
		pgd_t *pgd = pgd_offset_k(addr);
		p4d_t *p4d = p4d_alloc(&init_mm, pgd, addr);
		pud_t *pud = p4d ? pud_alloc(&init_mm, p4d, addr) : NULL;

		if (!pud)
			goto undo;
		/* An earlier user of this vmalloc range may have left page tables. */
		if (!pud_none(pudp_get(pud)) && !pud_free_pmd_page(pud, addr)) {
			ret = -EBUSY;
			goto undo;
		}
		pud_populate(&init_mm, pud, pisa_zero_pmds);
	}
	return 0;

undo:
	/* Only the shared zero tables are mapped so far: unhook them. */
	while (addr > start) {
		addr -= PUD_SIZE;
		pud_clear(pud_offset(p4d_offset(pgd_offset_k(addr), addr), addr));
	}
	return ret;
}

/*
 * Lookups run only with @pisa_key on. Test the key itself, not the patched
 * branch, and only after clearing an entry: a lookup that could have cached
 * the old entry started with the key already on.
 */
static bool pisa_pfn2slot_has_readers(void)
{
	return static_key_enabled(&pisa_key);
}

/*
 * Unshare @pisa_zero_pmds and @pisa_zero_ptes along the page-table path to
 * @addr so the caller can install a writable PTE page at the leaf PTE while
 * sibling entries remain mapped to ZERO_PAGE.
 *
 * A valid entry is cleared before it is replaced (break-before-make, which
 * arm64 requires) and flushed if lookups may be running. A lookup that runs
 * in between faults, and pisa_pfn_flags() reads 0. That is right: an entry
 * that still points to a shared zero table covers no RAM, so only lookups of
 * addresses without RAM can hit the window. The table-level flushes are
 * flush_tlb_all(): a range flush may leave intermediate entries cached.
 */
static pte_t *pisa_pfn2slot_unshare_pte(unsigned long addr)
{
	pgd_t *pgd = pgd_offset_k(addr);
	p4d_t *p4d = p4d_offset(pgd, addr);
	pud_t *pud = pud_offset(p4d, addr);
	pmd_t *pmd;

	/* Replace shared 1GB @pisa_zero_pmds with a private PMD table. */
	if (pud_pgtable(pudp_get(pud)) == pisa_zero_pmds) {
		pmd = pmd_alloc_one(&init_mm, addr);
		if (!pmd)
			return NULL;
		for (unsigned int i = 0; i < PTRS_PER_PMD; i++)
			pmd_populate_kernel(&init_mm, &pmd[i], pisa_zero_ptes);
		pud_clear(pud);
		if (pisa_pfn2slot_has_readers())
			flush_tlb_all();
		pud_populate(&init_mm, pud, pmd);
	}

	/* Replace the shared @pisa_zero_ptes with a private PTE table. */
	pmd = pmd_offset(pud, addr);
	if ((pte_t *)pmd_page_vaddr(pmdp_get(pmd)) == pisa_zero_ptes) {
		pte_t *new_ptes = pte_alloc_one_kernel(&init_mm);

		if (!new_ptes)
			return NULL;
		for (unsigned int i = 0; i < PTRS_PER_PTE; i++)
			set_pte(&new_ptes[i], mk_pte(ZERO_PAGE(0), PAGE_KERNEL_RO));
		pmd_clear(pmd);
		if (pisa_pfn2slot_has_readers())
			flush_tlb_all();
		pmd_populate_kernel(&init_mm, pmd, new_ptes);
	}

	return pte_offset_kernel(pmd, addr);
}

/*
 * Back each PTE page of @pfn2slot (covering 2GB of physical space, or
 * 1 << PISA_PFN2SLOT_CHUNK_ORDER base pages) that overlaps [@start_pfn, @end_pfn)
 * with a writable zeroed page on the corresponding NUMA node.
 */
static int pisa_pfn2slot_populate(u32 *pfn2slot, unsigned long start_pfn,
				  unsigned long end_pfn)
{
	unsigned long idx, end_idx;

	end_pfn = min(end_pfn, _PISA_MAX_FRAMES << PISA_ORDER);
	if (start_pfn >= end_pfn)
		return 0;

	idx = start_pfn >> PISA_PFN2SLOT_CHUNK_ORDER;
	end_idx = ((end_pfn - 1) >> PISA_PFN2SLOT_CHUNK_ORDER) + 1;
	for (; idx < end_idx; idx++) {
		unsigned long addr = (unsigned long)pfn2slot + (idx << PAGE_SHIFT);
		unsigned long pfn = max(start_pfn, idx << PISA_PFN2SLOT_CHUNK_ORDER);
		/* Not pfn_to_online_page(): a range that is going online is not online yet. */
		int nid = pfn_valid(pfn) ? pfn_to_nid(pfn) : NUMA_NO_NODE;
		pte_t *ptep = pisa_meta_pte(addr);
		struct page *page;

		if (WARN_ON_ONCE(!ptep))
			return -EINVAL;
		/* Already backed by a writable page from an earlier RAM range. */
		if (pte_write(ptep_get(ptep)))
			continue;

		ptep = pisa_pfn2slot_unshare_pte(addr);
		if (!ptep)
			return -ENOMEM;

		page = alloc_pages_node(nid, GFP_KERNEL | __GFP_ZERO, 0);
		if (!page)
			return -ENOMEM;

		/* Break the zero-page PTE before making the new one, as above. */
		pte_clear(&init_mm, addr, ptep);
		if (pisa_pfn2slot_has_readers())
			flush_tlb_kernel_range(addr, addr + PAGE_SIZE);
		set_pte_at(&init_mm, addr, ptep, pfn_pte(page_to_pfn(page), PAGE_KERNEL));
		flush_cache_vmap(addr, addr + PAGE_SIZE);
	}
	return 0;
}

static int pisa_pfn2slot_populate_ram(unsigned long start_pfn, unsigned long nr_pages, void *arg)
{
	return pisa_pfn2slot_populate(arg, start_pfn, start_pfn + nr_pages);
}

/*
 * Tear down a partially populated @pisa_pfn2slot VM area on pisa_meta_init()
 * failure. All PUD entries are cleared before free_vm_area() so
 * vunmap_range_noflush() does not clear PTEs inside the shared zero tables;
 * private page tables and their writable pages are freed. The range was never
 * accessed, so no TLB entry refers to the freed tables.
 */
static void pisa_pfn2slot_free(struct vm_struct *vm)
{
	unsigned long start = ALIGN((unsigned long)vm->addr, PUD_SIZE);
	unsigned long end = start + PISA_PFN2SLOT_SIZE;

	for (unsigned long addr = start; addr < end; addr += PUD_SIZE) {
		pgd_t *pgd = pgd_offset_k(addr);
		p4d_t *p4d = pgd_none(pgdp_get(pgd)) ? NULL : p4d_offset(pgd, addr);
		pud_t *pud = (!p4d || p4d_none(p4dp_get(p4d))) ? NULL : pud_offset(p4d, addr);
		pmd_t *pmds;

		if (!pud || pud_none(pudp_get(pud)))
			continue;
		pmds = pud_pgtable(pudp_get(pud));
		pud_clear(pud);
		if (pmds == pisa_zero_pmds)
			continue;

		for (unsigned int i = 0; i < PTRS_PER_PMD; i++) {
			pte_t *ptes = (pte_t *)pmd_page_vaddr(pmdp_get(&pmds[i]));

			if (ptes == pisa_zero_ptes)
				continue;
			for (unsigned int j = 0; j < PTRS_PER_PTE; j++) {
				pte_t pte = ptep_get(&ptes[j]);

				if (pte_write(pte))
					__free_page(pte_page(pte));
			}
			pte_free_kernel(&init_mm, ptes);
		}
		pmd_free(&init_mm, pmds);
	}
	free_vm_area(vm);
}

/* Populate @pisa_pfn2slot chunks for memory about to go online. */
static int pisa_meta_memory_cb(struct notifier_block *nb, unsigned long action, void *arg)
{
	struct memory_notify *mn = arg;
	int ret = 0;

	if (action != MEM_GOING_ONLINE)
		return NOTIFY_OK;

	guard(mutex)(&pisa_meta_mutex);
	if (pisa_pfn2slot)
		ret = pisa_pfn2slot_populate(pisa_pfn2slot, mn->start_pfn,
					     mn->start_pfn + mn->nr_pages);
	return notifier_from_errno(ret);
}

static struct notifier_block pisa_meta_memory_nb = {
	.notifier_call = pisa_meta_memory_cb,
};

/*
 * Registered at boot so that no MEM_GOING_ONLINE event is missed around
 * pisa_meta_init(): the callback does nothing until @pisa_pfn2slot is set, and
 * RAM added before that is in the resource tree that pisa_meta_init() walks.
 */
static int __init pisa_meta_notifier_init(void)
{
	return register_memory_notifier(&pisa_meta_memory_nb);
}
core_initcall(pisa_meta_notifier_init);

/*
 * Bind @pfn's PISA frame to a compact slot in @pisa_meta_array and record
 * (slot + 1) << _PISA_SLOT_SHIFT in @pisa_pfn2slot[pfn >> PISA_ORDER]. Backing
 * PTE pages for @pisa_meta_array (16 slots per page) are allocated lazily on
 * first use of a slot within each PTE page.
 */
int pisa_meta_ensure_pfn(unsigned long pfn, bool can_block)
{
	gfp_t gfp = (can_block ? GFP_KERNEL : GFP_ATOMIC) | __GFP_ZERO | __GFP_NOWARN;
	unsigned long frame = pfn >> PISA_ORDER, flags;
	struct page *new_page = NULL;
	struct pisa_meta *meta;
	unsigned int slot;
	pte_t *ptep;
	int ret = 0;

	if (!pisa_enabled() || frame >= _PISA_MAX_FRAMES)
		return -ERANGE;
	if (READ_ONCE(pisa_pfn2slot[frame]) >> _PISA_SLOT_SHIFT)
		return 0;
	/* Reject PFNs outside present RAM (chunk still mapped to ZERO_PAGE) or offline. */
	ptep = pisa_meta_pte((unsigned long)&pisa_pfn2slot[frame]);
	if (unlikely(!ptep || !pte_write(ptep_get(ptep)) || !pfn_to_online_page(pfn)))
		return -ERANGE;

retry:
	spin_lock_irqsave(&pisa_slot_lock, flags);
	if (unlikely(READ_ONCE(pisa_pfn2slot[frame]) >> _PISA_SLOT_SHIFT))
		goto out_unlock;

	slot = find_next_zero_bit(pisa_slot_bitmap, pisa_nr_slots, pisa_slot_hint);
	if (unlikely(slot >= pisa_nr_slots)) {
		ret = -ENOSPC;
		goto out_unlock;
	}

	/* Lazily back the PTE page covering this 16-slot chunk of @pisa_meta_array. */
	meta = &pisa_meta_array[slot];
	ptep = pisa_meta_pte((unsigned long)meta);
	if (pte_none(ptep_get(ptep))) {
		unsigned long addr = (unsigned long)meta & PAGE_MASK;

		if (!new_page) {
			/* Allocate outside the lock, this opens a race so retry. */
			spin_unlock_irqrestore(&pisa_slot_lock, flags);
			new_page = alloc_pages_node(pfn_to_nid(pfn), gfp, 0);
			if (new_page)
				goto retry;
			return -ENOMEM;
		}
		set_pte_at(&init_mm, addr, ptep, pfn_pte(page_to_pfn(new_page), PAGE_KERNEL));
		flush_cache_vmap(addr, addr + PAGE_SIZE);
		new_page = NULL;
	}

	memset(meta, 0, sizeof(*meta));
	meta->base_pfn = frame << PISA_ORDER;
	meta->slot = slot;
	INIT_LIST_HEAD(&meta->list);
	/* Ensure @meta is initialized before @slot is visible in @pisa_slot_bitmap. */
	smp_wmb();
	__set_bit(slot, pisa_slot_bitmap);
	pisa_slot_hint = slot + 1;
	pisa_pfn2slot_update(meta);
out_unlock:
	spin_unlock_irqrestore(&pisa_slot_lock, flags);
	if (new_page)
		__free_page(new_page);
	return ret;
}

/* Return @meta's slot once no domain or RCU reader can reference it. */
void pisa_slot_free(struct pisa_meta *meta)
{
	unsigned long frame = meta->base_pfn >> PISA_ORDER;
	unsigned int slot = meta->slot;

	if (unlikely(meta == &pisa_meta_nil || frame >= _PISA_MAX_FRAMES ||
		     (meta->flags & PISA_QUARANTINED)))
		return;

	guard(spinlock_irqsave)(&pisa_slot_lock);
	WRITE_ONCE(pisa_pfn2slot[frame], 0);
	WRITE_ONCE(meta->base_pfn, ULONG_MAX);
	__clear_bit(slot, pisa_slot_bitmap);
	if (slot < pisa_slot_hint)
		pisa_slot_hint = slot;
}

/* Reserve @pisa_pfn2slot and @pisa_meta_array and populate page tables. */
int pisa_meta_init(void)
{
	struct vm_struct *pfn2slot_vm, *meta_vm;
	unsigned long meta_size;
	unsigned long *bitmap;
	struct pisa_meta *meta;
	u32 *pfn2slot;
	static int pisa_init_err;
	int ret = 0;

	if (pisa_enabled())
		return 0;
	/* Never hand a device memory that it cannot access. */
	if (pisa_cc_unsupported())
		return -EOPNOTSUPP;

	mutex_lock(&pisa_meta_mutex);
	if (pisa_init_err) {
		/* A previous init attempt failed. */
		mutex_unlock(&pisa_meta_mutex);
		return pisa_init_err;
	}
	if (pisa_pfn2slot) {
		/* The previous caller completed init while we waited on the mutex. */
		mutex_unlock(&pisa_meta_mutex);
		goto out_enable;
	}

	pisa_slots_configure();
	meta_size = ALIGN((unsigned long)pisa_nr_slots << _PISA_META_SHIFT, PMD_SIZE);

	ret = pisa_zero_tables_init();
	if (ret)
		goto out_unlock;

	bitmap = kvcalloc(BITS_TO_LONGS(pisa_nr_slots), sizeof(unsigned long), GFP_KERNEL);
	if (!bitmap) {
		ret = -ENOMEM;
		goto out_free_bitmap;
	}

	/*
	 * Over-allocate by PUD_SIZE / PMD_SIZE so the aligned base pointers
	 * span an exact number of PUDs / PMDs with no unaligned fringes.
	 */
	pfn2slot_vm = get_vm_area(PISA_PFN2SLOT_SIZE + PUD_SIZE, VM_MAP);
	if (!pfn2slot_vm) {
		ret = -ENOMEM;
		goto out_free_bitmap;
	}

	meta_vm = get_vm_area(meta_size + PMD_SIZE, VM_MAP);
	if (!meta_vm) {
		free_vm_area(pfn2slot_vm);
		ret = -ENOMEM;
		goto out_free_bitmap;
	}

	/* Map all 256GB of @pfn2slot to ZERO_PAGE, then back present RAM chunks. */
	pfn2slot = PTR_ALIGN(pfn2slot_vm->addr, PUD_SIZE);
	ret = pisa_pfn2slot_init_zero((unsigned long)pfn2slot);
	if (ret) {
		/* Nothing is mapped in either area. */
		free_vm_area(meta_vm);
		free_vm_area(pfn2slot_vm);
		goto out_free_bitmap;
	}

	ret = walk_system_ram_range(0, _PISA_MAX_FRAMES << PISA_ORDER, pfn2slot,
				    pisa_pfn2slot_populate_ram);
	if (ret)
		goto out_free_vms;

	/* Pre-allocate PTE page tables for @pisa_meta_array (leaf PTEs stay pte_none). */
	meta = PTR_ALIGN(meta_vm->addr, PMD_SIZE);
	ret = apply_to_page_range(&init_mm, (unsigned long)meta, meta_size,
				  NULL, NULL);
	if (ret)
		goto out_free_vms;

	pisa_slot_bitmap = bitmap;
	pisa_meta_array = meta;
	pisa_pfn2slot = pfn2slot;

	pr_info("pisa: %lu GB pfn2slot KVA, %u slots (%lu KB meta KVA)\n",
		PISA_PFN2SLOT_SIZE >> 30, pisa_nr_slots, meta_size >> 10);
	mutex_unlock(&pisa_meta_mutex);
out_enable:
	static_branch_enable(&pisa_key);
	pisa_reservoir_prime();
	pisa_schedule_reservoir();
	return 0;

out_free_vms:
	free_vm_area(meta_vm);
	pisa_pfn2slot_free(pfn2slot_vm);
out_free_bitmap:
	kvfree(bitmap);
	pisa_zero_tables_free();
out_unlock:
	pr_err("pisa: metadata init failed (%d)\n", ret);
	pisa_init_err = ret;
	mutex_unlock(&pisa_meta_mutex);
	return ret;
}
EXPORT_SYMBOL(pisa_meta_init);
