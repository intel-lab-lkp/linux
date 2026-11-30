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
#include "internal.h"
#include "vma.h"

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
 * leave a prefix of the range changed.
 *
 * Return: 0 on success or a negative errno.
 */
int madvise_volatile(struct mm_struct *mm, unsigned long start, unsigned long end, int behavior)
{
	VMA_ITERATOR(vmi, mm, start);
	struct vm_area_struct *vma, *prev;
	int ret = 0;

	if (start >= TASK_SIZE || end > TASK_SIZE)
		return -EINVAL;

	if (mmap_write_lock_killable(mm))
		return -EINTR;

	ret = check_volatile_range(mm, start, end, behavior);
	if (ret)
		goto out;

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

out:
	mmap_write_unlock(mm);
	return ret;
}
