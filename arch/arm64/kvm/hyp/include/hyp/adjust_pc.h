// SPDX-License-Identifier: GPL-2.0-only
/*
 * Guest PC manipulation helpers
 *
 * Copyright (C) 2012,2013 - ARM Ltd
 * Copyright (C) 2020 - Google LLC
 * Author: Marc Zyngier <maz@kernel.org>
 */

#ifndef __ARM64_KVM_HYP_ADJUST_PC_H__
#define __ARM64_KVM_HYP_ADJUST_PC_H__

#include <asm/kvm_emulate.h>
#include <asm/kvm_host.h>
#include <asm/kvm_mmu.h>

#ifdef __KVM_NVHE_HYPERVISOR__
#include <nvhe/pkvm.h>

/* Under pKVM a host vCPU's ->kvm is host-writable. */
static inline struct kvm *vcpu_get_kvm(struct kvm_vcpu *vcpu)
{
	if (is_protected_kvm_enabled())
		return pkvm_vcpu_get_kvm(vcpu);

	return kern_hyp_va(vcpu->kvm);
}

static inline void vcpu_put_kvm(struct kvm_vcpu *vcpu, struct kvm *kvm)
{
	if (is_protected_kvm_enabled())
		pkvm_vcpu_put_kvm(vcpu, kvm);
}
#else
static inline struct kvm *vcpu_get_kvm(struct kvm_vcpu *vcpu)
{
	return vcpu->kvm;
}

static inline void vcpu_put_kvm(struct kvm_vcpu *vcpu, struct kvm *kvm)
{
}
#endif

static inline void kvm_skip_instr(struct kvm_vcpu *vcpu)
{
	if (vcpu_mode_is_32bit(vcpu)) {
		kvm_skip_instr32(vcpu);
	} else {
		*vcpu_pc(vcpu) += 4;
		*vcpu_cpsr(vcpu) &= ~PSR_BTYPE_MASK;
	}

	/* advance the singlestep state machine */
	*vcpu_cpsr(vcpu) &= ~DBG_SPSR_SS;
}

/*
 * Skip an instruction which has been emulated at hyp while most guest sysregs
 * are live.
 */
static inline void __kvm_skip_instr(struct kvm_vcpu *vcpu)
{
	*vcpu_pc(vcpu) = read_sysreg_el2(SYS_ELR);
	*vcpu_cpsr(vcpu) = kvm_read_guest_pstate(vcpu);

	kvm_skip_instr(vcpu);

	kvm_write_guest_pstate(*vcpu_cpsr(vcpu));
	write_sysreg_el2(*vcpu_pc(vcpu), SYS_ELR);
}

/*
 * Vector offset for an exception taken from @mode to @target_mode, which
 * must be a privileged mode with PSTATE.SP == 1.
 */
static inline u64 kvm_exception64_offset(unsigned long mode,
					 unsigned long target_mode)
{
	if (mode == target_mode)
		return CURRENT_EL_SP_ELx_VECTOR;
	if ((mode | PSR_MODE_THREAD_BIT) == target_mode)
		return CURRENT_EL_SP_EL0_VECTOR;
	if (!(mode & PSR_MODE32_BIT))
		return LOWER_EL_AArch64_VECTOR;
	return LOWER_EL_AArch32_VECTOR;
}

static inline u64 kvm_exception64_pstate(struct kvm_vcpu *vcpu, u64 old,
					 u64 sctlr, unsigned long target_mode)
{
	u64 new;
	struct kvm *kvm;

	new = 0;

	new |= (old & PSR_N_BIT);
	new |= (old & PSR_Z_BIT);
	new |= (old & PSR_C_BIT);
	new |= (old & PSR_V_BIT);

	kvm = vcpu_get_kvm(vcpu);
	if (kvm && kvm_has_mte(kvm))
		new |= PSR_TCO_BIT;
	vcpu_put_kvm(vcpu, kvm);

	new |= (old & PSR_DIT_BIT);

	// PSTATE.UAO is set to zero upon any exception to AArch64
	// See ARM DDI 0487E.a, page D5-2579.

	// PSTATE.PAN is unchanged unless SCTLR_ELx.SPAN == 0b0
	// SCTLR_ELx.SPAN is RES1 when ARMv8.1-PAN is not implemented
	// See ARM DDI 0487E.a, page D5-2578.
	new |= (old & PSR_PAN_BIT);
	if (!(sctlr & SCTLR_EL1_SPAN))
		new |= PSR_PAN_BIT;

	// PSTATE.SS is set to zero upon any exception to AArch64
	// See ARM DDI 0487E.a, page D2-2452.

	// PSTATE.IL is set to zero upon any exception to AArch64
	// See ARM DDI 0487E.a, page D1-2306.

	// PSTATE.SSBS is set to SCTLR_ELx.DSSBS upon any exception to AArch64
	// See ARM DDI 0487E.a, page D13-3258
	if (sctlr & SCTLR_ELx_DSSBS)
		new |= PSR_SSBS_BIT;

	// PSTATE.BTYPE is set to zero upon any exception to AArch64
	// See ARM DDI 0487E.a, pages D1-2293 to D1-2294.

	new |= PSR_D_BIT;
	new |= PSR_A_BIT;
	new |= PSR_I_BIT;
	new |= PSR_F_BIT;

	new |= target_mode;

	return new;
}

/*
 * Skip an instruction while host sysregs are live.
 * Assumes host is always 64-bit.
 */
static inline void kvm_skip_host_instr(void)
{
	write_sysreg_el2(read_sysreg_el2(SYS_ELR) + 4, SYS_ELR);
}

/*
 * Under pKVM, the vCPU __kvm_adjust_pc() adjusts for @vcpu (NULL leaves the
 * request on @vcpu for its next entry), and the copy of the consumed
 * PC_UPDATE_REQ back to @vcpu.
 */
#ifdef __KVM_NVHE_HYPERVISOR__
struct kvm_vcpu *kvm_adjust_pc_get(struct kvm_vcpu *vcpu);
void kvm_adjust_pc_put(struct kvm_vcpu *vcpu, struct kvm_vcpu *target);
#else
static inline struct kvm_vcpu *kvm_adjust_pc_get(struct kvm_vcpu *vcpu)
{
	return vcpu;
}

static inline void kvm_adjust_pc_put(struct kvm_vcpu *vcpu,
				     struct kvm_vcpu *target)
{
}
#endif

#endif
