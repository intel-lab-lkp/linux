/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_UNWIND_USER_TYPES_H
#define _LINUX_UNWIND_USER_TYPES_H

#include <linux/types.h>

/**
 * enum unwind_user_type_bits - Priority bit indices for user-space unwinders
 * @UNWIND_USER_TYPE_CFI_BIT: Bit index for Minimal DWARF CFI (.eh_frame_hdr).
 * @UNWIND_USER_TYPE_FP_BIT: Bit index for architectural frame-pointer chains.
 * @NR_UNWIND_USER_TYPE_BITS: Total number of user-space unwind method bits.
 *
 * Listed in priority order: lower bit indices are attempted first on each
 * frame when enabled in &unwind_user_state.available_types.
 */
enum unwind_user_type_bits {
	UNWIND_USER_TYPE_CFI_BIT =		0,
	UNWIND_USER_TYPE_FP_BIT =		1,

	NR_UNWIND_USER_TYPE_BITS,
};

/**
 * enum unwind_user_type - Bitmask values identifying a user-space unwind method
 * @UNWIND_USER_TYPE_NONE: No active unwind method (initial or terminal state).
 * @UNWIND_USER_TYPE_CFI: Unwind using Minimal DWARF CFI via PT_GNU_EH_FRAME.
 * @UNWIND_USER_TYPE_FP: Unwind using architectural frame-pointer records.
 */
enum unwind_user_type {
	UNWIND_USER_TYPE_NONE =			0,
	UNWIND_USER_TYPE_CFI =			BIT(UNWIND_USER_TYPE_CFI_BIT),
	UNWIND_USER_TYPE_FP =			BIT(UNWIND_USER_TYPE_FP_BIT),
};

/**
 * struct unwind_stacktrace - Captured user-space callchain buffer
 * @nr: Number of instruction pointers stored in @entries.
 * @entries: Caller-allocated array of user instruction pointers.
 */
struct unwind_stacktrace {
	unsigned int	nr;
	unsigned long	*entries;
};

/**
 * enum unwind_user_cfa_rule - Addressing mode for computing the user CFA
 * @UNWIND_USER_CFA_UNDEFINED: CFA rule has not been established.
 * @UNWIND_USER_CFA_SP: CFA = SP + @cfa_off.
 * @UNWIND_USER_CFA_FP: CFA = FP + @cfa_off.
 * @UNWIND_USER_CFA_FP_INDIRECT: CFA = *(FP + @cfa_off) (DRAP frame).
 * @UNWIND_USER_CFA_SP_INDIRECT: CFA = *(SP + @cfa_off) (sigframe).
 * @UNWIND_USER_CFA_REGISTER: CFA = reg(@cfa_reg) + @cfa_off.
 */
enum unwind_user_cfa_rule {
	UNWIND_USER_CFA_UNDEFINED = 0,
	UNWIND_USER_CFA_SP,
	UNWIND_USER_CFA_FP,
	UNWIND_USER_CFA_FP_INDIRECT,
	UNWIND_USER_CFA_SP_INDIRECT,
	UNWIND_USER_CFA_REGISTER,
};

/**
 * enum unwind_user_reg_rule - Recovery rule for caller's user SP, FP, or RA
 * @UNWIND_USER_REG_SAME: Register retains its value from the current frame
 *                        (or defaults to CFA for SP).
 * @UNWIND_USER_REG_OFFSET: Saved on the stack at *(CFA + off).
 * @UNWIND_USER_REG_FP_OFFSET: Saved relative to FP at *(FP + off).
 * @UNWIND_USER_REG_SP_OFFSET: Saved relative to SP at *(SP + off).
 * @UNWIND_USER_REG_VAL_OFFSET: Value is CFA + off; only used for SP.
 * @UNWIND_USER_REG_REGISTER: Saved in another register (@*_reg).
 * @UNWIND_USER_REG_UNDEFINED: Explicitly undefined (marks bottom of stack).
 */
enum unwind_user_reg_rule {
	UNWIND_USER_REG_SAME = 0,
	UNWIND_USER_REG_OFFSET,
	UNWIND_USER_REG_FP_OFFSET,
	UNWIND_USER_REG_SP_OFFSET,
	UNWIND_USER_REG_VAL_OFFSET,
	UNWIND_USER_REG_REGISTER,
	UNWIND_USER_REG_UNDEFINED,
};

/**
 * struct unwind_user_frame - Evaluated unwind rule for stepping one user frame
 * @cfa_off: Byte offset added to the CFA base register (SP or FP) to form CFA.
 * @sp_off: Byte offset used to recover SP when @sp_rule is an offset rule.
 * @fp_off: Byte offset used to load saved FP when @fp_rule is an offset rule.
 * @ra_off: Byte offset used to load saved RA when @ra_rule is an offset rule.
 * @cfa_rule: CFA computation mode (&enum unwind_user_cfa_rule).
 * @cfa_reg: Register number when @cfa_rule is %UNWIND_USER_CFA_REGISTER.
 * @sp_rule: Recovery rule for SP (&enum unwind_user_reg_rule).
 * @sp_reg: Register number when @sp_rule is %UNWIND_USER_REG_REGISTER.
 * @fp_rule: Recovery rule for FP (&enum unwind_user_reg_rule).
 * @fp_reg: Register number when @fp_rule is %UNWIND_USER_REG_REGISTER.
 * @ra_rule: Recovery rule for RA (&enum unwind_user_reg_rule).
 * @ra_reg: Register number when @ra_rule is %UNWIND_USER_REG_REGISTER.
 * @ra_signed: True if the recovered RA carries an AArch64 PAC signature.
 */
struct unwind_user_frame {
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
	bool ra_signed;
};

/**
 * struct unwind_user_cfi_cache - Per-walk cache entry mapping a VMA to EH_FRAME
 * @vma_start: Start virtual address of the cached executable VMA.
 * @vma_end: End virtual address (exclusive) of the cached executable VMA.
 * @eh_hdr_uaddr: User virtual address of PT_GNU_EH_FRAME (0 for negative cache
 *                entries when an executable VMA has no PT_GNU_EH_FRAME).
 * @eh_hdr_size: Size in bytes of the PT_GNU_EH_FRAME segment.
 * @valid: True if this cache slot holds a populated entry.
 */
struct unwind_user_cfi_cache {
	unsigned long	vma_start;
	unsigned long	vma_end;
	unsigned long	eh_hdr_uaddr;
	size_t		eh_hdr_size;
	bool		valid;
};

#define UNWIND_USER_MAX_SIGNALS	4U

/**
 * struct unwind_user_state - Iteration state for a user-space stack walk
 * @ip: Current frame's user instruction pointer.
 * @sp: Current frame's user stack pointer.
 * @fp: Current frame's user frame pointer.
 * @ra: Link register value for leaf/topmost frames when @ra_valid is true.
 * @ws: User word size in bytes (4 for compat 32-bit tasks, 8 for 64-bit tasks).
 * @current_type: Unwind method used for the current step.
 * @available_types: Bitmask of &enum unwind_user_type methods available.
 * @cfi_cache_next: Round-robin replacement cursor into @cfi_cache.
 * @cfi_cache: Small per-walk cache of executable VMA PT_GNU_EH_FRAME lookups.
 * @nr_signals: Number of signal frames unwound so far during this walk.
 * @ra_valid: True if @ra holds a live link register value for this frame.
 * @sp_valid: True if @sp holds the exact stack pointer of the current frame;
 *            false after an architectural FP step that only establishes a lower
 *            bound on the caller's SP.
 * @signal: True if the current frame was entered from a signal trampoline, so
 *          @ip points directly at the interrupted instruction rather than
 *          immediately after a call instruction.
 * @topmost: True when unwinding the innermost interrupted user frame.
 * @done: True once the stack walk has reached the bottom or terminated.
 */
struct unwind_user_state {
	unsigned long				ip;
	unsigned long				sp;
	unsigned long				fp;
	unsigned long				ra;
	unsigned int				ws;
	enum unwind_user_type			current_type;
	unsigned int				available_types;
	unsigned int				cfi_cache_next;
	struct unwind_user_cfi_cache		cfi_cache[4];
	unsigned int				nr_signals;
	bool					ra_valid;
	bool					sp_valid;
	bool					signal;
	bool					topmost;
	bool					done;
};

#endif /* _LINUX_UNWIND_USER_TYPES_H */
