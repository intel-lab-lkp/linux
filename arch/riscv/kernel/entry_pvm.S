/* SPDX-License-Identifier: GPL-2.0 */
/*
 * RISC-V PVM PVCS event entries and return path.
 *
 * The hypervisor has already built a standard struct pt_regs on the guest
 * kernel stack (pvcs->kernel_sp for user-origin events, interrupted sp for
 * supervisor-origin events) and masked PVCS IF.
 */
#include <linux/linkage.h>
#include <asm/asm.h>
#include <asm/csr.h>
#include <asm/asm-offsets.h>
#include <asm/scs.h>
#include <uapi/asm/pvm_para.h>

/* PVCS_* offsets are generated from asm-offsets.c */

	.section .irqentry.text, "ax"
	.option push
	.option norelax
	.option norvc
	.align 6
SYM_CODE_START(pvm_syscall_entry)
	j .Lpvm_from_user
	.align 6
SYM_CODE_START(pvm_event_entry)
.Lpvm_from_user:
	nop
	load_global_pointer
	scs_load_current
	REG_L t0, PT_SP(sp)
	REG_S t0, TASK_TI_USER_SP(tp)
	REG_L s4, PT_CAUSE(sp)
	tail pvm_handle_exception_common

	. = pvm_event_entry + PVM_EVENT_ENTRY_SUP_OFFSET
SYM_CODE_START(pvm_sup_event_entry)
	load_global_pointer
	REG_L s4, PT_CAUSE(sp)
	/* Kernel page fault: flush shadow TLB in case a vmalloc mapping appeared */
	li t0, 12
	beq s4, t0, .Lpvm_sup_pf
	li t0, 13
	beq s4, t0, .Lpvm_sup_pf
	li t0, 15
	beq s4, t0, .Lpvm_sup_pf
	tail pvm_handle_exception_common
.Lpvm_sup_pf:
	REG_L t0, PT_BADADDR(sp)
	bltz t0, 1f
	tail pvm_handle_exception_common
1:
	li a7, PVM_HC_TLB_FLUSH
	ecall
	REG_L s4, PT_CAUSE(sp)
	tail pvm_handle_exception_common
SYM_CODE_END(pvm_sup_event_entry)

/*
 * Called from ret_from_exception when pvm_pvcs_actives[cpu] is set.
 * All GPRs are saved in pt_regs(sp).
 */
SYM_CODE_START_NOALIGN(pvm_ret_from_exception)
	REG_L s0, PT_STATUS(sp)
	andi s0, s0, SR_SPP
	bnez s0, .Lpvm_ret_sup

	/* Return to PVM user mode via PVCS + PVM_HC_ERETU. */
#ifdef CONFIG_RISCV_ISA_V_PREEMPTIVE
	move a0, sp
	call riscv_v_context_nesting_end
#endif
#ifdef CONFIG_KSTACK_ERASE
	call stackleak_erase_on_task_stack
#endif
	addi t0, sp, PT_SIZE_ON_STACK
	REG_S t0, TASK_TI_KERNEL_SP(tp)
	scs_save_current
	addi t0, sp, PT_SIZE_ON_STACK

	lw t2, TASK_TI_CPU_NUM(tp)
	slli t2, t2, 3
	la t1, pvm_pvcs_vas
	add t1, t1, t2
	ld t1, 0(t1)
	sd tp, PVCS_KERNEL_TP(t1)
	sd t0, PVCS_KERNEL_SP(t1)

	REG_L a2, PT_EPC(sp)

	sd a2, PVCS_SEPC(t1)
	REG_L t0, PT_STATUS(sp)
	sd t0, PVCS_SSTATUS(t1)
	REG_L t0, PT_SP(sp)
	sd t0, PVCS_SP(t1)
	REG_L t0, PT_TP(sp)
	sd t0, PVCS_TP(t1)
	REG_L t0, PT_RA(sp)
	sd t0, PVCS_RA(t1)
	REG_L t0, PT_GP(sp)
	sd t0, PVCS_GP(t1)
	REG_L t0, PT_T0(sp)
	sd t0, (PVCS_T0 + 0)(t1)
	REG_L t0, PT_T1(sp)
	sd t0, (PVCS_T0 + 8)(t1)
	REG_L t0, PT_T2(sp)
	sd t0, (PVCS_T0 + 16)(t1)
	REG_L t0, PT_T3(sp)
	sd t0, (PVCS_T0 + 24)(t1)
	REG_L t0, PT_T4(sp)
	sd t0, (PVCS_T0 + 32)(t1)
	REG_L t0, PT_T5(sp)
	sd t0, (PVCS_T0 + 40)(t1)
	REG_L t0, PT_T6(sp)
	sd t0, (PVCS_T0 + 48)(t1)
	REG_L t0, PT_A0(sp)
	sd t0, (PVCS_A0 + 0)(t1)
	REG_L t0, PT_A1(sp)
	sd t0, (PVCS_A0 + 8)(t1)
	REG_L t0, PT_A2(sp)
	sd t0, (PVCS_A0 + 16)(t1)
	REG_L t0, PT_A3(sp)
	sd t0, (PVCS_A0 + 24)(t1)
	REG_L t0, PT_A4(sp)
	sd t0, (PVCS_A0 + 32)(t1)
	REG_L t0, PT_A5(sp)
	sd t0, (PVCS_A0 + 40)(t1)
	REG_L t0, PT_A6(sp)
	sd t0, (PVCS_A0 + 48)(t1)
	REG_L t0, PT_A7(sp)
	sd t0, (PVCS_A0 + 56)(t1)
	REG_L t0, PT_S0(sp)
	sd t0, (PVCS_S0 + 0)(t1)
	REG_L t0, PT_S1(sp)
	sd t0, (PVCS_S0 + 8)(t1)
	REG_L t0, PT_S2(sp)
	sd t0, (PVCS_S0 + 16)(t1)
	REG_L t0, PT_S3(sp)
	sd t0, (PVCS_S0 + 24)(t1)
	REG_L t0, PT_S4(sp)
	sd t0, (PVCS_S0 + 32)(t1)
	REG_L t0, PT_S5(sp)
	sd t0, (PVCS_S0 + 40)(t1)
	REG_L t0, PT_S6(sp)
	sd t0, (PVCS_S0 + 48)(t1)
	REG_L t0, PT_S7(sp)
	sd t0, (PVCS_S0 + 56)(t1)
	REG_L t0, PT_S8(sp)
	sd t0, (PVCS_S0 + 64)(t1)
	REG_L t0, PT_S9(sp)
	sd t0, (PVCS_S0 + 72)(t1)
	REG_L t0, PT_S10(sp)
	sd t0, (PVCS_S0 + 80)(t1)
	REG_L t0, PT_S11(sp)
	sd t0, (PVCS_S0 + 88)(t1)

	/*
	 * Keep PVCS IF masked until PVM_HC_ERETU: the hypervisor switches to
	 * user mode, sets IF and delivers any pending interrupt atomically as
	 * a user-origin event. Enabling IF before ERETU would allow an IRQ to
	 * preempt or migrate this task while its user registers reside in the
	 * per-CPU PVCS page rather than in pt_regs on its own kernel stack.
	 */
	fence rw, rw
	li a7, PVM_HC_ERETU
	ecall
1:	j 1b

.Lpvm_ret_sup:
#ifdef CONFIG_RISCV_ISA_V_PREEMPTIVE
	move a0, sp
	call riscv_v_context_nesting_end
#endif
	mv a0, sp
	li a7, PVM_HC_SRET
	ecall
1:	j 1b
SYM_CODE_END(pvm_ret_from_exception)

	.option pop
