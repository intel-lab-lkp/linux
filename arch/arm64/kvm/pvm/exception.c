// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Huawei Technologies Co., Ltd.
 * Author: Kunkun Jiang <jiangkunkun@huawei.com>
 */

#include <linux/kvm_host.h>

#include <asm/kvm_asm.h>
#include <asm/insn.h>
#include <asm/kvm_emulate.h>
#include <asm/kvm_mmu.h>

#include <pvm/pvm.h>

#include "mmu.h"

/* Copy an opcode without retaining a translation or page reference. */
int kvm_pvm_read_guest_insn(struct kvm_vcpu *vcpu, u32 *insn)
{
	struct kvm *kvm = vcpu->kvm;
	struct kvm_s1_trans trans = {};
	u64 pc = *vcpu_pc(vcpu);
	__le32 opcode;
	int idx, ret;

	*insn = 0;
	if (!IS_ALIGNED(pc, sizeof(opcode)))
		return -EFAULT;

	idx = srcu_read_lock(&kvm->srcu);
	if (kvm_pvm_vcpu_mmu_enabled(vcpu)) {
		ret = kvm_pvm_walk_shadow_s1(vcpu, pc, &trans);
		if (ret == -EAGAIN)
			goto out;
		if (ret || !(trans.px || trans.ux)) {
			ret = -EFAULT;
			goto out;
		}
	} else {
		if (pc >= kvm_phys_size(&kvm->arch.mmu)) {
			ret = -EFAULT;
			goto out;
		}
		trans.output = pc;
	}

	ret = kvm_pvm_read_guest_page(kvm, trans.output, &opcode, sizeof(opcode));
	if (!ret)
		*insn = le32_to_cpu(opcode);
out:
	srcu_read_unlock(&kvm->srcu, idx);
	return ret;
}

/* The caller classifies MRS/MSR/SYS; supply the missing SYS64 syndrome. */
int kvm_pvm_emulate_sysreg(struct kvm_vcpu *vcpu, u32 insn)
{
	u32 sysreg, rt;
	u64 esr;

	sysreg = (u32)aarch64_insn_decode_immediate(AARCH64_INSN_IMM_16,
						    insn) << 5;

	/* MSR (immediate) to SPSel uses only CRm[0]. */
	if ((sysreg & ~(CRm_mask << CRm_shift)) == SYS_SPSel_EL0)
		sysreg &= ~(GENMASK(3, 1) << CRm_shift);

	rt = aarch64_insn_decode_register(AARCH64_INSN_REGTYPE_RT, insn);
	esr = ESR_ELx_IL | (ESR_ELx_EC_SYS64 << ESR_ELx_EC_SHIFT) |
	      sysreg_to_esr_sys64_iss(sysreg) |
	      (rt << ESR_ELx_SYS64_ISS_RT_SHIFT) |
	      (aarch64_insn_is_mrs(insn) ? ESR_ELx_SYS64_ISS_DIR_READ :
					ESR_ELx_SYS64_ISS_DIR_WRITE);
	vcpu->arch.fault.esr_el2 = esr;

	return kvm_handle_sys_reg(vcpu);
}

static void pvm_set_mmio_iss(struct kvm_vcpu *vcpu, u32 insn, bool write)
{
	u32 size = insn >> 30;
	u64 iss;

	iss = ESR_ELx_ISV | (size << ESR_ELx_SAS_SHIFT) |
	      ((insn & 0x1f) << ESR_ELx_SRT_SHIFT);
	if (write)
		iss |= ESR_ELx_WNR;
	if (size == AARCH64_INSN_SIZE_64)
		iss |= ESR_ELx_SF;
	vcpu->arch.fault.esr_el2 &= ~(ESR_ELx_ISV | ESR_ELx_WNR |
				       ESR_ELx_SAS | ESR_ELx_SSE |
				       ESR_ELx_SRT_MASK | ESR_ELx_SF | ESR_ELx_AR);
	vcpu->arch.fault.esr_el2 |= iss;
}

int kvm_pvm_handle_mmio(struct kvm_vcpu *vcpu, phys_addr_t ipa,
			const struct kvm_s1_trans *s1)
{
	unsigned int len;
	bool recover = false, write = false;
	u32 insn = 0;
	int ret;

	if (kvm_vcpu_dabt_isvalid(vcpu)) {
		len = kvm_vcpu_dabt_get_as(vcpu);
	} else {
		ret = kvm_pvm_read_guest_insn(vcpu, &insn);
		if (ret == -EAGAIN)
			return 1;
		if (ret)
			goto out;

		write = aarch64_insn_is_str_imm(insn) ||
			aarch64_insn_is_str_reg(insn);
		if (write || aarch64_insn_is_ldr_imm(insn) ||
		    aarch64_insn_is_ldr_reg(insn)) {
			len = 1U << (insn >> 30);
			recover = true;
		} else if (aarch64_insn_is_load_pair(insn) ||
			   aarch64_insn_is_store_pair(insn)) {
			/* Check each element, but leave the pair to NISV. */
			len = (insn & BIT(31)) ? 8 : 4;
		} else {
			goto out;
		}
	}

	/*
	 * A missing shadow mapping can hide a Device alignment fault.
	 * With stage 1 disabled, data accesses default to Device memory.
	 */
	if (!IS_ALIGNED(ipa, len) &&
	    (!s1 || pvm_s1_attr_type(ctxt_sys_reg(&vcpu->arch.ctxt, MAIR_EL1),
				     s1->desc) == PVM_S1_ATTR_DEVICE))
		return kvm_pvm_inject_s1_fault(vcpu, PVM_FSC_ALIGN);

	if (recover)
		pvm_set_mmio_iss(vcpu, insn, write);
out:
	return io_mem_abort(vcpu, ipa);
}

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

/* PVM has no hardware to deliver a pending HCR_EL2.VSE on entry. */
void kvm_pvm_inject_serror(struct kvm_vcpu *vcpu)
{
	/* Retire the previous instruction or take its synchronous exception. */
	__kvm_adjust_pc(vcpu);
	if (*vcpu_cpsr(vcpu) & PSR_A_BIT)
		return;

	kvm_inject_serror_sw(vcpu, vcpu_get_vsesr(vcpu));
	clear_bit(__ffs(HCR_EL2_VSE), vcpu_hcr(vcpu));
}
