// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 ARM Ltd.
 */

#include <linux/cache.h>
#include <asm/pgtable-geometry.h>

/*
 * TODO: These should be __ro_after_init, but we need to write to them from the
 * pi code where they are mapped in the early page table as read-only.
 * __ro_after_init doesn't become writable until later when the swapper pgtable
 * is fully set up. We should update the early page table to map __ro_after_init
 * as read-write.
 */

int ptg_page_shift __read_mostly;
EXPORT_SYMBOL(ptg_page_shift);
int ptg_pmd_shift __read_mostly;
EXPORT_SYMBOL(ptg_pmd_shift);
int ptg_pud_shift __read_mostly;
EXPORT_SYMBOL(ptg_pud_shift);
int ptg_p4d_shift __read_mostly;
EXPORT_SYMBOL(ptg_p4d_shift);
int ptg_pgdir_shift __read_mostly;
EXPORT_SYMBOL(ptg_pgdir_shift);
int ptg_cont_pte_shift __read_mostly;
EXPORT_SYMBOL(ptg_cont_pte_shift);
int ptg_cont_pmd_shift __read_mostly;
EXPORT_SYMBOL(ptg_cont_pmd_shift);
int ptg_pgtable_levels __read_mostly;
EXPORT_SYMBOL(ptg_pgtable_levels);
