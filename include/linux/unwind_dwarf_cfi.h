/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_UNWIND_DWARF_CFI_H
#define _LINUX_UNWIND_DWARF_CFI_H

#include <linux/types.h>

/*
 * Minimal DWARF Call Frame Information (CFI) unwinder subset.
 *
 * Evaluates a strictly bounded, non-Turing-complete subset of .eh_frame and
 * .eh_frame_hdr tables matching SFrame's stack-unwinding state model (plus
 * fixed-pattern DRAP stack-realignment and signal-frame expressions):
 *  - Advances PC monotonically through a single FDE (no backward jumps)
 *  - Tracks CFA = (SP | FP | scratch) + cfa_off or *(FP/SP + cfa_off)
 *  - Tracks stack save offsets, CFA-relative SP value offsets, and register
 *    moves for SP, FP, and RA (ignoring callee-saved GPR spills)
 *  - Rejects general DWARF expressions and DW_EH_PE_indirect FDE/table pointer
 *    encodings (skipping CIE personality and LSDA fields without dereferencing).
 */

/* Hard safety bounds enforced on CIE/FDE lengths, offsets, and state stack */
#define DWARF_CFI_MAX_CIE_LEN		128U
#define DWARF_CFI_MAX_FDE_LEN		4096U
#define DWARF_CFI_MAX_CIE_DELTA		(64U * 1024U * 1024U)
#define DWARF_CFI_MAX_FDE_COUNT		(4U * 1024U * 1024U)
#define DWARF_CFI_MAX_STATE_STACK	4U

/**
 * enum dwarf_cfi_cfa_rule - Addressing mode for computing the CFA
 * @DWARF_CFI_CFA_UNDEFINED: CFA rule has not been established yet.
 * @DWARF_CFI_CFA_SP: CFA = stack pointer + cfa_off.
 * @DWARF_CFI_CFA_FP: CFA = frame pointer + cfa_off.
 * @DWARF_CFI_CFA_FP_INDIRECT: DRAP stack realignment: CFA = *(FP + cfa_off).
 * @DWARF_CFI_CFA_SP_INDIRECT: Signal trampoline frame: CFA = *(SP + cfa_off).
 * @DWARF_CFI_CFA_REGISTER: Transient prologue/epilogue scratch register:
 *                          CFA = reg(cfa_reg) + cfa_off.
 */
enum dwarf_cfi_cfa_rule {
	DWARF_CFI_CFA_UNDEFINED = 0,
	DWARF_CFI_CFA_SP,
	DWARF_CFI_CFA_FP,
	DWARF_CFI_CFA_FP_INDIRECT,
	DWARF_CFI_CFA_SP_INDIRECT,
	DWARF_CFI_CFA_REGISTER,
};

/**
 * enum dwarf_cfi_rule - Recovery rule for caller's SP, FP, or return address
 * @DWARF_CFI_RULE_SAME: Register retains its value from the current frame
 *                       (or defaults to CFA for SP).
 * @DWARF_CFI_RULE_OFFSET: Saved on the stack at *(CFA + off).
 * @DWARF_CFI_RULE_FP_OFFSET: Saved relative to FP at *(FP + off) (DRAP frame).
 * @DWARF_CFI_RULE_SP_OFFSET: Saved relative to SP at *(SP + off) (sigframe).
 * @DWARF_CFI_RULE_VAL_OFFSET: Value is CFA + off; only used for SP.
 * @DWARF_CFI_RULE_REGISTER: Saved in another register (DW_CFA_register).
 * @DWARF_CFI_RULE_UNDEFINED: Explicitly undefined (DW_CFA_undefined); marks
 *                            the bottom of a stack (e.g. _start or clone).
 */
enum dwarf_cfi_rule {
	DWARF_CFI_RULE_SAME = 0,
	DWARF_CFI_RULE_OFFSET,
	DWARF_CFI_RULE_FP_OFFSET,
	DWARF_CFI_RULE_SP_OFFSET,
	DWARF_CFI_RULE_VAL_OFFSET,
	DWARF_CFI_RULE_REGISTER,
	DWARF_CFI_RULE_UNDEFINED,
};

/**
 * struct dwarf_cfi_arch - Architecture DWARF register numbers and word size
 * @sp_off: Initial SP offset from the CFA unless a CIE instruction says
 *          otherwise, caller SP = CFA + @sp_off.
 *          0 on most ABIs; -160 on s390, where CFA = caller SP + 160.
 * @ws: Target address/word size in bytes (4 or 8).
 * @sp_reg: DWARF register number for the stack pointer.
 * @fp_reg: DWARF register number for the frame pointer.
 * @ra_reg: Default DWARF return-address column number.
 */
struct dwarf_cfi_arch {
	s32 sp_off;
	u8 ws;
	u8 sp_reg;
	u8 fp_reg;
	u8 ra_reg;
};

/**
 * struct dwarf_cfi_row - Evaluated Minimal DWARF unwind state at a target PC
 * @cfa_off: Byte offset added to the CFA base register.
 * @sp_off: Byte offset used to recover SP when @sp_rule is an offset rule.
 * @fp_off: Byte offset used to load the saved FP when @fp_rule is an offset.
 * @ra_off: Byte offset used to load the saved RA when @ra_rule is an offset.
 * @cfa_rule: CFA computation mode (&enum dwarf_cfi_cfa_rule).
 * @cfa_reg: DWARF register number when @cfa_rule is %DWARF_CFI_CFA_REGISTER.
 * @sp_rule: Recovery rule for the stack pointer (&enum dwarf_cfi_rule;
 *           %DWARF_CFI_RULE_SAME indicates caller SP equals CFA).
 * @sp_reg: DWARF register number holding saved SP when @sp_rule is
 *          %DWARF_CFI_RULE_REGISTER.
 * @fp_rule: Recovery rule for the frame pointer (&enum dwarf_cfi_rule).
 * @fp_reg: DWARF register number holding saved FP when @fp_rule is
 *          %DWARF_CFI_RULE_REGISTER.
 * @ra_rule: Recovery rule for the return address (&enum dwarf_cfi_rule).
 * @ra_reg: DWARF register number holding saved RA when @ra_rule is
 *          %DWARF_CFI_RULE_REGISTER.
 * @signal: True if the CIE carries the 'S' signal/interrupt frame augmentation,
 *          indicating that the saved PC points directly to the interrupted
 *          instruction rather than after a call instruction.
 * @ra_signed: True on AArch64 when DW_CFA_AARCH64_negate_ra_state indicates
 *             that the saved return address carries a PAC signature.
 */
struct dwarf_cfi_row {
	s32 cfa_off;
	s32 sp_off;
	s32 fp_off;
	s32 ra_off;
	u8 cfa_rule;
	u8 cfa_reg;
	u8 sp_rule;
	u8 sp_reg;
	u8 fp_rule;
	u8 fp_reg;
	u8 ra_rule;
	u8 ra_reg;
	bool signal;
	bool ra_signed;
};

/**
 * struct eh_frame_hdr_entry - Binary-search index entry for an FDE
 * @start_off: Signed 32-bit offset from the table base (or entry field) to the
 *             FDE's initial PC location.
 * @fde_off: Signed 32-bit offset from the table base (or entry field) to the
 *           start of the FDE record in .eh_frame.
 */
struct eh_frame_hdr_entry {
	s32 start_off;
	s32 fde_off;
};

#ifdef CONFIG_UNWIND_DWARF_CFI

int dwarf_cfi_eval_fde_kmem(const u8 *fde, const u8 *eh_start,
			    const u8 *eh_end, unsigned long pc,
			    const struct dwarf_cfi_arch *arch,
			    struct dwarf_cfi_row *out_row);

int dwarf_cfi_unwind_eh_frame_hdr(const u8 *hdr, size_t hdr_size,
				  const u8 *eh_start, const u8 *eh_end,
				  unsigned long pc,
				  const struct dwarf_cfi_arch *arch,
				  struct dwarf_cfi_row *out_row);

int dwarf_cfi_unwind_user_eh_frame_hdr(unsigned long hdr_uaddr,
				       size_t hdr_size, unsigned long pc,
				       const struct dwarf_cfi_arch *arch,
				       struct dwarf_cfi_row *out_row);

#endif /* CONFIG_UNWIND_DWARF_CFI */

#endif /* _LINUX_UNWIND_DWARF_CFI_H */
