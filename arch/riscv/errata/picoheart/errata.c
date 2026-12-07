// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Picoheart (SG) Pte. Ltd.
 *
 * Author: Yicong Yang <yang.yicong@picoheart.com>
 */

#include <linux/align.h>
#include <linux/cacheflush.h>
#include <linux/cleanup.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/memory.h>
#include <linux/mm_types.h>
#include <linux/mmap_lock.h>
#include <linux/signal.h>
#include <linux/string.h>
#include <asm/asm-extable.h>
#include <asm/alternative.h>
#include <asm/cpufeature.h>
#include <asm/dma-noncoherent.h>
#include <asm/entry-common.h>
#include <asm/errata_list.h>
#include <asm/insn.h>
#include <asm/insn-def.h>
#include <asm/text-patching.h>
#include <asm/uaccess.h>
#include <asm/vendor_extensions.h>
#include <asm/vendorid_list.h>

#ifdef CONFIG_ERRATA_PICOHEART_CBO_CLEAN

static bool insn_is_cbo_clean_flush(u32 insn_buf)
{
	u32 rd, opcode, funct3, funct12;

	/* CBO instructions don't have compressed variants */
	if (GET_INSN_LENGTH(insn_buf) != 4)
		return false;

	rd = RV_EXTRACT_RD_REG(insn_buf);
	opcode = insn_buf & __INSN_OPCODE_MASK;
	funct3 = insn_buf & RV_INSN_FUNCT3_MASK;
	funct12 = insn_buf & RV_INSN_FUNCT12_MASK;

	if (rd != 0 || opcode != RVG_OPCODE_MISC_MEM ||
	    funct3 != RV_ENCODE_FUNCT3(CBO) ||
	    (funct12 != RV_ENCODE_FUNCT12(CBO_CLEAN) &&
	     funct12 != RV_ENCODE_FUNCT12(CBO_FLUSH)))
		return false;

	return true;
}

static void cbo_clean_fault_sigsegv(struct pt_regs *regs, unsigned long addr,
				    unsigned long cause, int code)
{
	regs->badaddr = addr;
	regs->cause = cause;
	current->thread.bad_cause = cause;
	do_trap(regs, SIGSEGV, code, addr);
}

bool riscv_picoheart_illegal_insn_handler(struct pt_regs *regs)
{
	unsigned long insn = regs->badaddr;
	unsigned long addr, cause, flags;
	unsigned long epc = regs->epc;
	void __user *line_addr;
	int ret = 0;
	u32 rs1;

	if (!insn) {
		if (get_insn(regs, epc, &insn))
			return false;
	}

	if (!insn_is_cbo_clean_flush(insn))
		return false;

	rs1 = RV_EXTRACT_RS1_REG(insn);
	addr = rs1 ? ((unsigned long *)regs)[rs1] : 0;
	line_addr = (void __user *)ALIGN_DOWN(addr, riscv_cbom_block_size);

	/*
	 * The affected CPU revision lacks Supm, so rs1 already holds the
	 * effective address. Check that the entire cache block is in the
	 * user address range.
	 */
	if (!access_ok(line_addr, riscv_cbom_block_size)) {
		cbo_clean_fault_sigsegv(regs, addr, EXC_STORE_PAGE_FAULT, SEGV_MAPERR);
		return true;
	}

	/*
	 * Disable the page fault as the nofault path records the cause before
	 * the fixup. Otherwise a stale cause could be record if a fatal signal
	 * arrives during the page fault.
	 */
	local_irq_save(flags);
	pagefault_disable();
	__enable_user_access();
	asm volatile("\n"
		"1:	\n"
		CBO_FLUSH(%[addr])
		"2:	\n"
		_ASM_EXTABLE_UACCESS_ERR(1b, 2b, %[err])
	: [err] "+r" (ret)
	: [addr] "r" (untagged_addr(addr))
	: "memory");
	__disable_user_access();

	/* Save the cause when interrupt is disabled to avoid override */
	if (ret)
		cause = current->thread.bad_cause;

	pagefault_enable();
	local_irq_restore(flags);

	if (!ret) {
		/* Resume after a successful emulation */
		regs->epc += GET_INSN_LENGTH(insn);
		return true;
	} else if (cause == EXC_STORE_ACCESS) {
		cbo_clean_fault_sigsegv(regs, addr, cause, SEGV_ACCERR);
		return true;
	} else if (cause == EXC_STORE_PAGE_FAULT) {
		/* For other fault cases reuse the general fault routine to help */
		regs->badaddr = addr;
		regs->cause = cause;
		handle_page_fault(regs);
		return true;
	}

	return false;
}

static void picoheart_errata_cache_wback(phys_addr_t paddr, size_t size)
{
	void *vaddr = phys_to_virt(paddr);

	ALT_CMO_OP(FLUSH, vaddr, size, riscv_cbom_block_size);
}

/*
 * The errata only affects the cbo.clean (wback) so use standard operations
 * for other semantic.
 */
static const struct riscv_nonstd_cache_ops picoheart_errata_cmo_ops = {
	.wback = &picoheart_errata_cache_wback,
};

DEFINE_STATIC_KEY_FALSE(has_picoheart_cbo_clean_errata);

static void picoheart_errata_probe_cbo_clean(unsigned int stage,
					     unsigned long archid,
					     unsigned long impid)
{
	if (stage != RISCV_ALTERNATIVES_BOOT)
		return;

	if (!riscv_isa_extension_available(NULL, ZICBOM))
		return;

	if (archid != 0x804a555049544552 || impid != 0x100)
		return;

	/* Provide cache ops only when Zicbom is enabled in kernel space */
	if (IS_ENABLED(CONFIG_RISCV_ISA_ZICBOM)) {
		riscv_noncoherent_supported();
		riscv_noncoherent_register_cache_ops(&picoheart_errata_cmo_ops);
	}

	static_branch_enable(&has_picoheart_cbo_clean_errata);
}

#else /* CONFIG_ERRATA_PICOHEART_CBO_CLEAN */

static void picoheart_errata_probe_cbo_clean(unsigned int stage,
					     unsigned long archid,
					     unsigned long impid)
{ }

#endif /* CONFIG_ERRATA_PICOHEART_CBO_CLEAN */

static u32 picoheart_errata_probe(unsigned int stage, unsigned long archid,
				  unsigned long impid)
{
	picoheart_errata_probe_cbo_clean(stage, archid, impid);
	return 0;
}

void picoheart_errata_patch_func(struct alt_entry *begin, struct alt_entry *end,
				 unsigned long archid, unsigned long impid,
				 unsigned int stage)
{
	struct alt_entry *alt;
	void *oldptr, *altptr;
	u32 cpu_req_errata;
	u32 tmp;

	BUILD_BUG_ON(ERRATA_PICOHEART_NUMBER >= RISCV_VENDOR_EXT_ALTERNATIVES_BASE);

	if (stage == RISCV_ALTERNATIVES_EARLY_BOOT)
		return;

	cpu_req_errata = picoheart_errata_probe(stage, archid, impid);
	for (alt = begin; alt < end; alt++) {
		if (alt->vendor_id != PICOHEART_VENDOR_ID ||
		    alt->patch_id >= ERRATA_PICOHEART_NUMBER)
			continue;

		tmp = (1U << alt->patch_id);
		if (cpu_req_errata & tmp) {
			oldptr = ALT_OLD_PTR(alt);
			altptr = ALT_ALT_PTR(alt);

			guard(mutex)(&text_mutex);
			patch_text_nosync(oldptr, altptr, alt->alt_len);
		}
	}
}
