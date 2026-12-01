// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 ARM Ltd.
 */

#include <linux/cache.h>
#include <asm/pgtable-geometry.h>

int ptg_page_shift __ro_after_init;
int ptg_pmd_shift __ro_after_init;
int ptg_pud_shift __ro_after_init;
int ptg_p4d_shift __ro_after_init;
int ptg_pgdir_shift __ro_after_init;
int ptg_cont_pte_shift __ro_after_init;
int ptg_cont_pmd_shift __ro_after_init;
int ptg_pgtable_levels __ro_after_init;
