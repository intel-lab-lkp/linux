// SPDX-License-Identifier: GPL-2.0-only
// Copyright 2023 Google LLC
// Author: Ard Biesheuvel <ardb@google.com>

#include <linux/init.h>
#include <linux/libfdt.h>
#include <linux/linkage.h>
#include <linux/types.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include <asm/memory.h>
#include <asm/pgalloc.h>
#include <asm/pgtable.h>
#include <asm/tlbflush.h>

#include "pi.h"

extern const u8 __eh_frame_start[], __eh_frame_end[];

extern void idmap_cpu_replace_ttbr1(phys_addr_t pgdir);

static void __init map_segment(pgd_t *pg_dir, phys_addr_t *pgd, u64 limit,
			       u64 va_offset, void *start, void *end,
			       pgprot_t prot, bool may_use_cont, int root_level)
{
	map_range(pgd, limit, ((u64)start + va_offset) & ~PAGE_OFFSET,
		  ((u64)end + va_offset) & ~PAGE_OFFSET, (u64)start,
		  prot, root_level, (pte_t *)pg_dir, may_use_cont, 0);
}

static void __init unmap_segment(pgd_t *pg_dir, u64 va_offset, void *start,
				 void *end, int root_level)
{
	map_segment(pg_dir, NULL, 0, va_offset, start, end, __pgprot(0),
		    false, root_level);
}

static void __init map_kernel(u64 kaslr_offset, u64 va_offset, int root_level)
{
	bool enable_scs = IS_ENABLED(CONFIG_UNWIND_PATCH_PAC_INTO_SCS);
	bool twopass = IS_ENABLED(CONFIG_RELOCATABLE);
	phys_addr_t pgdp = (phys_addr_t)init_pg_dir + PAGE_SIZE;
	u64 limit = (u64)init_pg_end;
	pgprot_t text_prot = PAGE_KERNEL_ROX;
	pgprot_t data_prot = PAGE_KERNEL;
	pgprot_t prot;

	/*
	 * External debuggers may need to write directly to the text mapping to
	 * install SW breakpoints. Allow this (only) when explicitly requested
	 * with rodata=off.
	 */
	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_RODATA_OFF))
		text_prot = PAGE_KERNEL_EXEC;

	/*
	 * We only enable the shadow call stack dynamically if we are running
	 * on a system that does not implement PAC or BTI. PAC and SCS provide
	 * roughly the same level of protection, and BTI relies on the PACIASP
	 * instructions serving as landing pads, preventing us from patching
	 * those instructions into something else.
	 */
	if (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL) && cpu_has_pac())
		enable_scs = false;

	if (IS_ENABLED(CONFIG_ARM64_BTI_KERNEL) && cpu_has_bti()) {
		enable_scs = false;

		/*
		 * If we have a CPU that supports BTI and a kernel built for
		 * BTI then mark the kernel executable text as guarded pages
		 * now so we don't have to rewrite the page tables later.
		 */
		text_prot = __pgprot_modify(text_prot, PTE_GP, PTE_GP);
	}

	/* Map all code read-write on the first pass if needed */
	twopass |= enable_scs;
	prot = twopass ? data_prot : text_prot;

	/*
	 * [_stext, _text) isn't executed after boot and contains some
	 * non-executable, unpredictable data, so map it non-executable.
	 */
	map_segment(init_pg_dir, &pgdp, limit, va_offset, _text, _stext,
		    data_prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, limit, va_offset, _stext, _etext, prot,
		    !twopass, root_level);
	map_segment(init_pg_dir, &pgdp, limit, va_offset, __start_rodata,
		    __inittext_begin, data_prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, limit, va_offset, __inittext_begin,
		    __inittext_end, prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, limit, va_offset, __initdata_begin,
		    __initdata_end, data_prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, limit, va_offset, _data, _end,
		    data_prot, true, root_level);
	dsb(ishst);

	idmap_cpu_replace_ttbr1((phys_addr_t)init_pg_dir);

	if (twopass) {
		if (IS_ENABLED(CONFIG_RELOCATABLE))
			relocate_kernel(kaslr_offset);

		if (enable_scs) {
			scs_patch(__eh_frame_start + va_offset,
				  __eh_frame_end - __eh_frame_start, false);
			asm("ic ialluis");

			dynamic_scs_is_enabled = true;
		}

		/*
		 * Unmap the text region before remapping it, to avoid
		 * potential TLB conflicts when creating the contiguous
		 * descriptors.
		 */
		unmap_segment(init_pg_dir, va_offset, _stext, _etext,
			      root_level);
		dsb(ishst);
		isb();
		__tlbi(vmalle1);
		isb();

		/*
		 * Remap these segments with different permissions
		 * No new page table allocations should be needed
		 */
		map_segment(init_pg_dir, NULL, 0, va_offset, _stext, _etext,
			    text_prot, true, root_level);
		map_segment(init_pg_dir, NULL, 0, va_offset, __inittext_begin,
			    __inittext_end, text_prot, false, root_level);
	}

	/* Copy the root page table to its final location */
	memcpy((void *)swapper_pg_dir + va_offset, init_pg_dir, PAGE_SIZE);
	dsb(ishst);
	idmap_cpu_replace_ttbr1((phys_addr_t)swapper_pg_dir);
}

static void noinline __section(".idmap.text") set_ttbr0(phys_addr_t ttbr,
							bool use_lpa2,
							int page_shift)
{
	u64 sctlr = read_sysreg(sctlr_el1);
	u64 tcr = read_sysreg(tcr_el1);
	u64 boot_fields = early_page_shift_to_tcr_tgx(page_shift);

	if (use_lpa2) {
		u64 mmfr0 = read_sysreg(id_aa64mmfr0_el1);
		u64 parange = cpuid_feature_extract_unsigned_field(mmfr0,
				ID_AA64MMFR0_EL1_PARANGE_SHIFT);

		boot_fields |= TCR_EL1_DS;
		tcr &= ~TCR_EL1_IPS_MASK;
		tcr |= parange << TCR_EL1_IPS_SHIFT;
	}

	tcr &= ~(TCR_EL1_TG0_MASK | TCR_EL1_TG1_MASK | TCR_EL1_DS);
	tcr |= boot_fields;

	asm("	msr	sctlr_el1, %0		;"
	    "	isb				;"
	    "   msr     ttbr0_el1, %1		;"
	    "   msr     tcr_el1, %2		;"
	    "	isb				;"
	    "	tlbi    vmalle1			;"
	    "	dsb     nsh			;"
	    "	isb				;"
	    "	msr     sctlr_el1, %3		;"
	    "	isb				;"
	    ::	"r"(sctlr & ~SCTLR_ELx_M), "r"(ttbr), "r"(tcr), "r"(sctlr));

	/* Stash this for __cpu_setup to configure secondary cpus' tcr_el1. */
	set_tcr_boot_fields(boot_fields);
}

static void __init remap_idmap(bool use_lpa2, int page_shift)
{
	/* clear the bits that change meaning once LPA2 is turned on */
	ptval_t mask = use_lpa2 ? PTE_SHARED : 0;

	/*
	 * For LPA2, We have to clear bits [9:8] in all block or page descriptors
	 * in the initial ID map, as otherwise they will be (mis)interpreted as
	 * physical address bits once we flick the LPA2 switch (TCR.DS). Since
	 * we cannot manipulate live descriptors in that way without creating
	 * potential TLB conflicts, let's create another temporary ID map in a
	 * LPA2 compatible fashion, and update the initial ID map while running
	 * from that.
	 */
	create_init_idmap(init_pg_dir, init_pg_end, mask, page_shift);
	dsb(ishst);
	set_ttbr0((phys_addr_t)init_pg_dir, use_lpa2, page_shift);

	/*
	 * Recreate the initial ID map with new page size and, if LPA2 is in
	 * use, bits [9:8] cleared.
	 */
	memset(init_idmap_pg_dir, 0,
	       (char *)init_idmap_pg_end - (char *)init_idmap_pg_dir);

	create_init_idmap(init_idmap_pg_dir, init_idmap_pg_end, mask, page_shift);
	dsb(ishst);

	/* switch back to the updated initial ID map */
	set_ttbr0((phys_addr_t)init_idmap_pg_dir, use_lpa2, page_shift);

	/* wipe the temporary ID map from memory */
	memset(init_pg_dir, 0, (char *)init_pg_end - (char *)init_pg_dir);
}

static void *__init map_fdt(phys_addr_t fdt, int page_shift)
{
	static u8 ptes[INIT_IDMAP_FDT_SIZE_MAX] __initdata __aligned(PAGE_SIZE_MAX);
	static bool first_time __initdata = true;
	u64 limit = (u64)&ptes[INIT_IDMAP_FDT_SIZE_MAX];
	phys_addr_t efdt = fdt + MAX_FDT_SIZE;
	phys_addr_t ptep = (phys_addr_t)ptes; /* We're idmapped when called */

	if (!first_time)
		memset(ptes, 0, sizeof(ptes));
	first_time = false;

	/*
	 * Map up to MAX_FDT_SIZE bytes, but avoid overlap with
	 * the kernel image.
	 */
	map_range(&ptep, limit, fdt,
		  (u64)_text > fdt ? min((u64)_text, efdt) : efdt,
		  fdt, PAGE_KERNEL, IDMAP_ROOT_LEVEL(page_shift),
		  (pte_t *)init_idmap_pg_dir, false, 0);
	dsb(ishst);
	isb();

	return (void *)fdt;
}

/*
 * PI version of the Cavium Eratum 27456 detection, which makes it
 * impossible to use non-global mappings.
 */
static bool __init ng_mappings_allowed(void)
{
	static const struct midr_range cavium_erratum_27456_cpus[] __initconst = {
		/* Cavium ThunderX, T88 pass 1.x - 2.1 */
		MIDR_RANGE(MIDR_THUNDERX, 0, 0, 1, 1),
		/* Cavium ThunderX, T81 pass 1.0 */
		MIDR_REV(MIDR_THUNDERX_81XX, 0, 0),
		{},
	};

	for (const struct midr_range *r = cavium_erratum_27456_cpus; r->model; r++) {
		if (midr_is_cpu_model_range(read_cpuid_id(), r->model,
					    r->rv_min, r->rv_max))
			return false;
	}

	return true;
}

#ifdef CONFIG_ARM64_BOOT_TIME_PAGE_SIZE
static void __init ptg_init(int page_shift)
{
	ptg_pgtable_levels =
		__ARM64_HW_PGTABLE_LEVELS(page_shift, CONFIG_ARM64_VA_BITS);

	ptg_pgdir_shift = __ARM64_HW_PGTABLE_LEVEL_SHIFT(page_shift,
				4 - ptg_pgtable_levels);

	ptg_p4d_shift = ptg_pgtable_levels >= 5 ?
				__ARM64_HW_PGTABLE_LEVEL_SHIFT(page_shift, 0) :
				ptg_pgdir_shift;

	ptg_pud_shift = ptg_pgtable_levels >= 4 ?
				__ARM64_HW_PGTABLE_LEVEL_SHIFT(page_shift, 1) :
				ptg_pgdir_shift;

	ptg_pmd_shift = ptg_pgtable_levels >= 3 ?
				__ARM64_HW_PGTABLE_LEVEL_SHIFT(page_shift, 2) :
				ptg_pgdir_shift;

	ptg_page_shift = page_shift;

	switch (page_shift) {
	case ARM64_PAGE_SHIFT_64K:
		ptg_cont_pte_shift = ptg_page_shift + 5;
		ptg_cont_pmd_shift = ptg_pmd_shift + 5;
		break;
	case ARM64_PAGE_SHIFT_16K:
		ptg_cont_pte_shift = ptg_page_shift + 7;
		ptg_cont_pmd_shift = ptg_pmd_shift + 5;
		break;
	default: /* ARM64_PAGE_SHIFT_4K */
		ptg_cont_pte_shift = ptg_page_shift + 4;
		ptg_cont_pmd_shift = ptg_pmd_shift + 4;
	}
}
#else /* CONFIG_ARM64_BOOT_TIME_PAGE_SIZE */
static inline void ptg_init(int page_shift)
{
}
#endif /* CONFIG_ARM64_BOOT_TIME_PAGE_SIZE */

asmlinkage void __init early_map_kernel(u64 boot_status, phys_addr_t fdt)
{
	static char const chosen_str[] __initconst = "/chosen";
	u64 early_page_shift = early_tcr_tg0_to_page_shift();
	u64 va_base, pa_base = (u64)&_text;
	u64 kaslr_offset = pa_base % MIN_KIMG_ALIGN;
	int va_bits = VA_BITS;
	bool use_lpa2 = false;
	int root_level;
	int page_shift;
	int chosen;
	void *fdt_mapped = map_fdt(fdt, early_page_shift);

	/* Clear BSS and the initial page tables */
	memset(__bss_start, 0, (char *)init_pg_end - (char *)__bss_start);

	/* Parse the command line for CPU feature overrides */
	chosen = fdt_path_offset(fdt_mapped, chosen_str);
	init_feature_override(boot_status, fdt_mapped, chosen);

	/*
	 * Get page_shift from cmdline, falling back to the configured default
	 * and then to early_page_shift.
	 */
	page_shift = arm64_pageshift_cmdline();
	if (!page_shift && IS_ENABLED(CONFIG_ARM64_BOOT_TIME_PAGE_SIZE) &&
	    early_page_shift_supported(CONFIG_ARM64_BOOT_TIME_PAGE_SHIFT_DEFAULT))
		page_shift = CONFIG_ARM64_BOOT_TIME_PAGE_SHIFT_DEFAULT;
	if (!page_shift)
		page_shift = early_page_shift;

	ptg_init(page_shift);

	if (va_bits > 48) {
		u64 page_size = early_page_size(page_shift);

		if (page_size == SZ_64K) {
			if (!cpu_has_lva(page_size))
				va_bits = VA_BITS_MIN;
		} else {
			use_lpa2 = cpu_has_lpa2(page_size);
			if (!use_lpa2)
				va_bits = VA_BITS_MIN;
		}
	}

	if (va_bits > VA_BITS_MIN)
		sysreg_clear_set(tcr_el1, TCR_EL1_T1SZ_MASK, TCR_T1SZ(va_bits));

	/*
	 * This will update tg0/tg1 in tcr for the final page size. After this,
	 * PAGE_SIZE and friends can be used safely. kaslr_early_init(), below,
	 * is the first such user.
	 */
	if (use_lpa2 || page_shift != early_page_shift) {
		remap_idmap(use_lpa2, page_shift);
		map_fdt(fdt, page_shift);
	}

	/*
	 * The virtual KASLR displacement modulo 2MiB is decided by the
	 * physical placement of the image, as otherwise, we might not be able
	 * to create the early kernel mapping using 2 MiB block descriptors. So
	 * take the low bits of the KASLR offset from the physical address, and
	 * fill in the high bits from the seed.
	 */
	if (IS_ENABLED(CONFIG_RANDOMIZE_BASE)) {
		u64 kaslr_seed = kaslr_early_init(fdt_mapped, chosen);

		if (kaslr_seed && kaslr_requires_kpti())
			arm64_use_ng_mappings = ng_mappings_allowed();

		kaslr_offset |= kaslr_seed & ~(MIN_KIMG_ALIGN - 1);
	}

	va_base = KIMAGE_VADDR + kaslr_offset;
	root_level = 4 - PGTABLE_LEVELS(page_shift, va_bits);
	map_kernel(kaslr_offset, va_base - pa_base, root_level);
}
