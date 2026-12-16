/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_X86_UNWIND_USER_TYPES_H
#define _ASM_X86_UNWIND_USER_TYPES_H

struct pt_regs;

/*
 * Retain a pointer to the interrupted user pt_regs so unwind_user_get_reg()
 * can resolve scratch-register CFA definitions and DW_CFA_register rules on
 * the topmost frame (e.g. OpenSSL/BoringSSL perlasm leaf routines or DRAP
 * prologues) without copying all GPRs into struct unwind_user_state.
 */
#define ARCH_UNWIND_USER_REGS			\
	unsigned long		sp;		\
	unsigned long		fp;		\
	unsigned long		ra;		\
	const struct pt_regs	*pt_regs;

#endif /* _ASM_X86_UNWIND_USER_TYPES_H */
