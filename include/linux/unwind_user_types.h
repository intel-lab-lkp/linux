/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_UNWIND_USER_TYPES_H
#define _LINUX_UNWIND_USER_TYPES_H

#include <linux/bits.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/unwind_dwarf_cfi.h>
#include <asm/unwind_user_types.h>

struct mm_struct;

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
 * @UNWIND_USER_CFA_FP_INDIRECT: CFA = *(FP + @cfa_off) + @cfa_deref_off
 *                              (DRAP or stack-realigned frame).
 * @UNWIND_USER_CFA_SP_INDIRECT: CFA = *(SP + @cfa_off) + @cfa_deref_off
 *                              (sigframe or stack-realigned frame).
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
 * @UNWIND_USER_REG_REGISTER: Saved in another register (DW_CFA_register).
 * @UNWIND_USER_REG_UNDEFINED: Explicitly undefined (marks bottom of stack for
 *                             RA, or untracked/zeroed for FP).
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
 * @cfa_off: Byte offset added to the CFA base register (before dereference
 *           for indirect CFA rules).
 * @cfa_deref_off: Non-negative post-dereference byte offset added after
 *                 loading *(base + @cfa_off) for indirect CFA rules (0 when
 *                 absent).
 * @sp_off: Byte offset used to recover SP when @sp_rule is an offset rule.
 * @fp_off: Byte offset used to load saved FP when @fp_rule is an offset rule.
 * @ra_off: Byte offset used to load saved RA when @ra_rule is an offset rule.
 * @cfa_rule: CFA computation mode (&enum unwind_user_cfa_rule).
 * @cfa_reg: DWARF register number when @cfa_rule is %UNWIND_USER_CFA_REGISTER.
 * @sp_rule: Recovery rule for SP (&enum unwind_user_reg_rule).
 * @sp_reg: DWARF register number holding saved SP when @sp_rule is
 *          %UNWIND_USER_REG_REGISTER.
 * @fp_rule: Recovery rule for FP (&enum unwind_user_reg_rule).
 * @fp_reg: DWARF register number holding saved FP when @fp_rule is
 *          %UNWIND_USER_REG_REGISTER.
 * @ra_rule: Recovery rule for RA (&enum unwind_user_reg_rule).
 * @ra_reg: DWARF register number holding saved RA when @ra_rule is
 *          %UNWIND_USER_REG_REGISTER.
 * @ra_signed: True if the recovered RA carries an AArch64 PAC signature.
 */
struct unwind_user_frame {
	s32 cfa_off;
	s32 cfa_deref_off;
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

#define UNWIND_USER_CFI_CACHE_SIZE	16U

/**
 * struct unwind_user_cfi_cache - Cached VMA -> parsed .eh_frame_hdr mapping
 * @vma_start: Start virtual address of the cached executable VMA.
 * @vma_end: End virtual address (exclusive) of the cached executable VMA
 *           (0 marks an unused slot).
 * @hdr: Parsed .eh_frame_hdr search-table descriptor (@hdr.hdr_uaddr == 0
 *       marks a negative cache entry for non-ELF/JIT VMAs).
 */
struct unwind_user_cfi_cache {
	unsigned long			vma_start;
	unsigned long			vma_end;
	struct dwarf_cfi_user_hdr	hdr;
};

/**
 * struct unwind_user_cfi_table - Per-task mm_lock_seq-validated CFI VMA cache
 * @mm: Address space for which @entries were populated.
 * @exec_id: Task self_exec_id when @entries were populated (prevents mm ABA).
 * @mm_seq: Even mm->mm_lock_seq snapshot validating @entries against VMA edits.
 * @next: Second-chance (clock) replacement hand into @entries.
 * @referenced: Bitmask of @entries hit since the @next hand last passed them.
 * @ws: User word size in bytes (4 or 8) for which @entries were parsed.
 * @entries: Cached executable VMA -> parsed .eh_frame_hdr descriptors.
 */
struct unwind_user_cfi_table {
	struct mm_struct		*mm;
	u64				exec_id;
	unsigned int			mm_seq;
	unsigned int			next;
	u16				referenced;
	u8				ws;
	struct unwind_user_cfi_cache	entries[UNWIND_USER_CFI_CACHE_SIZE];
};

#define UNWIND_USER_MAX_SIGNALS	4U

/*
 * ARCH_UNWIND_USER_REGS - Member declarations of struct unwind_user_regs
 *
 * An architecture may define this in <asm/unwind_user_types.h> to extend the
 * register state, e.g. to provide all registers an unwind rule can refer to.
 * Must include sp, fp, and ra, which the generic code accesses, and which
 * may alias other members.
 *
 * The register state is populated by unwind_user_init_regs() and, in a frame
 * interrupted by a signal, by unwind_user_sigreturn().
 */

/**
 * struct unwind_user_state - Iteration state for a user-space stack walk
 * @ip: Current frame's user instruction pointer.
 * @sp: Current frame's user stack pointer (part of &struct unwind_user_regs
 *      @regs, which architectures may extend via ARCH_UNWIND_USER_REGS).
 * @fp: Current frame's user frame pointer.
 * @ra: Link register value for leaf/topmost frames when @ra_valid is true.
 * @ws: User word size in bytes (4 for compat 32-bit tasks, 8 for 64-bit tasks).
 * @current_type: Unwind method used for the current step.
 * @available_types: Bitmask of &enum unwind_user_type methods available.
 * @nr_signals: Number of signal frames unwound so far during this walk.
 * @ra_valid: True if @ra holds a live link register value for this frame.
 * @sp_valid: True if @sp holds the exact stack pointer of the current frame;
 *            false after an architectural FP step that only establishes a lower
 *            bound on the caller's SP.
 * @regs_valid: True if all registers of @regs hold their values at the time
 *              the current frame was interrupted, i.e. for the topmost frame
 *              and for a frame interrupted by a signal.
 * @signal: True if the current frame was entered from a signal trampoline, so
 *          @ip points directly at the interrupted instruction rather than
 *          immediately after a call instruction.
 * @topmost: True when unwinding the innermost interrupted user frame.
 * @done: True once the stack walk has reached the bottom or terminated.
 */
struct unwind_user_state {
	unsigned long				ip;
#ifdef ARCH_UNWIND_USER_REGS
	/* private: */
	struct_group_tagged(unwind_user_regs, regs, ARCH_UNWIND_USER_REGS);
	/* public: */
#else
	struct_group_tagged(unwind_user_regs, regs,
		unsigned long			sp;
		unsigned long			fp;
		unsigned long			ra;
	);
#endif
	unsigned int				ws;
	enum unwind_user_type			current_type;
	unsigned int				available_types;
	unsigned int				nr_signals;
	bool					ra_valid;
	bool					sp_valid;
	bool					regs_valid;
	bool					signal;
	bool					topmost;
	bool					done;
};

#endif /* _LINUX_UNWIND_USER_TYPES_H */
