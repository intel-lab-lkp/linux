// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2014, LG Electronics, Minchan Kim <minchan@kernel.org>
 * Copyright (C) 2014 Linaro Ltd., John Stultz <john.stultz@linaro.org>
 */
#include <linux/syscalls.h>
#include <linux/mvolatile.h>
#include <linux/mm_inline.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/hugetlb.h>
#include <linux/mmu_notifier.h>
#include <linux/pgtable.h>
#include <linux/mman.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/pagewalk.h>
#include <linux/memcontrol.h>
#include <linux/vmstat.h>
#include <trace/events/vmscan.h>
#include "internal.h"
#include "vma.h"

/* Enabled by the first MADV_VOLATILE, never disabled. */
DEFINE_STATIC_KEY_FALSE(volatile_ranges_key);

struct mvolatile_walker {
	int page_was_purged;
};

static int mvolatile_check_purged_pte(pte_t *ptep, unsigned long addr,
				     unsigned long next, struct mm_walk *walk)
{
	struct mvolatile_walker *vw = walk->private;
	pte_t pte = ptep_get(ptep);

	if (!pte_present(pte)) {
		softleaf_t entry = softleaf_from_pte(pte);

		if (softleaf_is_purged_marker(entry)) {
			vw->page_was_purged = 1;

			/* Clear the marker, the next access maps a zero page. */
			pte_clear(walk->mm, addr, ptep);
		}
	}
	return 0;
}

static const struct mm_walk_ops mvolatile_walk_ops = {
	.pte_entry = mvolatile_check_purged_pte,
	.walk_lock = PGWALK_RDLOCK,
};

static int mvolatile_check_purged(struct mm_struct *mm, unsigned long start,
				 unsigned long end)
{
	struct mvolatile_walker vw = { .page_was_purged = 0 };

	walk_page_range(mm, start, end, &mvolatile_walk_ops, &vw);
	return vw.page_was_purged;
}

static int check_volatile_range(struct mm_struct *mm, unsigned long start,
				unsigned long end, int behavior)
{
	VMA_ITERATOR(vmi, mm, start);
	unsigned long prev_end = start;
	struct vm_area_struct *vma;
	bool make_volatile = behavior == MADV_VOLATILE;
	int splits = 0;

	for_each_vma_range(vmi, vma, end) {
		if (vma->vm_start > prev_end)
			return -ENOMEM;

		if (vma_test_any_mask(vma, VMA_SPECIAL_FLAGS) ||
		    vma_test_any(vma, VMA_MIXEDMAP_BIT, VMA_HUGETLB_BIT))
			return -EINVAL;

		if (vma->vm_file)
			return -EINVAL;

		/*
		 * Mlocked memory is not purged and sealed memory must not be
		 * discarded, so neither may become volatile. MADV_NONVOLATILE
		 * stays allowed.
		 */
		if (make_volatile && vma_test(vma, VMA_LOCKED_BIT))
			return -EINVAL;
		if (make_volatile && vma_is_sealed(vma))
			return -EPERM;

		/* Only the first and last VMA can need a split. */
		if (vma_is_volatile(vma) != make_volatile)
			splits += (vma->vm_start < start) + (vma->vm_end > end);

		prev_end = vma->vm_end;
	}

	if (prev_end < end)
		return -ENOMEM;

	/*
	 * Fail before changing any VMA if the splits would exceed
	 * max_map_count, rather than in split_vma() after earlier VMAs have
	 * been changed.
	 */
	if (splits && mm->map_count + splits > get_sysctl_max_map_count())
		return -ENOMEM;

	return 0;
}

/**
 * madvise_volatile() - Mark or unmark the VMAs in [start, end) volatile
 * @mm: target mm_struct
 * @start: start address, page aligned
 * @end: end address (exclusive), page aligned
 * @behavior: %MADV_VOLATILE or %MADV_NONVOLATILE
 *
 * The whole range is checked before any VMA is changed, so unmapped holes,
 * unsupported VMAs and VMA splits beyond max_map_count fail with nothing
 * changed. Only an allocation failure while splitting or merging a VMA can
 * leave a prefix of the range changed; %MADV_NONVOLATILE then returns the
 * error without consuming purged pages, so that a retry reports them.
 *
 * Return: 0 on success, 1 if %MADV_NONVOLATILE found purged pages in the
 * range, or a negative errno.
 */
int madvise_volatile(struct mm_struct *mm, unsigned long start, unsigned long end, int behavior)
{
	VMA_ITERATOR(vmi, mm, start);
	struct vm_area_struct *vma, *prev;
	bool validated = false;
	int ret = 0;

	if (start >= TASK_SIZE || end > TASK_SIZE)
		return -EINVAL;

	if (mmap_write_lock_killable(mm))
		return -EINTR;

	ret = check_volatile_range(mm, start, end, behavior);
	if (ret)
		goto out;
	validated = true;

	vma = vma_iter_load(&vmi);
	prev = vma_prev(&vmi);
	if (start > vma->vm_start)
		prev = vma;

	for_each_vma_range(vmi, vma, end) {
		const unsigned long curr_start = max(vma->vm_start, start);
		const unsigned long curr_end = min(vma->vm_end, end);
		vma_flags_t vma_flags = vma->flags;

		if (behavior == MADV_VOLATILE) {
			if (!vma_is_volatile(vma)) {
				vma_flags_set(&vma_flags, VMA_VOLATILE_BIT);
				vma = vma_modify_flags(&vmi, prev, vma, curr_start,
						       curr_end, &vma_flags);
				if (IS_ERR(vma)) {
					ret = PTR_ERR(vma);
					goto out;
				}
				vma_start_write(vma);
				vma_set_flags(vma, VMA_VOLATILE_BIT);
			}
		} else { /* MADV_NONVOLATILE */
			if (vma_is_volatile(vma)) {
				vma_flags_clear(&vma_flags, VMA_VOLATILE_BIT);
				vma = vma_modify_flags(&vmi, prev, vma, curr_start,
						       curr_end, &vma_flags);
				if (IS_ERR(vma)) {
					ret = PTR_ERR(vma);
					goto out;
				}
				vma_start_write(vma);
				vma_clear_flags(vma, VMA_VOLATILE_BIT);
			}
		}
		prev = vma;
	}

	if (behavior == MADV_NONVOLATILE)
		ret = mvolatile_check_purged(mm, start, end);

out:
	mmap_write_unlock(mm);
	/* Outside mmap_lock: static_branch_enable() takes cpus_read_lock(). */
	if (validated && behavior == MADV_VOLATILE &&
	    !static_key_enabled(&volatile_ranges_key))
		static_branch_enable(&volatile_ranges_key);
	return ret;
}

/**
 * __purge_volatile_folio() - Discard a folio only mapped by volatile VMAs
 * @folio: locked folio isolated for reclaim
 *
 * If every VMA mapping the order-0 anonymous @folio is volatile, replace its
 * PTEs with PTE_MARKER_PURGED markers, drop its swap cache and freeze its
 * refcount.
 *
 * Context: Caller holds the folio lock; @folio is not on the LRU.
 * Return: see &enum purge_result.
 */
enum purge_result __purge_volatile_folio(struct folio *folio)
{
	struct anon_vma *anon_vma;
	struct anon_vma_chain *avc;
	pgoff_t pgoff_start, pgoff_end;
	bool mapped = false;

	VM_WARN_ON_ONCE_FOLIO(!folio_test_locked(folio), folio);
	VM_WARN_ON_ONCE_FOLIO(folio_test_lru(folio), folio);

	if (!folio_test_anon(folio) || folio_test_ksm(folio))
		return PURGE_NONE;

	/* Like swap-out, keep a folio the pin holder may still be using. */
	if (folio_maybe_dma_pinned(folio))
		return PURGE_NONE;

	/*
	 * An earlier attempt may have installed the markers and dropped the
	 * swap cache, and then failed to freeze the refcount. The folio can no
	 * longer be found through its anon_vma, but no PTE or swap entry refers
	 * to it either, so just retry the freeze. Lazyfree folios take their
	 * own path in shrink_folio_list().
	 */
	if (!folio_mapped(folio)) {
		if (!folio_test_swapbacked(folio) || folio_test_swapcache(folio) ||
		    folio_test_large(folio))
			return PURGE_NONE;
		goto freeze;
	}

	anon_vma = folio_lock_anon_vma_read(folio, NULL);
	if (!anon_vma)
		return PURGE_NONE;

	pgoff_start = folio_pgoff(folio);
	pgoff_end = pgoff_start + folio_nr_pages(folio) - 1;

	/*
	 * Keep the contents if any VMA mapping the folio, e.g. in a child
	 * after fork(), is not volatile.
	 */
	anon_rmap_tree_foreach(avc, anon_vma, pgoff_start, pgoff_end) {
		struct vm_area_struct *vma = avc->vma;

		if (!vma_is_volatile(vma)) {
			anon_vma_unlock_read(anon_vma);
			return PURGE_NONE;
		}
		mapped = true;
	}
	anon_vma_unlock_read(anon_vma);

	/* Not expected for a mapped folio, but never purge without a VMA. */
	if (!mapped)
		return PURGE_NONE;

	/*
	 * Only order-0 folios are supported for now. Checked after the
	 * volatile test so that the tracepoint shows large volatile folios
	 * falling back to swap.
	 */
	if (folio_test_large(folio))
		goto fail;

	try_to_unmap(folio, TTU_PURGE | TTU_SYNC);

	/*
	 * try_to_unmap_one() backs off if the folio got pinned meanwhile or is
	 * mapped by a VM_LOCKED VMA; in the latter case it restores the mlock,
	 * so the folio goes to the unevictable LRU. Some mappings may already
	 * hold markers, so retry rather than swap the folio out.
	 */
	if (folio_mapped(folio))
		return PURGE_RETRY;

	/* Other PTEs still refer to the swap entry, the data must stay. */
	if (folio_test_swapcache(folio) && !folio_free_swap(folio))
		return PURGE_NONE;

	/* Count before the freeze, so that a retry is not counted again. */
	count_vm_events(PGPURGE, folio_nr_pages(folio));
	count_memcg_folio_events(folio, PGPURGE, folio_nr_pages(folio));
	trace_mm_purge_volatile_folio(folio, true);

freeze:
	/*
	 * Like __remove_mapping(), back off on a transient reference. No new
	 * pin can be taken from here on; the holder of a reference taken
	 * without pinning (speculative or FOLL_GET) keeps the old contents,
	 * as after MADV_DONTNEED.
	 */
	if (!folio_ref_freeze(folio, 1))
		return PURGE_RETRY;

	folio_unlock(folio);
	return PURGE_DONE;

fail:
	trace_mm_purge_volatile_folio(folio, false);
	return PURGE_NONE;
}
