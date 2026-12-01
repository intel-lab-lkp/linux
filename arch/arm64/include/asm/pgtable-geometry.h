/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ASM_PGTABLE_GEOMETRY_H
#define ASM_PGTABLE_GEOMETRY_H

#define ARM64_PAGE_SHIFT_4K	12
#define ARM64_PAGE_SHIFT_16K	14
#define ARM64_PAGE_SHIFT_64K	16

#ifdef CONFIG_ARM64_BOOT_TIME_PAGE_SIZE
#define PAGE_SHIFT_MIN		ARM64_PAGE_SHIFT_4K
#define PAGE_SHIFT_MAX		ARM64_PAGE_SHIFT_64K
#else /* CONFIG_ARM64_BOOT_TIME_PAGE_SIZE */
#define PAGE_SHIFT_MIN		CONFIG_PAGE_SHIFT
#define PAGE_SHIFT_MAX		CONFIG_PAGE_SHIFT
#endif /* CONFIG_ARM64_BOOT_TIME_PAGE_SIZE */

#define PAGE_SIZE_MIN		(_AC(1, UL) << PAGE_SHIFT_MIN)
#define PAGE_MASK_MIN		(~(PAGE_SIZE_MIN-1))
#define PAGE_SIZE_MAX		(_AC(1, UL) << PAGE_SHIFT_MAX)
#define PAGE_MASK_MAX		(~(PAGE_SIZE_MAX-1))

#include <asm-generic/pgtable-geometry.h>

#ifdef CONFIG_ARM64_BOOT_TIME_PAGE_SIZE
#ifndef __ASSEMBLY__
extern int ptg_page_shift;
extern int ptg_pmd_shift;
extern int ptg_pud_shift;
extern int ptg_p4d_shift;
extern int ptg_pgdir_shift;
extern int ptg_cont_pte_shift;
extern int ptg_cont_pmd_shift;
extern int ptg_pgtable_levels;
#endif /* __ASSEMBLY__ */
#else /* CONFIG_ARM64_BOOT_TIME_PAGE_SIZE */
#define ptg_page_shift		CONFIG_PAGE_SHIFT
#define ptg_pmd_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(2)
#define ptg_pud_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(1)
#define ptg_p4d_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(0)
#define ptg_pgdir_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(4 - CONFIG_PGTABLE_LEVELS)
#define ptg_cont_pte_shift	(CONFIG_ARM64_CONT_PTE_SHIFT + PAGE_SHIFT)
#define ptg_cont_pmd_shift	(CONFIG_ARM64_CONT_PMD_SHIFT + PMD_SHIFT)
#define ptg_pgtable_levels	CONFIG_PGTABLE_LEVELS
#endif /* CONFIG_ARM64_BOOT_TIME_PAGE_SIZE */

#endif /* ASM_PGTABLE_GEOMETRY_H */
