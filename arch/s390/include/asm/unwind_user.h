/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_S390_UNWIND_USER_H
#define _ASM_S390_UNWIND_USER_H

#ifdef CONFIG_UNWIND_USER

#include <linux/array_size.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/nospec.h>
#include <linux/sched.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/unwind_dwarf_cfi.h>
#include <linux/unwind_user_types.h>
#include <asm/fpu.h>
#include <asm/ptrace.h>

static_assert(offsetof(struct unwind_user_regs, fp) ==
	      offsetof(struct unwind_user_regs, gprs[11]));
static_assert(offsetof(struct unwind_user_regs, ra) ==
	      offsetof(struct unwind_user_regs, gprs[14]));
static_assert(offsetof(struct unwind_user_regs, sp) ==
	      offsetof(struct unwind_user_regs, gprs[15]));

/**
 * unwind_user_word_size() - Return the user-space word size in bytes on s390
 * @regs: User-mode register state.
 *
 * Return: Always 8. 32-bit compat is no longer supported on s390.
 */
static inline int unwind_user_word_size(struct pt_regs *regs)
{
	return 8;
}

/**
 * unwind_user_init_regs() - Populate the register state from @regs
 * @state: Unwind state to populate.
 * @regs: User-mode register state.
 *
 * Copy all GPRs, which includes the SP (r15), the preferred frame pointer
 * (r11), and the link register (r14).  s390 has no HAVE_UNWIND_USER_FP, but
 * CFI may define the CFA relative to r11.  FPRs are saved lazily in
 * unwind_user_get_reg() only when a leaf function actually references an FPR
 * via DW_CFA_register.
 */
static inline void unwind_user_init_regs(struct unwind_user_state *state,
					 struct pt_regs *regs)
{
	memcpy(state->gprs, regs->gprs, sizeof(state->gprs));
	state->fprs_valid = false;
	state->sp_valid = true;
	state->ra_valid = true;
	state->regs_valid = true;
}

#define unwind_user_init_regs unwind_user_init_regs

/**
 * unwind_user_cfi_arch() - Populate s390 64-bit (s390x) DWARF register numbers
 * @ws: User word size in bytes (8).
 * @arch: Output DWARF CFI architecture descriptor.
 *
 * On s390, the CFA is defined as the SP at the call site plus 160 (size of
 * the register save area).  Compilers emit no rule for SP (r15), hence the
 * SP offset of -160 from the CFA.
 *
 * Return: true if @ws is 8, false otherwise.
 */
static inline bool unwind_user_cfi_arch(unsigned int ws,
					struct dwarf_cfi_arch *arch)
{
	if (ws != 8)
		return false;
	*arch = (struct dwarf_cfi_arch){
		.ws	= 8,
		.sp_reg	= 15,	/* r15 (SP) */
		.fp_reg	= 11,	/* r11 (preferred FP) */
		.ra_reg	= 14,	/* r14 (RA) */
		.sp_off	= -160,	/* caller SP = CFA - 160 */
	};
	return true;
}

/**
 * unwind_user_get_reg() - Fetch a user register by DWARF register number
 * @state: Current user unwind state.
 * @val: Output register value.
 * @regnum: DWARF register number (0..15 GPRs, 16..31 FPRs).
 *
 * Resolves register rules in the topmost frame and in a frame interrupted by
 * a signal.  GCC saves call-saved GPRs in FPRs in leaf functions; for the
 * topmost frame, user FPU state is flushed lazily on first FPR lookup.
 *
 * Return: 0 on success, or -EINVAL for an unsupported register number.
 */
static inline int unwind_user_get_reg(struct unwind_user_state *state,
				      unsigned long *val, unsigned int regnum)
{
	if (regnum < ARRAY_SIZE(state->gprs)) {
		/*
		 * @regnum originates from untrusted user .eh_frame bytecode;
		 * clamp it before indexing @state->gprs to prevent Spectre v1
		 * speculative out-of-bounds reads.
		 */
		regnum = array_index_nospec(regnum, ARRAY_SIZE(state->gprs));
		*val = state->gprs[regnum];
		return 0;
	}
	if (regnum <= 31) {
		unsigned int fpr;

		/*
		 * Convert the DWARF FPR number (16..31) to the FPR number
		 * (0..15): rotate the lower three bits left, keep bit 3.
		 * The explicit bitmasks keep @fpr unconditionally in 0..15
		 * even under speculation.
		 */
		fpr  = (regnum & 3) << 1;
		fpr |= (regnum & 4) >> 2;
		fpr |= (regnum & 8);

		if (state->fprs_valid) {
			*val = state->fprs[fpr];
		} else {
			save_user_fpu_regs();
			*val = current->thread.ufpu.vxrs[fpr].high;
		}
		return 0;
	}
	return -EINVAL;
}

#define unwind_user_get_reg unwind_user_get_reg

bool unwind_user_sigreturn(struct unwind_user_state *state);
#define unwind_user_sigreturn unwind_user_sigreturn

#ifdef CONFIG_HAVE_UNWIND_USER_CFI
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame);
#define unwind_user_cfi_plt_frame unwind_user_cfi_plt_frame
#endif

#endif /* CONFIG_UNWIND_USER */

#endif /* _ASM_S390_UNWIND_USER_H */
