// SPDX-License-Identifier: GPL-2.0
#include <linux/kbuild.h>
#include <linux/sched.h>
#include "pvm.h"

int main(void)
{
	OFFSET(TASK_TI_CPU_NUM, task_struct, thread_info.cpu);
	DEFINE(PVM_TF_WORDS, sizeof(struct pvm_trap_frame) / sizeof(unsigned long));
	DEFINE(PVM_TF_TO_HCTX, offsetof(struct vcpu_pvm, hctx) - offsetof(struct vcpu_pvm, tf));
	OFFSET(PVM_TF_OFF, vcpu_pvm, tf_ptr);
	OFFSET(PVM_HCTX_OFF, vcpu_pvm, hctx_ptr);
	OFFSET(PVM_EXIT_FLAG_OFF, vcpu_pvm, exit_to_host);
	OFFSET(PVM_HCTX_STACK_TOP, pvm_hart_ctx, stack_top);
	OFFSET(PVM_HCTX_GP, pvm_hart_ctx, host_gp);
	OFFSET(PVM_HCTX_TP, pvm_hart_ctx, host_tp);
	OFFSET(PVM_HCTX_STVEC, pvm_hart_ctx, host_stvec);
	OFFSET(PVM_HCTX_LOADED_SATP, pvm_hart_ctx, loaded_satp);
	OFFSET(PVM_HCTX_SIE, pvm_hart_ctx, host_sie);
	OFFSET(PVM_HCTX_SSCRATCH, pvm_hart_ctx, host_sscratch);
	OFFSET(PVM_HCTX_SSTATUS, pvm_hart_ctx, host_sstatus);
	OFFSET(PVM_HCTX_SATP, pvm_hart_ctx, host_satp);
	OFFSET(PVM_HCTX_SP, pvm_hart_ctx, host_sp);
	OFFSET(PVM_HCTX_RA, pvm_hart_ctx, host_ra);
	OFFSET(PVM_HCTX_SREGS, pvm_hart_ctx, host_s);
	return 0;
}
