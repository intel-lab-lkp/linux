/* SPDX-License-Identifier: GPL-2.0 */
/*
 * KVM RISC-V PVM Switcher.
 *
 * Enter:  pvm_switcher_enter(v, satp) saves host C context (setjmp-style),
 *         installs PVM stvec/sscratch, loads shadow satp, and srets to U-mode.
 * Resume: Guest traps -> pvm_switcher_trap_entry saves guest GPRs to v->tf,
 *         restores host gp/tp, calls pvm_vcpu_trap_handler(v, tf).
 *         - If v->exit_to_host == 0: reload shadow satp (if changed) and sret
 *           back to guest U-mode.
 *         - If v->exit_to_host == 1: restore full host context and return to
 *           the caller of pvm_switcher_enter() (longjmp-style).
 */
#include <linux/linkage.h>
#include <asm/asm.h>
#include <asm/csr.h>
#include "pvm_asm_offsets.h"

	.macro LDPTR rd, base, off
	li \rd, \off
	add \rd, \base, \rd
	ld \rd, 0(\rd)
	.endm
	.section .text
	.align 2
SYM_FUNC_START(pvm_switcher_trap_entry)
	csrrw sp, sscratch, sp
	bnez sp, .Lpvm_from_guest

	/*
	 * Trap originated in host S-mode (sscratch == 0): restore host stvec and
	 * re-enable SIE so host Linux handle_exception services the IRQ/fault.
	 */
	csrrw sp, sscratch, sp		/* restore interrupted host sp; sscratch = 0 */
	addi sp, sp, -16
	sd t0, 0(sp)
	sd t1, 8(sp)
	asm_per_cpu t0, pvm_active_vcpu, t1
	ld t0, 0(t0)
	LDPTR t1, t0, PVM_HCTX_OFF
	ld t0, PVM_HCTX_STVEC(t1)
	csrw stvec, t0
	ld t0, PVM_HCTX_SSCRATCH(t1)
	csrw sscratch, t0
	li t0, SR_SPIE
	csrs sstatus, t0
	ld t0, 0(sp)
	ld t1, 8(sp)
	addi sp, sp, 16
	sret

.Lpvm_from_guest:
	/* sp = hctx.stack_top, sscratch = guest sp */
	addi sp, sp, -288
	sd ra, 0(sp)
	sd gp, 8(sp)
	sd tp, 16(sp)
	sd t0, 24(sp)
	sd t1, 32(sp)
	sd t2, 40(sp)
	sd s0, 48(sp)
	sd s1, 56(sp)
	sd a0, 64(sp)
	sd a1, 72(sp)
	sd a2, 80(sp)
	sd a3, 88(sp)
	sd a4, 96(sp)
	sd a5, 104(sp)
	sd a6, 112(sp)
	sd a7, 120(sp)
	sd s2, 128(sp)
	sd s3, 136(sp)
	sd s4, 144(sp)
	sd s5, 152(sp)
	sd s6, 160(sp)
	sd s7, 168(sp)
	sd s8, 176(sp)
	sd s9, 184(sp)
	sd s10, 192(sp)
	sd s11, 200(sp)
	sd t3, 208(sp)
	sd t4, 216(sp)
	sd t5, 224(sp)
	sd t6, 232(sp)
	csrr t0, sscratch
	sd t0, 240(sp)			/* tf->sp = guest sp */
	csrw sscratch, zero
	csrr t0, sepc
	sd t0, 248(sp)
	csrr t0, sstatus
	sd t0, 256(sp)
	csrr t0, scause
	sd t0, 264(sp)
	csrr t0, stval
	sd t0, 272(sp)

	/* Restore host gp/tp so C code can use current/preempt_count/percpu.
	 * v is stored at (stack_top + 8) = sp + 296 (sp was decremented by 288). */
	ld t0, 296(sp)
	mv s2, t0			/* keep v in host s2 during C call */
	LDPTR t1, t0, PVM_HCTX_OFF
	ld gp, PVM_HCTX_GP(t1)
	ld tp, PVM_HCTX_TP(t1)
	ld t2, PVM_HCTX_STVEC(t1)
	csrw stvec, t2
	ld t2, PVM_HCTX_SIE(t1)
	csrw sie, t2

	/* Copy 288-byte trap frame to v->tf */
	LDPTR t2, t0, PVM_TF_OFF
	mv t3, sp
	li t4, PVM_TF_WORDS
.Lcopy_tf:
	ld t5, 0(t3)
	sd t5, 0(t2)
	addi t3, t3, 8
	addi t2, t2, 8
	addi t4, t4, -1
	bnez t4, .Lcopy_tf

	mv a0, s2
	LDPTR a1, s2, PVM_TF_OFF
	call pvm_vcpu_trap_handler
	mv s1, a0			/* target shadow satp */

	asm_per_cpu t0, pvm_active_vcpu, t1
	ld t0, 0(t0)
	li t1, PVM_EXIT_FLAG_OFF
	add t1, t0, t1
	lb t1, 0(t1)
	bnez t1, .Lreturn_to_host

	/* Switch back from host satp to guest shadow satp before sret to U-mode */
	csrw satp, s1
	sfence.vma
.Lskip_satp:
	la t2, pvm_switcher_trap_entry
	csrw stvec, t2
	asm_per_cpu t0, pvm_active_vcpu, t1
	ld t0, 0(t0)
	LDPTR t3, t0, PVM_TF_OFF
	ld t0, 248(t3)
	csrw sepc, t0
	ld t0, 256(t3)
	csrw sstatus, t0

	ld ra, 0(t3)
	ld gp, 8(t3)
	ld tp, 16(t3)
	ld t1, 32(t3)
	ld t2, 40(t3)
	ld s0, 48(t3)
	ld s1, 56(t3)
	ld a0, 64(t3)
	ld a1, 72(t3)
	ld a2, 80(t3)
	ld a3, 88(t3)
	ld a4, 96(t3)
	ld a5, 104(t3)
	ld a6, 112(t3)
	ld a7, 120(t3)
	ld s2, 128(t3)
	ld s3, 136(t3)
	ld s4, 144(t3)
	ld s5, 152(t3)
	ld s6, 160(t3)
	ld s7, 168(t3)
	ld s8, 176(t3)
	ld s9, 184(t3)
	ld s10, 192(t3)
	ld s11, 200(t3)
	ld t4, 216(t3)
	ld t5, 224(t3)
	ld t6, 232(t3)

	addi t1, t3, PVM_TF_TO_HCTX
	ld t0, 240(t3)
	csrw sscratch, t0		/* sscratch = guest sp */
	ld sp, PVM_HCTX_STACK_TOP(t1)	/* sp = hctx.stack_top */
	ld t1, 32(t3)
	ld t0, 24(t3)
	ld t3, 208(t3)
	csrrw sp, sscratch, sp		/* sp = guest sp, sscratch = hctx.stack_top */
	sret

.Lreturn_to_host:
	/* Longjmp back to pvm_switcher_enter's caller with host context restored */
	asm_per_cpu t0, pvm_active_vcpu, t1
	ld t0, 0(t0)
	LDPTR t1, t0, PVM_HCTX_OFF
	ld t2, PVM_HCTX_SATP(t1)
	csrw satp, t2
	sfence.vma
	ld t2, PVM_HCTX_STVEC(t1)
	csrw stvec, t2
	ld t2, PVM_HCTX_SIE(t1)
	csrw sie, t2
	ld t2, PVM_HCTX_SSCRATCH(t1)
	csrw sscratch, t2
	ld t2, PVM_HCTX_SSTATUS(t1)
	csrw sstatus, t2

	ld gp, PVM_HCTX_GP(t1)
	ld tp, PVM_HCTX_TP(t1)
	ld ra, PVM_HCTX_RA(t1)
	ld s0, (PVM_HCTX_SREGS + 0)(t1)
	ld s1, (PVM_HCTX_SREGS + 8)(t1)
	ld s2, (PVM_HCTX_SREGS + 16)(t1)
	ld s3, (PVM_HCTX_SREGS + 24)(t1)
	ld s4, (PVM_HCTX_SREGS + 32)(t1)
	ld s5, (PVM_HCTX_SREGS + 40)(t1)
	ld s6, (PVM_HCTX_SREGS + 48)(t1)
	ld s7, (PVM_HCTX_SREGS + 56)(t1)
	ld s8, (PVM_HCTX_SREGS + 64)(t1)
	ld s9, (PVM_HCTX_SREGS + 72)(t1)
	ld s10, (PVM_HCTX_SREGS + 80)(t1)
	ld s11, (PVM_HCTX_SREGS + 88)(t1)
	ld sp, PVM_HCTX_SP(t1)
	asm_per_cpu t0, pvm_active_vcpu, t1
	sd zero, 0(t0)
	ret
SYM_FUNC_END(pvm_switcher_trap_entry)

/* void pvm_switcher_enter(struct vcpu_pvm *v, unsigned long satp) */
SYM_FUNC_START(pvm_switcher_enter)
	asm_per_cpu t0, pvm_active_vcpu, t1
	sd a0, 0(t0)

	LDPTR t1, a0, PVM_HCTX_OFF
	sd gp, PVM_HCTX_GP(t1)
	sd tp, PVM_HCTX_TP(t1)
	csrr t2, stvec
	sd t2, PVM_HCTX_STVEC(t1)
	csrr t2, sie
	sd t2, PVM_HCTX_SIE(t1)
	csrr t2, sscratch
	sd t2, PVM_HCTX_SSCRATCH(t1)
	csrr t2, sstatus
	sd t2, PVM_HCTX_SSTATUS(t1)
	csrr t2, satp
	sd t2, PVM_HCTX_SATP(t1)

	sd sp, PVM_HCTX_SP(t1)
	sd ra, PVM_HCTX_RA(t1)
	sd s0, (PVM_HCTX_SREGS + 0)(t1)
	sd s1, (PVM_HCTX_SREGS + 8)(t1)
	sd s2, (PVM_HCTX_SREGS + 16)(t1)
	sd s3, (PVM_HCTX_SREGS + 24)(t1)
	sd s4, (PVM_HCTX_SREGS + 32)(t1)
	sd s5, (PVM_HCTX_SREGS + 40)(t1)
	sd s6, (PVM_HCTX_SREGS + 48)(t1)
	sd s7, (PVM_HCTX_SREGS + 56)(t1)
	sd s8, (PVM_HCTX_SREGS + 64)(t1)
	sd s9, (PVM_HCTX_SREGS + 72)(t1)
	sd s10, (PVM_HCTX_SREGS + 80)(t1)
	sd s11, (PVM_HCTX_SREGS + 88)(t1)

	la t2, pvm_switcher_trap_entry
	csrw stvec, t2
	csrw sscratch, zero

	sd a1, PVM_HCTX_LOADED_SATP(t1)
	csrw satp, a1
	sfence.vma

	/* Restore guest GPRs from v->tf and enter U-mode */
	LDPTR t3, a0, PVM_TF_OFF
	ld t0, 248(t3)
	csrw sepc, t0
	ld t0, 256(t3)
	csrw sstatus, t0

	ld ra, 0(t3)
	ld gp, 8(t3)
	ld tp, 16(t3)
	ld t1, 32(t3)
	ld t2, 40(t3)
	ld s0, 48(t3)
	ld s1, 56(t3)
	ld a0, 64(t3)
	ld a1, 72(t3)
	ld a2, 80(t3)
	ld a3, 88(t3)
	ld a4, 96(t3)
	ld a5, 104(t3)
	ld a6, 112(t3)
	ld a7, 120(t3)
	ld s2, 128(t3)
	ld s3, 136(t3)
	ld s4, 144(t3)
	ld s5, 152(t3)
	ld s6, 160(t3)
	ld s7, 168(t3)
	ld s8, 176(t3)
	ld s9, 184(t3)
	ld s10, 192(t3)
	ld s11, 200(t3)
	ld t4, 216(t3)
	ld t5, 224(t3)
	ld t6, 232(t3)

	addi t1, t3, PVM_TF_TO_HCTX
	ld t0, 240(t3)
	csrw sscratch, t0
	ld sp, PVM_HCTX_STACK_TOP(t1)
	ld t1, 32(t3)
	ld t2, 40(t3)
	ld a0, 64(t3)
	ld t0, 24(t3)
	ld t3, 208(t3)
	csrrw sp, sscratch, sp
	sret
SYM_FUNC_END(pvm_switcher_enter)
