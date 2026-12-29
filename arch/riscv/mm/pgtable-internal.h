/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RISCV_MM_PGTABLE_INTERNAL_H
#define _RISCV_MM_PGTABLE_INTERNAL_H

#include <linux/pgtable.h>
#include <asm/kasan.h>

#ifdef CONFIG_MMU
enum kernel_map_type {
	KERNEL_MAP_DEFAULT,
	KERNEL_MAP_LINEAR,
	KERNEL_MAP_IMAGE,
};

static inline pgprot_t kernel_table_prot(enum kernel_map_type type,
					 unsigned long va, unsigned long size,
					 pgprot_t prot)
{
#ifdef CONFIG_RISCV_NONLEAF_G
	unsigned long flags = pgprot_val(prot);
	unsigned long start = va & ~(size - 1);
	unsigned long last = va | (size - 1);

	if (!(flags & _PAGE_PRESENT) || !(flags & _PAGE_GLOBAL) ||
	    !(flags & _PAGE_LEAF) || (flags & _PAGE_USER))
		return PAGE_TABLE;

	/*
	 * Only the 1 GiB slot containing the final kernel image is
	 * eligible. Larger entries can also cover the KASAN shadow.
	 */
	if (type == KERNEL_MAP_IMAGE && size == PUD_SIZE &&
	    start == (kernel_map.virt_addr & PUD_MASK))
		return __pgprot(_PAGE_TABLE | _PAGE_GLOBAL);

	/*
	 * G applies to all descendants. Require the entire entry to lie
	 * within the linear map and below the KASAN shadow, which can
	 * overlap the last nominal linear map PGD slot on Sv57.
	 */
	if (type == KERNEL_MAP_LINEAR && start >= PAGE_OFFSET &&
	    last < PAGE_OFFSET + KERN_VIRT_SIZE && last < KASAN_SHADOW_START)
		return __pgprot(_PAGE_TABLE | _PAGE_GLOBAL);
#endif /* CONFIG_RISCV_NONLEAF_G */
	return PAGE_TABLE;
}

#endif /* CONFIG_MMU */
#endif /* _RISCV_MM_PGTABLE_INTERNAL_H */
