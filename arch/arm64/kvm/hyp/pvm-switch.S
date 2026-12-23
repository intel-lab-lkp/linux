/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * PVM guest context switching at physical EL1.
 *
 * Copyright (C) 2015 - ARM Ltd
 * Based on entry.S by Marc Zyngier <marc.zyngier@arm.com>.
 */

#include <linux/linkage.h>

#include <asm/alternative.h>
#include <asm/assembler.h>
#include <asm/kvm.h>
#include <asm/kvm_arm.h>
#include <asm/kvm_asm.h>
#include <asm/ptrace.h>

	.text

/*
 * Both guest modes use physical SP_EL0. The virtual mode in the vCPU
 * context selects the guest's SP_EL1 for EL1h and SP_EL0 for EL0t.
 */
.macro pvm_restore_guest_sp ctxt, tmp
	ldr	\tmp, [\ctxt, #(CPU_USER_PT_REGS + S_PSTATE)]
	and	\tmp, \tmp, #(PSR_MODE_MASK | PSR_MODE32_BIT)
	cmp	\tmp, #PSR_MODE_EL1h
	b.ne	1f
	ldr	\tmp, [\ctxt, #CPU_SP_EL1]
	msr	sp_el0, \tmp
	b	2f
1:
	restore_sp_el0 \ctxt, \tmp
2:
.endm

/* Save the stack pointer before the exit handler changes the virtual mode. */
.macro pvm_save_guest_sp ctxt, tmp
	ldr	\tmp, [\ctxt, #(CPU_USER_PT_REGS + S_PSTATE)]
	and	\tmp, \tmp, #(PSR_MODE_MASK | PSR_MODE32_BIT)
	cmp	\tmp, #PSR_MODE_EL1h
	b.ne	1f
	mrs	\tmp, sp_el0
	str	\tmp, [\ctxt, #CPU_SP_EL1]
	b	2f
1:
	save_sp_el0 \ctxt, \tmp
2:
.endm

/* x0: vcpu, x1-x17: scratch, x29: guest context. */
SYM_FUNC_START(__pvm_guest_enter)
	adr_this_cpu x1, kvm_hyp_ctxt, x2
	save_callee_saved_regs x1
	save_sp_el0	x1, x2

	/* Defer entry if an asynchronous exception is already pending. */
alternative_if ARM64_HAS_RAS_EXTN
	dsb	nshst
	isb
alternative_else_nop_endif
	mrs	x1, isr_el1
	cbz	x1, 1f
	isb
	mov	x0, #ARM_EXCEPTION_IRQ
	ret
1:
	set_loaded_vcpu x0, x1, x2
	add	x29, x0, #VCPU_CONTEXT

	pvm_restore_guest_sp x29, x0

	ldp	x0, x1,   [x29, #CPU_XREG_OFFSET(0)]
	ldp	x2, x3,   [x29, #CPU_XREG_OFFSET(2)]
	ldp	x4, x5,   [x29, #CPU_XREG_OFFSET(4)]
	ldp	x6, x7,   [x29, #CPU_XREG_OFFSET(6)]
	ldp	x8, x9,   [x29, #CPU_XREG_OFFSET(8)]
	ldp	x10, x11, [x29, #CPU_XREG_OFFSET(10)]
	ldp	x12, x13, [x29, #CPU_XREG_OFFSET(12)]
	ldp	x14, x15, [x29, #CPU_XREG_OFFSET(14)]
	ldp	x16, x17, [x29, #CPU_XREG_OFFSET(16)]
	restore_callee_saved_regs x29

	/* Do not touch any register after restoring the guest state. */
	eret
	sb

SYM_INNER_LABEL(__pvm_guest_exit_restore_elr_and_panic, SYM_L_GLOBAL)
	adr_this_cpu x0, kvm_hyp_ctxt, x1
	ldr	x1, [x0, #CPU_ELR_EL2]
	msr	elr_el1, x1
	ldr	x1, [x0, #CPU_SPSR_EL2]
	msr	spsr_el1, x1
	ldr	x1, [x0, #CPU_ESR_EL2]
	msr	esr_el1, x1
	ldr	x1, [x0, #CPU_FAR_EL2]
	msr	far_el1, x1

SYM_INNER_LABEL(__pvm_guest_exit_panic, SYM_L_GLOBAL)
	/* Restore the host SCTLR saved by __sysreg_save_host_state_pvm(). */
	adr_this_cpu x0, kvm_host_data, x1
	ldr	x0, [x0, #(HOST_DATA_CONTEXT + CPU_SCTLR_EL1)]
	msr	sctlr_el1, x0
	isb
	/*
	 * The vector has already unwound its frame. The normal guest exit
	 * expects x0/x1 on the stack, so restore the host registers here.
	 */
	get_loaded_vcpu x0, x1
	cbz	x0, 1f
	ALTERNATIVE(nop, SET_PSTATE_PAN(1), ARM64_HAS_PAN)
	restore_sp_el0 x1, x2
	restore_callee_saved_regs x1
	set_loaded_vcpu xzr, x1, x2
1:	b	hyp_panic

SYM_INNER_LABEL(__pvm_guest_exit, SYM_L_GLOBAL)
	/* x0: exit code, x1: vcpu; guest x0-x1 are on the host stack. */
	add	x1, x1, #VCPU_CONTEXT
	ALTERNATIVE(nop, SET_PSTATE_PAN(1), ARM64_HAS_PAN)
	stp	x2, x3,   [x1, #CPU_XREG_OFFSET(2)]
	ldp	x2, x3, [sp], #16
	stp	x2, x3,   [x1, #CPU_XREG_OFFSET(0)]
	stp	x4, x5,   [x1, #CPU_XREG_OFFSET(4)]
	stp	x6, x7,   [x1, #CPU_XREG_OFFSET(6)]
	stp	x8, x9,   [x1, #CPU_XREG_OFFSET(8)]
	stp	x10, x11, [x1, #CPU_XREG_OFFSET(10)]
	stp	x12, x13, [x1, #CPU_XREG_OFFSET(12)]
	stp	x14, x15, [x1, #CPU_XREG_OFFSET(14)]
	stp	x16, x17, [x1, #CPU_XREG_OFFSET(16)]
	save_callee_saved_regs x1

	pvm_save_guest_sp x1, x2

	adr_this_cpu x2, kvm_hyp_ctxt, x3
	restore_sp_el0 x2, x3
	restore_callee_saved_regs x2
	set_loaded_vcpu xzr, x2, x3

alternative_if ARM64_HAS_RAS_EXTN
	/* The vector ESB consumed any pending guest SError. */
	mrs_s	x2, SYS_DISR_EL1
	str	x2, [x1, #(VCPU_FAULT_DISR - VCPU_CONTEXT)]
	cbz	x2, 1f
	msr_s	SYS_DISR_EL1, xzr
	orr	x0, x0, #(1 << ARM_EXIT_WITH_SERROR_BIT)
1:	ret
alternative_else
	dsb	sy
	isb
	mrs	x2, isr_el1
	tbnz	x2, #ISR_EL1_A_SHIFT, 2f
	ret
	nop
2:
alternative_endif
	/*
	 * PVM takes guest exits at EL1. A pending SError is taken at the
	 * same EL and overwrites ELR_EL1, ESR_EL1 and SPSR_EL1. Save the
	 * original exit state before unmasking SError.
	 */
	mrs	x2, elr_el1
	mrs	x3, esr_el1
	mrs	x4, spsr_el1
	mov	x5, x0
	msr	daifclr, #4
.Lpvm_abort_guest_exit_start:
	isb
.Lpvm_abort_guest_exit_end:
	msr	daifset, #4
	ret

	_kvm_extable	.Lpvm_abort_guest_exit_start, 9997f
	_kvm_extable	.Lpvm_abort_guest_exit_end, 9997f
9997:
	msr	daifset, #4
	mov	x0, #(1 << ARM_EXIT_WITH_SERROR_BIT)
	/* Return the original exit to KVM with the SError flag set. */
	msr	elr_el1, x2
	msr	esr_el1, x3
	msr	spsr_el1, x4
	orr	x0, x0, x5
	ret
SYM_FUNC_END(__pvm_guest_enter)
NOKPROBE(__pvm_guest_enter)
NOKPROBE(__pvm_guest_exit_restore_elr_and_panic)
NOKPROBE(__pvm_guest_exit_panic)
NOKPROBE(__pvm_guest_exit)
