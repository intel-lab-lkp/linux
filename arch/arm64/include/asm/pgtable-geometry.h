/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ASM_PGTABLE_GEOMETRY_H
#define ASM_PGTABLE_GEOMETRY_H

#define ARM64_PAGE_SHIFT_4K	12
#define ARM64_PAGE_SHIFT_16K	14
#define ARM64_PAGE_SHIFT_64K	16

#define PAGE_SHIFT_MIN		CONFIG_PAGE_SHIFT
#define PAGE_SIZE_MIN		(_AC(1, UL) << PAGE_SHIFT_MIN)
#define PAGE_MASK_MIN		(~(PAGE_SIZE_MIN-1))

#define PAGE_SHIFT_MAX		CONFIG_PAGE_SHIFT
#define PAGE_SIZE_MAX		(_AC(1, UL) << PAGE_SHIFT_MAX)
#define PAGE_MASK_MAX		(~(PAGE_SIZE_MAX-1))

#include <asm-generic/pgtable-geometry.h>

#define ptg_page_shift		CONFIG_PAGE_SHIFT
#define ptg_pmd_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(2)
#define ptg_pud_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(1)
#define ptg_p4d_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(0)
#define ptg_pgdir_shift		ARM64_HW_PGTABLE_LEVEL_SHIFT(4 - CONFIG_PGTABLE_LEVELS)
#define ptg_cont_pte_shift	(CONFIG_ARM64_CONT_PTE_SHIFT + PAGE_SHIFT)
#define ptg_cont_pmd_shift	(CONFIG_ARM64_CONT_PMD_SHIFT + PMD_SHIFT)
#define ptg_pgtable_levels	CONFIG_PGTABLE_LEVELS

#endif /* ASM_PGTABLE_GEOMETRY_H */
