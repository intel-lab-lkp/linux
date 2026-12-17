/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_S390_UNWIND_USER_TYPES_H
#define _ASM_S390_UNWIND_USER_TYPES_H

/*
 * Register state of the interrupted context: All GPRs and FPRs, to resolve
 * register rules, such as CFA in r1 with stack clash protection, or call-saved
 * GPRs saved in other GPRs or in FPRs in leaf functions.
 *
 * The SP (r15), preferred FP (r11), and RA (r14) alias their GPR.  The FPRs
 * are in hardware order, i.e. not in DWARF register order.
 */
#define ARCH_UNWIND_USER_REGS				\
	union {						\
		unsigned long gprs[16];			\
		struct {				\
			unsigned long __gprs0[11];	\
			unsigned long fp;		\
			unsigned long __gprs12[2];	\
			unsigned long ra;		\
			unsigned long sp;		\
		};					\
	};						\
	unsigned long fprs[16];

#endif /* _ASM_S390_UNWIND_USER_TYPES_H */
