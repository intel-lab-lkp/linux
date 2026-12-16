/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_X86_UNWIND_USER_H
#define _ASM_X86_UNWIND_USER_H

#ifdef CONFIG_UNWIND_USER

#include <linux/errno.h>
#include <linux/unwind_dwarf_cfi.h>
#include <linux/unwind_user_types.h>
#include <asm/ptrace.h>
#include <asm/uprobes.h>

static inline int unwind_user_word_size(struct pt_regs *regs)
{
	/* We can't unwind VM86 stacks */
	if (regs->flags & X86_VM_MASK)
		return 0;
	return user_64bit_mode(regs) ? 8 : 4;
}

/**
 * unwind_user_cfi_arch() - Populate x86/x86-64 DWARF register numbers
 * @ws: User word size in bytes (8 for x86-64, 4 for i386).
 * @arch: Output DWARF CFI architecture descriptor.
 *
 * Return: true if @ws is 4 or 8, false otherwise.
 */
static inline bool unwind_user_cfi_arch(unsigned int ws,
					struct dwarf_cfi_arch *arch)
{
	if (ws == 8) {
		*arch = (struct dwarf_cfi_arch){
			.ws	= 8,
			.sp_reg	= 7,	/* %rsp */
			.fp_reg	= 6,	/* %rbp */
			.ra_reg	= 16,	/* %rip */
		};
		return true;
	}
	if (ws == 4) {
		*arch = (struct dwarf_cfi_arch){
			.ws	= 4,
			.sp_reg	= 4,	/* %esp */
			.fp_reg	= 5,	/* %ebp */
			.ra_reg	= 8,	/* %eip */
		};
		return true;
	}
	return false;
}

/**
 * unwind_user_init_regs() - Populate x86 user unwind register state from @regs
 * @state: Unwind state to populate.
 * @regs: User-mode register state of the interrupted frame.
 *
 * Records @regs on @state and sets @state->regs_valid so
 * unwind_user_get_reg() can resolve DWARF scratch-register CFA and register
 * rules on the topmost frame. Masks @state->sp and @state->fp to 32 bits when
 * @state->ws == 4, matching unwind_user_get_reg(), so a 64-bit task running
 * in a 32-bit user code segment with non-zero upper bits in sp/bp does not
 * trip add_user_off() 32-bit range checks.
 */
static inline void unwind_user_init_regs(struct unwind_user_state *state,
					 struct pt_regs *regs)
{
	state->sp = user_stack_pointer(regs);
	state->fp = frame_pointer(regs);
	if (state->ws == 4) {
		state->sp = (u32)state->sp;
		state->fp = (u32)state->fp;
	}
	state->sp_valid = true;
	state->ra_valid = false;
	state->pt_regs = regs;
	state->regs_valid = true;
}
#define unwind_user_init_regs unwind_user_init_regs

int unwind_user_get_reg(struct unwind_user_state *state,
			unsigned long *val, unsigned int regnum);
#define unwind_user_get_reg unwind_user_get_reg

#ifdef CONFIG_HAVE_UNWIND_USER_CFI
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame);
#define unwind_user_cfi_plt_frame unwind_user_cfi_plt_frame
#endif

#endif /* CONFIG_UNWIND_USER */

#ifdef CONFIG_HAVE_UNWIND_USER_FP

#define ARCH_INIT_USER_FP_FRAME(ws)			\
	.cfa_rule	= UNWIND_USER_CFA_FP,		\
	.cfa_off	=  2*(ws),			\
	.sp_rule	= UNWIND_USER_REG_SAME,		\
	.ra_rule	= UNWIND_USER_REG_OFFSET,	\
	.ra_off		= -1*(ws),			\
	.fp_rule	= UNWIND_USER_REG_OFFSET,	\
	.fp_off		= -2*(ws),

#define ARCH_INIT_USER_FP_ENTRY_FRAME(ws)		\
	.cfa_rule	= UNWIND_USER_CFA_SP,		\
	.cfa_off	=  1*(ws),			\
	.sp_rule	= UNWIND_USER_REG_SAME,		\
	.ra_rule	= UNWIND_USER_REG_OFFSET,	\
	.ra_off		= -1*(ws),			\
	.fp_rule	= UNWIND_USER_REG_SAME,

static inline bool unwind_user_at_function_start(struct pt_regs *regs)
{
	return is_uprobe_at_func_entry(regs);
}
#define unwind_user_at_function_start unwind_user_at_function_start

#endif /* CONFIG_HAVE_UNWIND_USER_FP */

#endif /* _ASM_X86_UNWIND_USER_H */
