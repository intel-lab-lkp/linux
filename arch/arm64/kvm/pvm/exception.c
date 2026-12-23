// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Huawei Technologies Co., Ltd.
 * Author: Kunkun Jiang <jiangkunkun@huawei.com>
 */

#include <linux/kvm_host.h>

#include <asm/kvm_emulate.h>

#include <pvm/pvm.h>

void kvm_pvm_emulate_eret(struct kvm_vcpu *vcpu)
{
	u64 spsr = ctxt_sys_reg(&vcpu->arch.ctxt, SPSR_EL1);

	switch (pvm_eret_target(spsr)) {
	case PVM_ERET_LEGAL:
		break;
	case PVM_ERET_ILLEGAL:
		spsr = kvm_illegal_eret_pstate(vcpu, spsr);
		break;
	case PVM_ERET_EL1T:
		kvm_inject_undefined(vcpu);
		return;
	}

	/* Let the CPU resolve PSTATE.IL and faults at the return PC. */
	*vcpu_pc(vcpu) = pvm_eret_pc(&vcpu->arch.ctxt);
	*vcpu_cpsr(vcpu) = spsr;
}
