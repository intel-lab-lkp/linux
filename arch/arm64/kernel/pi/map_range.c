// SPDX-License-Identifier: GPL-2.0-only
// Copyright 2023 Google LLC
// Author: Ard Biesheuvel <ardb@google.com>

#include <linux/types.h>
#include <linux/sizes.h>

#include <asm/memory.h>
#include <asm/pgalloc.h>
#include <asm/pgtable.h>

#include "pi.h"

static inline u64 __init pte_get_oa(pte_t pte, int page_shift, bool oa52bit)
{
	pteval_t pv = pte_val(pte);

#ifdef CONFIG_ARM64_PA_BITS_52
	if (oa52bit) {
		if (early_page_size(page_shift) == SZ_64K)
			return (pv & GENMASK(47, 16)) |
			       ((pv & GENMASK(15, 12)) << 36);
		return (pv & GENMASK(49, 12)) | ((pv & GENMASK(9, 8)) << 42);
	}
#endif
	return pv & GENMASK(47, 12);
}

static inline u64 __init pte_prep_oa(u64 oa, int page_shift, bool oa52bit)
{
#ifdef CONFIG_ARM64_PA_BITS_52
	if (oa52bit) {
		if (early_page_size(page_shift) == SZ_64K)
			return (oa & GENMASK(47, 16)) |
			       ((oa >> 36) & GENMASK(15, 12));
		return (oa & GENMASK(49, 12)) | ((oa >> 42) & GENMASK(9, 8));
	}
#endif
	return oa;
}

static void __init mmuoff_data_clean(void)
{
	bool cache_ena = !!(read_sysreg(sctlr_el1) & SCTLR_ELx_C);

	if (cache_ena)
		dcache_clean_poc((unsigned long)__mmuoff_data_start,
				 (unsigned long)__mmuoff_data_end);
	else
		dcache_inval_poc((unsigned long)__mmuoff_data_start,
				 (unsigned long)__mmuoff_data_end);
}

static void __init __noreturn report_cpu_stuck(long val)
{
	val |= CPU_STUCK_IN_KERNEL;
	WRITE_ONCE(__early_cpu_boot_status, val);

	/* Ensure the visibility of the status update */
	dsb(ishst);
	mmuoff_data_clean();

	cpu_park_loop();
}

u64 __section(".mmuoff.data.read") tcr_boot_fields;

void __init set_tcr_boot_fields(u64 val)
{
	WRITE_ONCE(tcr_boot_fields, val);

	/* Ensure the visibility of the new value */
	dsb(ishst);
	mmuoff_data_clean();
}

/**
 * __map_range - Map a contiguous range of physical pages into virtual memory
 *
 * @pte:		Address of physical pointer to array of pages to
 *			allocate page tables from
 * @limit:		Physical address of end of page allocation array
 * @start:		Virtual address of the start of the range
 * @end:		Virtual address of the end of the range (exclusive)
 * @pa:			Physical address of the start of the range
 * @prot:		Access permissions of the range
 * @level:		Translation level for the mapping
 * @tbl:		The level @level page table to create the mappings in
 * @may_use_cont:	Whether the use of the contiguous attribute is allowed
 * @va_offset:		Offset between a physical page and its current mapping
 * 			in the VA space
 * @page_shift:		Page size (as a shift) to create page table for
 * @oa52bit:		Whether to store output addresses in 52-bit format
 */
static void __init __map_range(phys_addr_t *pte, u64 limit, u64 start, u64 end,
			       phys_addr_t pa, pgprot_t prot, int level,
			       pte_t *tbl, bool may_use_cont, u64 va_offset,
			       int page_shift, bool oa52bit)
{
	const u64 page_size = early_page_size(page_shift);
	const u64 page_mask = early_page_mask(page_shift);
	const u64 cont_pte_size = early_cont_pte_size(page_shift);
	const u64 ptrs_per_pte = early_ptrs_per_pte(page_shift);
	u64 cmask = (level == 3) ? cont_pte_size - 1 : U64_MAX;
	ptval_t protval = pgprot_val(prot) & ~PTE_TYPE_MASK;
	int lshift = (3 - level) * (page_shift - PTDESC_ORDER);
	u64 lmask = (page_size << lshift) - 1;

	start	&= page_mask;
	pa	&= page_mask;

	/* Advance tbl to the entry that covers start */
	tbl += (start >> (lshift + page_shift)) % ptrs_per_pte;

	/*
	 * Set the right block/page bits for this level unless we are
	 * clearing the mapping
	 */
	if (protval)
		protval |= (level == 2) ? PMD_TYPE_SECT : PTE_TYPE_PAGE;

	while (start < end) {
		u64 next = min((start | lmask) + 1, ALIGN(end, page_size));

		if (level < 2 || (level == 2 && (start | next | pa) & lmask)) {
			/*
			 * This chunk needs a finer grained mapping. Create a
			 * table mapping if necessary and recurse.
			 */
			if (pte_none(*tbl)) {
				u64 size = ptrs_per_pte * sizeof(pte_t);

				if (*pte + size > limit)
					report_cpu_stuck(
						CPU_STUCK_REASON_NO_PGTABLE_MEM);

				*tbl = __pte(pte_prep_oa(*pte, page_shift, oa52bit) |
					     PMD_TYPE_TABLE | PMD_TABLE_UXN);
				*pte += size;
			}
			__map_range(pte, limit, start, next, pa, prot, level + 1,
				    (pte_t *)(pte_get_oa(*tbl, page_shift, oa52bit) + va_offset),
				    may_use_cont, va_offset, page_shift, oa52bit);
		} else {
			/*
			 * Start a contiguous range if start and pa are
			 * suitably aligned
			 */
			if (((start | pa) & cmask) == 0 && may_use_cont)
				protval |= PTE_CONT;

			/*
			 * Clear the contiguous attribute if the remaining
			 * range does not cover a contiguous block
			 */
			if ((end & ~cmask) <= start)
				protval &= ~PTE_CONT;

			/* Put down a block or page mapping */
			*tbl = __pte(pte_prep_oa(pa, page_shift, oa52bit) |
				     protval);
		}
		pa += next - start;
		start = next;
		tbl++;
	}
}

/**
 * map_range - Map a contiguous range of physical pages into virtual memory
 *
 * As per __map_range(), except it uses the page_shift and oa52bit of the
 * currently tcr-installed granule size instead of passing explicitly.
 */
void __init map_range(phys_addr_t *pte, u64 limit, u64 start, u64 end,
		      phys_addr_t pa, pgprot_t prot, int level, pte_t *tbl,
		      bool may_use_cont, u64 va_offset)
{
	int page_shift = early_tcr_tg0_to_page_shift();
	bool oa52bit = false;

#ifdef CONFIG_ARM64_PA_BITS_52
	/*
	 * We can safely assume 52bit for 64K pages because if it turns out to
	 * be 48bit, its still safe to treat [51:48] as address bits because
	 * they are 0.
	 */
	if (early_page_size(page_shift) == SZ_64K)
		oa52bit = true;
	/*
	 * For 4K and 16K, on the other hand, those bits are used for something
	 * else when LPA2 is not explicitly enabled. Deliberately not using
	 * read_tcr() since it is marked pure, and at this point, the tcr is not
	 * yet stable.
	 */
	else if (read_sysreg(tcr_el1) & TCR_DS)
		oa52bit = true;
#endif

	__map_range(pte, limit, start, end, pa, prot, level, tbl, may_use_cont,
		    va_offset, page_shift, oa52bit);
}

/* Whether @page_shift is allowed by the compilation config and the HW. */
bool __init early_page_shift_supported(int page_shift)
{
	u64 mmfr0 = read_sysreg_s(SYS_ID_AA64MMFR0_EL1);
	u32 tgran64 = SYS_FIELD_GET(ID_AA64MMFR0_EL1, TGRAN64, mmfr0);
	u32 tgran16 = SYS_FIELD_GET(ID_AA64MMFR0_EL1, TGRAN16, mmfr0);
	u32 tgran4 = SYS_FIELD_GET(ID_AA64MMFR0_EL1, TGRAN4, mmfr0);

	if (page_shift < PAGE_SHIFT_MIN || page_shift > PAGE_SHIFT_MAX)
		return false;

	if (page_shift == ARM64_PAGE_SHIFT_64K)
		return tgran64 >= ID_AA64MMFR0_EL1_TGRAN64_SUPPORTED_MIN &&
		       tgran64 <= ID_AA64MMFR0_EL1_TGRAN64_SUPPORTED_MAX;

	if (page_shift == ARM64_PAGE_SHIFT_16K)
		return tgran16 >= ID_AA64MMFR0_EL1_TGRAN16_SUPPORTED_MIN &&
		       tgran16 <= ID_AA64MMFR0_EL1_TGRAN16_SUPPORTED_MAX;

	return page_shift == ARM64_PAGE_SHIFT_4K &&
	       tgran4 >= ID_AA64MMFR0_EL1_TGRAN4_SUPPORTED_MIN &&
	       tgran4 <= ID_AA64MMFR0_EL1_TGRAN4_SUPPORTED_MAX;
}

asmlinkage u64 __init probe_init_idmap_page_shift(void)
{
	u64 page_shift;

	/*
	 * Select the largest page size supported by the HW, which is also
	 * allowed by the compilation config.
	 */
	if (early_page_shift_supported(ARM64_PAGE_SHIFT_64K))
		page_shift = ARM64_PAGE_SHIFT_64K;
	else if (early_page_shift_supported(ARM64_PAGE_SHIFT_16K))
		page_shift = ARM64_PAGE_SHIFT_16K;
	else if (early_page_shift_supported(ARM64_PAGE_SHIFT_4K))
		page_shift = ARM64_PAGE_SHIFT_4K;
	else
		report_cpu_stuck(CPU_STUCK_REASON_NO_GRAN);

	/* Stash this for __cpu_setup to configure primary cpu's tcr_el1. */
	set_tcr_boot_fields(early_page_shift_to_tcr_tgx(page_shift));

	return page_shift;
}

asmlinkage phys_addr_t __init create_init_idmap(pgd_t *pg_dir, pgd_t *pg_end,
						 ptval_t clrmask, int page_shift)
{
	const u64 page_size = early_page_size(page_shift);
	phys_addr_t ptep = (phys_addr_t)pg_dir + page_size; /* MMU is off */
	pgprot_t text_prot = PAGE_KERNEL_ROX;
	pgprot_t data_prot = PAGE_KERNEL;

	pgprot_val(text_prot) &= ~clrmask;
	pgprot_val(data_prot) &= ~clrmask;

	/* MMU is off; pointer casts to phys_addr_t are safe */
	__map_range(&ptep, (u64)pg_end, (u64)_stext, (u64)__initdata_begin,
		    (phys_addr_t)_stext, text_prot,
		    IDMAP_ROOT_LEVEL(page_shift), (pte_t *)pg_dir, false, 0,
		    page_shift, false);
	__map_range(&ptep, (u64)pg_end, (u64)__initdata_begin, (u64)_end,
		    (phys_addr_t)__initdata_begin, data_prot,
		    IDMAP_ROOT_LEVEL(page_shift), (pte_t *)pg_dir, false, 0,
		    page_shift, false);

	return ptep;
}
