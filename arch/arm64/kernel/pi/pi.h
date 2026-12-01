// SPDX-License-Identifier: GPL-2.0-only
// Copyright 2023 Google LLC
// Author: Ard Biesheuvel <ardb@google.com>

#include <linux/types.h>

#define __prel64_initconst	__section(".init.rodata.prel64")

#define PREL64(type, name)	union { type *name; prel64_t name ## _prel; }

#define prel64_pointer(__d)	(typeof(__d))prel64_to_pointer(&__d##_prel)

typedef volatile signed long prel64_t;

static inline void *prel64_to_pointer(const prel64_t *offset)
{
	if (!*offset)
		return NULL;
	return (void *)offset + *offset;
}

extern bool dynamic_scs_is_enabled;

extern pgd_t init_idmap_pg_dir[], init_idmap_pg_end[];
extern pgd_t init_pg_dir[], init_pg_end[];

static inline u64 early_page_size(int page_shift)
{
	return 1UL << page_shift;
}

static inline u64 early_page_mask(int page_shift)
{
	return ~(early_page_size(page_shift) - 1);
}

static inline u64 early_cont_pte_size(int page_shift)
{
	switch (page_shift) {
	case 16: /* 64K */
	case 14: /* 16K */
		return SZ_2M;
	default: /* 12 4K */
		return SZ_64K;
	}
}

static inline u64 early_ptrs_per_pte(int page_shift)
{
	return 1UL << (page_shift - 3);
}

static inline int early_tcr_tg0_to_page_shift(void)
{
	/*
	 * Deliberately not using read_tcr() since it is marked pure, and at
	 * this point, the tcr is not yet stable.
	 */
	u64 tg0 = read_sysreg(tcr_el1) & TCR_TG0_MASK;

	switch (tg0) {
	case TCR_TG0_64K:
		return 16;
	case TCR_TG0_16K:
		return 14;
	default: /* TCR_TG0_4K */
		return 12;
	}
}

static inline u64 early_page_shift_to_tcr_tgx(int page_shift)
{
	switch (early_page_size(page_shift)) {
	case SZ_64K:
		return TCR_TG0_64K | TCR_TG1_64K;
	case SZ_16K:
		return TCR_TG0_16K | TCR_TG1_16K;
	default:
		return TCR_TG0_4K | TCR_TG1_4K;
	}
}

void init_feature_override(u64 boot_status, const void *fdt, int chosen);
u64 kaslr_early_init(void *fdt, int chosen);
void relocate_kernel(u64 offset);
int scs_patch(const u8 eh_frame[], int size, bool skip_dry_run);

void map_range(phys_addr_t *pte, u64 limit, u64 start, u64 end,
	       phys_addr_t pa, pgprot_t prot, int level, pte_t *tbl,
	       bool may_use_cont, u64 va_offset);

asmlinkage void early_map_kernel(u64 boot_status, phys_addr_t fdt);

void set_tcr_boot_fields(u64 val);
bool early_page_shift_supported(int page_shift);
asmlinkage u64 probe_init_idmap_page_shift(void);
asmlinkage phys_addr_t create_init_idmap(pgd_t *pgd, pgd_t *pg_end,
					 ptval_t clrmask, int page_shift);
