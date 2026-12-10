/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PGALLOC_H
#define _LINUX_PGALLOC_H

#include <linux/pgtable.h>
#include <asm/pgalloc.h>

/*
 * {pgd,p4d}_populate_kernel() are defined as macros to allow
 * compile-time optimization based on the configured page table levels.
 * Without this, linking may fail because callers (e.g., KASAN) may rely
 * on calls to these functions being optimized away when passing symbols
 * that exist only for certain page table levels.
 */
#define pgd_populate_kernel(addr, pgd, p4d)				\
	do {								\
		pgd_populate(&init_mm, pgd, p4d);			\
		if (ARCH_PAGE_TABLE_SYNC_MASK & PGTBL_PGD_MODIFIED)	\
			arch_sync_kernel_mappings(addr, addr);		\
	} while (0)

#define p4d_populate_kernel(addr, p4d, pud)				\
	do {								\
		p4d_populate(&init_mm, p4d, pud);			\
		if (ARCH_PAGE_TABLE_SYNC_MASK & PGTBL_P4D_MODIFIED)	\
			arch_sync_kernel_mappings(addr, addr);		\
	} while (0)

#if defined(CONFIG_MMU) && !defined(vmemmap_update_pmd)
/*
 * vmemmap_update_pmd - Populate a PMD that is in use by the vmemmap.
 * @addr: Base address of the remapped PMD.
 * @pmdp: Page table pointer to be overwritten.
 * @pgtable: Pointer to the page table that the new PMD will point to.
 *
 * This function is only to be used to update PMDs that map the vmemmap to
 * point to a page of already-populated PTEs that map the same pages.
 *
 * Implementations of this function must ensure that, while the update is taking
 * place, CPUs will not fault on the remapped virtual address range.
 * Architectures on which pmd_populate_kernel() does not guarantee this must
 * override this function. It is called with init_mm.page_table_lock held,
 * so it must not sleep.
 *
 * Return: 0 on success, or a negative error code if the PMD could not be
 * updated, in which case it must be left unchanged.
 */
static inline int vmemmap_update_pmd(unsigned long addr, pmd_t *pmdp,
				     pte_t *pgtable)
{
	pmd_populate_kernel(&init_mm, pmdp, pgtable);
	return 0;
}
#endif

#endif /* _LINUX_PGALLOC_H */
