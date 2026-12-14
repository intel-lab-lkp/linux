/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_UNWIND_USER_H
#define _LINUX_UNWIND_USER_H

#include <linux/errno.h>
#include <linux/ptrace.h>
#include <linux/unwind_user_types.h>
#include <asm/unwind_user.h>

#ifndef CONFIG_HAVE_UNWIND_USER_FP

#define ARCH_INIT_USER_FP_FRAME(ws)

#endif

#ifndef ARCH_INIT_USER_FP_ENTRY_FRAME
#define ARCH_INIT_USER_FP_ENTRY_FRAME(ws)
#endif

#ifndef unwind_user_at_function_start
/**
 * unwind_user_at_function_start() - Default stub for function-entry detection
 * @regs: User-mode register state.
 *
 * Return: false when the architecture does not override entry detection.
 */
static inline bool unwind_user_at_function_start(struct pt_regs *regs)
{
	return false;
}
#define unwind_user_at_function_start unwind_user_at_function_start
#endif

#ifndef unwind_user_frame_pointer
/**
 * unwind_user_frame_pointer() - Default helper returning @regs's frame pointer
 * @regs: User-mode register state.
 *
 * Return: Architectural user frame pointer from frame_pointer(@regs) when
 * CONFIG_HAVE_UNWIND_USER_FP is enabled, or 0 otherwise.
 */
static inline unsigned long unwind_user_frame_pointer(struct pt_regs *regs)
{
#ifdef CONFIG_HAVE_UNWIND_USER_FP
	return frame_pointer(regs);
#else
	return 0;
#endif
}

#define unwind_user_frame_pointer unwind_user_frame_pointer
#endif

#ifndef unwind_user_fp_sets_sp
/**
 * unwind_user_fp_sets_sp() - Whether FP unwinding recovers exact caller SP
 *
 * Return: true on architectures where the frame record resides at a fixed
 * offset from the caller's stack pointer (e.g. x86 and RISC-V), or false when
 * it resides at the bottom of the callee's frame (e.g. ARM64).
 */
static inline bool unwind_user_fp_sets_sp(void)
{
	return true;
}

#define unwind_user_fp_sets_sp unwind_user_fp_sets_sp
#endif

#ifndef unwind_user_link_register
/**
 * unwind_user_link_register() - Default stub for architectures without an LR
 * @regs: User-mode register state.
 * @ra: Unused output link register pointer.
 *
 * Return: false on architectures where calls push the return address on stack.
 */
static inline bool unwind_user_link_register(struct pt_regs *regs,
					     unsigned long *ra)
{
	return false;
}

#define unwind_user_link_register unwind_user_link_register
#endif

#ifndef unwind_user_init_regs
/**
 * unwind_user_init_regs() - Default initialization of the register state
 * @state: Unwind state to populate.
 * @regs: User-mode register state.
 *
 * Populate @state->sp, @state->fp, and, if the architecture has a link
 * register, @state->ra from @regs, and set @state->sp_valid and
 * @state->ra_valid accordingly.
 *
 * An architecture that defines ARCH_UNWIND_USER_REGS to provide more than the
 * default registers must override this to populate all of them and to set
 * @state->regs_valid.
 */
static inline void unwind_user_init_regs(struct unwind_user_state *state,
					 struct pt_regs *regs)
{
#ifdef CONFIG_UNWIND_USER
	state->sp = user_stack_pointer(regs);
	state->sp_valid = true;
	state->fp = unwind_user_frame_pointer(regs);
	state->ra_valid = unwind_user_link_register(regs, &state->ra);
#endif
}

#define unwind_user_init_regs unwind_user_init_regs
#endif

#ifndef unwind_user_get_reg
/**
 * unwind_user_get_reg() - Default stub for architectures without register rules
 * @state: Current user unwind state.
 * @val: Output register value.
 * @regnum: DWARF register number.
 *
 * Used to resolve register rules in a frame whose register state is valid
 * (@state->regs_valid), e.g. on s390 where GPRs may be saved in FPRs in leaf
 * functions.
 *
 * Return: -EINVAL on architectures that do not support register rules.
 */
static inline int unwind_user_get_reg(struct unwind_user_state *state,
				      unsigned long *val, unsigned int regnum)
{
	return -EINVAL;
}

#define unwind_user_get_reg unwind_user_get_reg
#endif

#ifndef unwind_user_strip_pac
/**
 * unwind_user_strip_pac() - Default no-op PAC stripping helper
 * @ip: Recovered user instruction pointer.
 * @ra_signed: Whether CFI marked the return address as PAC-signed.
 *
 * Return: @ip unchanged on architectures without pointer authentication.
 */
static inline unsigned long unwind_user_strip_pac(unsigned long ip,
						  bool ra_signed)
{
	return ip;
}

#define unwind_user_strip_pac unwind_user_strip_pac
#endif

#ifndef unwind_user_sigreturn
/**
 * unwind_user_sigreturn() - Default stub for arch signal-trampoline unwinding
 * @state: Current user unwind state.
 *
 * Return: false on architectures whose signal trampolines unwind via CFI/FP.
 */
static inline bool unwind_user_sigreturn(struct unwind_user_state *state)
{
	return false;
}

#define unwind_user_sigreturn unwind_user_sigreturn
#endif

#ifndef unwind_user_cfi_plt_frame
/**
 * unwind_user_cfi_plt_frame() - Recover frame rules for a PLT stub lacking CFI
 * @state: Current user unwind state (topmost or signal-interrupted).
 * @vma_start: Start address of the executable ELF VMA containing @state->ip.
 * @vma_end: End address (exclusive) of the executable ELF VMA.
 * @out_frame: Output frame recovery rule for unwind_user_next_common().
 *
 * Linkers such as ld.lld (or GNU ld with --no-ld-generated-unwind-info) do
 * not emit .eh_frame FDEs for .plt / .plt.got / .plt.sec stubs. When CFI
 * table lookup returns -ENOENT inside a mapped ELF binary at a topmost or
 * signal-interrupted frame, architectures may override this hook to match
 * canonical PLT instruction sequences at @state->ip and populate @out_frame.
 *
 * Return: 0 if @state->ip matched a PLT stub and @out_frame was populated,
 * or a negative errno (such as -ENOENT) otherwise.
 */
static inline int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
					    unsigned long vma_start,
					    unsigned long vma_end,
					    struct unwind_user_frame *out_frame)
{
	return -ENOENT;
}

#define unwind_user_cfi_plt_frame unwind_user_cfi_plt_frame
#endif

#ifdef CONFIG_HAVE_UNWIND_USER_CFI
int unwind_user_next_cfi(struct unwind_user_state *state,
			 struct unwind_user_frame *out_frame, bool *out_signal);
#else
static inline int unwind_user_next_cfi(struct unwind_user_state *state,
				       struct unwind_user_frame *out_frame,
				       bool *out_signal)
{
	return -EINVAL;
}
#endif

int unwind_user(struct unwind_stacktrace *trace, unsigned int max_entries);

#endif /* _LINUX_UNWIND_USER_H */
