// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2015 - ARM Ltd
 * Author: Marc Zyngier <marc.zyngier@arm.com>
 */

#ifndef __ARM64_KVM_HYP_SWITCH_H__
#define __ARM64_KVM_HYP_SWITCH_H__

#include <hyp/adjust_pc.h>
#include <hyp/fault.h>

#include <linux/arm-smccc.h>
#include <linux/kvm_host.h>
#include <linux/types.h>
#include <linux/jump_label.h>
#include <linux/uaccess.h>
#include <uapi/linux/psci.h>

#include <kvm/arm_psci.h>

#include <asm/barrier.h>
#include <asm/cpufeature.h>
#include <asm/extable.h>
#include <asm/kprobes.h>
#include <asm/insn.h>
#include <asm/kvm_asm.h>
#include <asm/kvm_emulate.h>
#include <asm/kvm_hyp.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_nested.h>
#include <asm/kvm_pvm.h>
#include <asm/fpsimd.h>
#include <asm/debug-monitors.h>
#include <asm/processor.h>
#include <asm/traps.h>

struct kvm_exception_table_entry {
	int insn, fixup;
};

extern struct kvm_exception_table_entry __start___kvm_ex_table;
extern struct kvm_exception_table_entry __stop___kvm_ex_table;

/* Save the 32-bit only FPSIMD system register state */
static inline void __fpsimd_save_fpexc32(struct kvm_vcpu *vcpu)
{
	if (!vcpu_el1_is_32bit(vcpu))
		return;

	__vcpu_assign_sys_reg(vcpu, FPEXC32_EL2, read_sysreg(fpexc32_el2));
}

static inline void __activate_traps_fpsimd32(struct kvm_vcpu *vcpu)
{
	/*
	 * We are about to set CPTR_EL2.TFP to trap all floating point
	 * register accesses to EL2, however, the ARM ARM clearly states that
	 * traps are only taken to EL2 if the operation would not otherwise
	 * trap to EL1.  Therefore, always make sure that for 32-bit guests,
	 * we set FPEXC.EN to prevent traps to EL1, when setting the TFP bit.
	 * If FP/ASIMD is not implemented, FPEXC is UNDEFINED and any access to
	 * it will cause an exception.
	 */
	if (vcpu_el1_is_32bit(vcpu) && system_supports_fpsimd())
		write_sysreg(1 << 30, fpexc32_el2);
}

static inline void __activate_cptr_traps_nvhe(struct kvm_vcpu *vcpu)
{
	u64 val = CPTR_NVHE_EL2_RES1 | CPTR_EL2_TAM | CPTR_EL2_TTA;

	/*
	 * Always trap SME since it's not supported in KVM.
	 * TSM is RES1 if SME isn't implemented.
	 */
	val |= CPTR_EL2_TSM;

	if (!vcpu_has_sve(vcpu) || !guest_owns_fp_regs())
		val |= CPTR_EL2_TZ;

	if (!guest_owns_fp_regs())
		val |= CPTR_EL2_TFP;

	write_sysreg(val, cptr_el2);
}

static inline void __activate_cptr_traps_vhe(struct kvm_vcpu *vcpu)
{
	/*
	 * With VHE (HCR.E2H == 1), accesses to CPACR_EL1 are routed to
	 * CPTR_EL2. In general, CPACR_EL1 has the same layout as CPTR_EL2,
	 * except for some missing controls, such as TAM.
	 * In this case, CPTR_EL2.TAM has the same position with or without
	 * VHE (HCR.E2H == 1) which allows us to use here the CPTR_EL2.TAM
	 * shift value for trapping the AMU accesses.
	 */
	u64 val = CPTR_EL2_TAM | CPACR_EL1_TTA;
	u64 cptr;

	if (guest_owns_fp_regs()) {
		val |= CPACR_EL1_FPEN;
		if (vcpu_has_sve(vcpu))
			val |= CPACR_EL1_ZEN;
	}

	if (!vcpu_has_nv(vcpu))
		goto write;

	/*
	 * The architecture is a bit crap (what a surprise): an EL2 guest
	 * writing to CPTR_EL2 via CPACR_EL1 can't set any of TCPAC or TTA,
	 * as they are RES0 in the guest's view. To work around it, trap the
	 * sucker using the very same bit it can't set. FEAT_NV2p1 fixes it.
	 */
	if (!cpus_have_final_cap(ARM64_HAS_NV2P1) &&
	    vcpu_el2_e2h_is_set(vcpu) && is_hyp_ctxt(vcpu))
		val |= CPTR_EL2_TCPAC;

	/*
	 * Layer the guest hypervisor's trap configuration on top of our own if
	 * we're in a nested context.
	 */
	if (is_hyp_ctxt(vcpu))
		goto write;

	cptr = vcpu_sanitised_cptr_el2(vcpu);

	/*
	 * Pay attention, there's some interesting detail here.
	 *
	 * The CPTR_EL2.xEN fields are 2 bits wide, although there are only two
	 * meaningful trap states when HCR_EL2.TGE = 0 (running a nested guest):
	 *
	 *  - CPTR_EL2.xEN = x0, traps are enabled
	 *  - CPTR_EL2.xEN = x1, traps are disabled
	 *
	 * In other words, bit[0] determines if guest accesses trap or not. In
	 * the interest of simplicity, clear the entire field if the guest
	 * hypervisor has traps enabled to dispel any illusion of something more
	 * complicated taking place.
	 */
	if (!(SYS_FIELD_GET(CPACR_EL1, FPEN, cptr) & BIT(0)))
		val &= ~CPACR_EL1_FPEN;
	if (!(SYS_FIELD_GET(CPACR_EL1, ZEN, cptr) & BIT(0)))
		val &= ~CPACR_EL1_ZEN;

	if (kvm_has_feat(vcpu->kvm, ID_AA64MMFR3_EL1, S1POE, IMP))
		val |= cptr & CPACR_EL1_E0POE;

	val |= cptr & CPTR_EL2_TCPAC;

write:
	write_sysreg(val, cpacr_el1);
}

static inline void __activate_cptr_traps(struct kvm_vcpu *vcpu)
{
	if (!guest_owns_fp_regs())
		__activate_traps_fpsimd32(vcpu);

	if (has_vhe() || has_hvhe())
		__activate_cptr_traps_vhe(vcpu);
	else
		__activate_cptr_traps_nvhe(vcpu);
}

static inline void __deactivate_cptr_traps_nvhe(struct kvm_vcpu *vcpu)
{
	u64 val = CPTR_NVHE_EL2_RES1;

	if (!cpus_have_final_cap(ARM64_SVE))
		val |= CPTR_EL2_TZ;
	if (!cpus_have_final_cap(ARM64_SME))
		val |= CPTR_EL2_TSM;

	write_sysreg(val, cptr_el2);
}

static inline void __deactivate_cptr_traps_vhe(struct kvm_vcpu *vcpu)
{
	u64 val = CPACR_EL1_FPEN;

	if (cpus_have_final_cap(ARM64_SVE))
		val |= CPACR_EL1_ZEN;
	if (cpus_have_final_cap(ARM64_SME))
		val |= CPACR_EL1_SMEN;
	if (cpus_have_final_cap(ARM64_HAS_S1POE))
		val |= CPACR_EL1_E0POE;

	write_sysreg(val, cpacr_el1);
}

static inline void __deactivate_cptr_traps(struct kvm_vcpu *vcpu)
{
	if (has_vhe() || has_hvhe())
		__deactivate_cptr_traps_vhe(vcpu);
	else
		__deactivate_cptr_traps_nvhe(vcpu);
}

static inline bool cpu_has_amu(void)
{
       u64 pfr0 = read_sysreg_s(SYS_ID_AA64PFR0_EL1);

       return cpuid_feature_extract_unsigned_field(pfr0,
               ID_AA64PFR0_EL1_AMU_SHIFT);
}

#define __activate_fgt(hctxt, vcpu, reg)				\
	do {								\
		ctxt_sys_reg(hctxt, reg) = read_sysreg_s(SYS_ ## reg);	\
		write_sysreg_s(*vcpu_fgt(vcpu, reg), SYS_ ## reg);	\
	} while (0)

static inline void __activate_traps_hfgxtr(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	if (!cpus_have_final_cap(ARM64_HAS_FGT))
		return;

	__activate_fgt(hctxt, vcpu, HFGRTR_EL2);
	__activate_fgt(hctxt, vcpu, HFGWTR_EL2);
	__activate_fgt(hctxt, vcpu, HFGITR_EL2);
	__activate_fgt(hctxt, vcpu, HDFGRTR_EL2);
	__activate_fgt(hctxt, vcpu, HDFGWTR_EL2);

	if (cpu_has_amu())
		__activate_fgt(hctxt, vcpu, HAFGRTR_EL2);

	if (!cpus_have_final_cap(ARM64_HAS_FGT2))
	    return;

	__activate_fgt(hctxt, vcpu, HFGRTR2_EL2);
	__activate_fgt(hctxt, vcpu, HFGWTR2_EL2);
	__activate_fgt(hctxt, vcpu, HFGITR2_EL2);
	__activate_fgt(hctxt, vcpu, HDFGRTR2_EL2);
	__activate_fgt(hctxt, vcpu, HDFGWTR2_EL2);
}

static inline void __activate_traps_ich_hfgxtr(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	if (!cpus_have_final_cap(ARM64_HAS_GICV5_CPUIF))
		return;

	__activate_fgt(hctxt, vcpu, ICH_HFGRTR_EL2);
	__activate_fgt(hctxt, vcpu, ICH_HFGWTR_EL2);
	__activate_fgt(hctxt, vcpu, ICH_HFGITR_EL2);
}

#define __deactivate_fgt(hctxt, vcpu, reg)				\
	do {								\
		write_sysreg_s(ctxt_sys_reg(hctxt, reg),		\
			       SYS_ ## reg);				\
	} while(0)

static inline void __deactivate_traps_hfgxtr(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	if (!cpus_have_final_cap(ARM64_HAS_FGT))
		return;

	__deactivate_fgt(hctxt, vcpu, HFGRTR_EL2);
	__deactivate_fgt(hctxt, vcpu, HFGWTR_EL2);
	__deactivate_fgt(hctxt, vcpu, HFGITR_EL2);
	__deactivate_fgt(hctxt, vcpu, HDFGRTR_EL2);
	__deactivate_fgt(hctxt, vcpu, HDFGWTR_EL2);

	if (cpu_has_amu())
		__deactivate_fgt(hctxt, vcpu, HAFGRTR_EL2);

	if (!cpus_have_final_cap(ARM64_HAS_FGT2))
	    return;

	__deactivate_fgt(hctxt, vcpu, HFGRTR2_EL2);
	__deactivate_fgt(hctxt, vcpu, HFGWTR2_EL2);
	__deactivate_fgt(hctxt, vcpu, HFGITR2_EL2);
	__deactivate_fgt(hctxt, vcpu, HDFGRTR2_EL2);
	__deactivate_fgt(hctxt, vcpu, HDFGWTR2_EL2);
}

static inline void __deactivate_traps_ich_hfgxtr(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	if (!cpus_have_final_cap(ARM64_HAS_GICV5_CPUIF))
		return;

	__deactivate_fgt(hctxt, vcpu, ICH_HFGRTR_EL2);
	__deactivate_fgt(hctxt, vcpu, ICH_HFGWTR_EL2);
	__deactivate_fgt(hctxt, vcpu, ICH_HFGITR_EL2);

}

static inline void  __activate_traps_mpam(struct kvm_vcpu *vcpu)
{
	u64 clr = MPAM2_EL2_EnMPAMSM;
	u64 set = MPAM2_EL2_TRAPMPAM0EL1 | MPAM2_EL2_TRAPMPAM1EL1;

	if (!system_supports_mpam())
		return;

	/* trap guest access to MPAMIDR_EL1 */
	if (system_supports_mpam_hcr()) {
		write_sysreg_s(MPAMHCR_EL2_TRAP_MPAMIDR_EL1, SYS_MPAMHCR_EL2);
	} else {
		/* From v1.1 TIDR can trap MPAMIDR, set it unconditionally */
		set |= MPAM2_EL2_TIDR;
	}

	sysreg_clear_set_s(SYS_MPAM2_EL2, clr, set);
}

static inline void __deactivate_traps_mpam(void)
{
	u64 clr = MPAM2_EL2_TRAPMPAM0EL1 | MPAM2_EL2_TRAPMPAM1EL1 | MPAM2_EL2_TIDR;
	u64 set = MPAM2_EL2_EnMPAMSM;

	if (!system_supports_mpam())
		return;

	sysreg_clear_set_s(SYS_MPAM2_EL2, clr, set);

	if (system_supports_mpam_hcr())
		write_sysreg_s(MPAMHCR_HOST_FLAGS, SYS_MPAMHCR_EL2);
}

/*
 * Just like for HCR_EL2, we can't let the guest mess with some of the
 * basics we rely on in HCRX_EL2. However, the major difference is that
 * HCRX_EL2 only affects EL1, and never EL2 (sudden outburst of sanity, I
 * guess). So it is always the guest inflicting it on its own guestx.
 *
 * Things we don't want to let the guest control are:
 *
 * - TMEA: That's for us to decide how an SEA is routed, not the guest.
 *
 * - PTTWI: Similarly, it is for us to decide whether Reduced Coherency for
 *   the PTW is a thing. It really isn't.
 *
 * - EnIDCP128: We don't allow IMPDEF sysregs -- full stop.
 */
#define NV_HCRX_GUEST_EXCLUDE	(HCRX_EL2_TMEA	    | HCRX_EL2_PTTWI | \
				 HCRX_EL2_EnIDCP128)

static inline void __activate_traps_common(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	/* Trap on AArch32 cp15 c15 (impdef sysregs) accesses (EL1 or EL0) */
	write_sysreg(1 << 15, hstr_el2);

	/*
	 * Make sure we trap PMU access from EL0 to EL2. Also sanitize
	 * PMSELR_EL0 to make sure it never contains the cycle
	 * counter, which could make a PMXEVCNTR_EL0 access UNDEF at
	 * EL1 instead of being trapped to EL2.
	 */
	if (system_supports_pmuv3()) {
		write_sysreg(0, pmselr_el0);

		ctxt_sys_reg(hctxt, PMUSERENR_EL0) = read_sysreg(pmuserenr_el0);
		write_sysreg(ARMV8_PMU_USERENR_MASK, pmuserenr_el0);
		vcpu_set_flag(vcpu, PMUSERENR_ON_CPU);
	}

	if (cpus_have_final_cap(ARM64_HAS_HCX)) {
		u64 hcrx = vcpu->arch.hcrx_el2;
		if (is_nested_ctxt(vcpu)) {
			u64 val = __vcpu_sys_reg(vcpu, HCRX_EL2);
			hcrx |= (val & ~NV_HCRX_GUEST_EXCLUDE);
			hcrx &= ~(~val & ~NV_HCRX_GUEST_EXCLUDE);
		}

		ctxt_sys_reg(hctxt, HCRX_EL2) = read_sysreg_s(SYS_HCRX_EL2);
		write_sysreg_s(hcrx, SYS_HCRX_EL2);
	}

	__activate_traps_hfgxtr(vcpu);
	__activate_traps_ich_hfgxtr(vcpu);
	__activate_traps_mpam(vcpu);
}

static inline void __deactivate_traps_common(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	write_sysreg(0, hstr_el2);
	if (system_supports_pmuv3()) {
		write_sysreg(ctxt_sys_reg(hctxt, PMUSERENR_EL0), pmuserenr_el0);
		vcpu_clear_flag(vcpu, PMUSERENR_ON_CPU);
	}

	if (cpus_have_final_cap(ARM64_HAS_HCX))
		write_sysreg_s(ctxt_sys_reg(hctxt, HCRX_EL2), SYS_HCRX_EL2);

	__deactivate_traps_hfgxtr(vcpu);
	__deactivate_traps_ich_hfgxtr(vcpu);
	__deactivate_traps_mpam();
}

static inline void ___activate_traps(struct kvm_vcpu *vcpu, u64 hcr)
{
	if (cpus_have_final_cap(ARM64_WORKAROUND_CAVIUM_TX2_219_TVM))
		hcr |= HCR_EL2_TVM;

	write_sysreg_hcr(hcr);

	if (cpus_have_final_cap(ARM64_HAS_RAS_EXTN) && (hcr & HCR_EL2_VSE)) {
		u64 vsesr;

		/*
		 * When HCR_EL2.AMO is set, physical SErrors are taken to EL2
		 * and vSError injection is enabled for EL1. Conveniently, for
		 * NV this means that it is never the case where a 'physical'
		 * SError (injected by KVM or userspace) and vSError are
		 * deliverable to the same context.
		 *
		 * As such, we can trivially select between the host or guest's
		 * VSESR_EL2. Except for the case that FEAT_RAS hasn't been
		 * exposed to the guest, where ESR propagation in hardware
		 * occurs unconditionally.
		 *
		 * Paper over the architectural wart and use an IMPLEMENTATION
		 * DEFINED ESR value in case FEAT_RAS is hidden from the guest.
		 */
		if (!vserror_state_is_nested(vcpu))
			vsesr = vcpu->arch.vsesr_el2;
		else if (kvm_has_ras(kern_hyp_va(vcpu->kvm)))
			vsesr = __vcpu_sys_reg(vcpu, VSESR_EL2);
		else
			vsesr = ESR_ELx_ISV;

		write_sysreg_s(vsesr, SYS_VSESR_EL2);
	}
}

static inline void ___deactivate_traps(struct kvm_vcpu *vcpu)
{
	u64 *hcr;

	if (vserror_state_is_nested(vcpu))
		hcr = __ctxt_sys_reg(&vcpu->arch.ctxt, HCR_EL2);
	else
		hcr = &vcpu->arch.hcr_el2;

	/*
	 * If we pended a virtual abort, preserve it until it gets
	 * cleared. See D1.14.3 (Virtual Interrupts) for details, but
	 * the crucial bit is "On taking a vSError interrupt,
	 * HCR_EL2.VSE is cleared to 0."
	 *
	 * Additionally, when in a nested context we need to propagate the
	 * updated state to the guest hypervisor's HCR_EL2.
	 */
	if (*hcr & HCR_EL2_VSE) {
		*hcr &= ~HCR_EL2_VSE;
		*hcr |= read_sysreg(hcr_el2) & HCR_EL2_VSE;
	}
}

static inline bool __populate_fault_info(struct kvm_vcpu *vcpu)
{
	return __get_fault_info(vcpu->arch.fault.esr_el2, &vcpu->arch.fault);
}

static inline bool kvm_hyp_handle_mops(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u64 spsr;

	*vcpu_pc(vcpu) = read_sysreg_el2(SYS_ELR);
	arm64_mops_reset_regs(&vcpu->arch.ctxt.regs, vcpu->arch.fault.esr_el2);
	write_sysreg_el2(*vcpu_pc(vcpu), SYS_ELR);

	/*
	 * Finish potential single step before executing the prologue
	 * instruction. Modify the hardware SPSR_EL2 directly, as vcpu_cpsr()
	 * may hold a synthetic (vEL2) value for a guest hypervisor.
	 */
	spsr = read_sysreg_el2(SYS_SPSR);
	write_sysreg_el2(spsr & ~DBG_SPSR_SS, SYS_SPSR);

	return true;
}

static inline void __hyp_sve_restore_guest(struct kvm_vcpu *vcpu)
{
	u64 zcr_el2 = vcpu_sve_max_vq(vcpu) - 1;

	/*
	 * The vCPU's saved SVE state layout always matches the max VL of the
	 * vCPU. Start off with the max VL so we can load the SVE state.
	 */
	sve_cond_update_zcr_vq(zcr_el2, SYS_ZCR_EL2);
	sve_load_state(kern_hyp_va(vcpu->arch.sve_state), true);
	fpsimd_load_common(&vcpu->arch.ctxt.fp_regs);

	/*
	 * The effective VL for a VM could differ from the max VL when running a
	 * nested guest, as the guest hypervisor could select a smaller VL. Slap
	 * that into hardware before wrapping up.
	 */
	if (is_nested_ctxt(vcpu)) {
		zcr_el2 = min(zcr_el2, __vcpu_sys_reg(vcpu, ZCR_EL2));
		sve_cond_update_zcr_vq(zcr_el2, SYS_ZCR_EL2);
	}

	write_sysreg_el1(__vcpu_sys_reg(vcpu, vcpu_sve_zcr_elx(vcpu)), SYS_ZCR);
}

static inline void __hyp_sve_save_host(void)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);
	struct arm64_sve_state *sve_regs = *host_data_ptr(sve_regs);

	ctxt_sys_reg(hctxt, ZCR_EL1) = read_sysreg_el1(SYS_ZCR);
	write_sysreg_s(sve_vq_from_vl(kvm_host_sve_max_vl) - 1, SYS_ZCR_EL2);
	sve_save_state(sve_regs, true);
	fpsimd_save_common(&hctxt->fp_regs);
}

static inline void fpsimd_lazy_switch_to_guest(struct kvm_vcpu *vcpu)
{
	u64 zcr_el1, zcr_el2;

	if (!guest_owns_fp_regs())
		return;

	if (vcpu_has_sve(vcpu)) {
		zcr_el2 = vcpu_sve_max_vq(vcpu) - 1;

		/* A guest hypervisor may restrict the effective max VL. */
		if (is_nested_ctxt(vcpu))
			zcr_el2 = min(zcr_el2, __vcpu_sys_reg(vcpu, ZCR_EL2));

		write_sysreg_el2(zcr_el2, SYS_ZCR);

		zcr_el1 = __vcpu_sys_reg(vcpu, vcpu_sve_zcr_elx(vcpu));
		write_sysreg_el1(zcr_el1, SYS_ZCR);
	}
}

static inline void fpsimd_lazy_switch_to_host(struct kvm_vcpu *vcpu)
{
	u64 zcr_el1, zcr_el2;

	if (!guest_owns_fp_regs())
		return;

	/*
	 * When the guest owns the FP regs, we know that guest+hyp traps for
	 * any FPSIMD/SVE/SME features exposed to the guest have been disabled
	 * by either __activate_cptr_traps() or kvm_hyp_handle_fpsimd()
	 * prior to __guest_entry(). As __guest_entry() guarantees a context
	 * synchronization event, we don't need an ISB here to avoid taking
	 * traps for anything that was exposed to the guest.
	 */
	if (vcpu_has_sve(vcpu)) {
		zcr_el1 = read_sysreg_el1(SYS_ZCR);
		__vcpu_assign_sys_reg(vcpu, vcpu_sve_zcr_elx(vcpu), zcr_el1);

		/*
		 * The guest's state is always saved using the guest's max VL.
		 * Ensure that the host has the guest's max VL active such that
		 * the host can save the guest's state lazily, but don't
		 * artificially restrict the host to the guest's max VL.
		 */
		if (has_vhe()) {
			zcr_el2 = vcpu_sve_max_vq(vcpu) - 1;
			write_sysreg_el2(zcr_el2, SYS_ZCR);
		} else {
			zcr_el2 = sve_vq_from_vl(kvm_host_sve_max_vl) - 1;
			write_sysreg_el2(zcr_el2, SYS_ZCR);

			zcr_el1 = vcpu_sve_max_vq(vcpu) - 1;
			write_sysreg_el1(zcr_el1, SYS_ZCR);
		}
	}
}

static void kvm_hyp_save_fpsimd_host(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *hctxt = host_data_ptr(host_ctxt);

	/*
	 * Non-protected kvm relies on the host restoring its sve state.
	 * Protected kvm restores the host's sve state as not to reveal that
	 * fpsimd was used by a guest nor leak upper sve bits.
	 */
	if (system_supports_sve()) {
		__hyp_sve_save_host();
	} else {
		fpsimd_save_state(&hctxt->fp_regs);
	}

	if (kvm_has_fpmr(kern_hyp_va(vcpu->kvm)))
		ctxt_sys_reg(hctxt, FPMR) = read_sysreg_s(SYS_FPMR);
}


/*
 * We trap the first access to the FP/SIMD to save the host context and
 * restore the guest context lazily.
 * If FP/SIMD is not implemented, handle the trap and inject an undefined
 * instruction exception to the guest. Similarly for trapped SVE accesses.
 */
static inline bool kvm_hyp_handle_fpsimd(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	bool sve_guest;
	u8 esr_ec;

	if (!system_supports_fpsimd() || is_pvm_mode())
		return false;

	sve_guest = vcpu_has_sve(vcpu);
	esr_ec = kvm_vcpu_trap_get_class(vcpu);

	/* Only handle traps the vCPU can support here: */
	switch (esr_ec) {
	case ESR_ELx_EC_FP_ASIMD:
		/* Forward traps to the guest hypervisor as required */
		if (guest_hyp_fpsimd_traps_enabled(vcpu))
			return false;
		break;
	case ESR_ELx_EC_SYS64:
		fallthrough;
	case ESR_ELx_EC_SVE:
		if (!sve_guest)
			return false;
		if (guest_hyp_sve_traps_enabled(vcpu))
			return false;
		break;
	default:
		return false;
	}

	/* Valid trap.  Switch the context: */

	/* First disable enough traps to allow us to update the registers */
	__deactivate_cptr_traps(vcpu);
	isb();

	/* Write out the host state if it's in the registers */
	if (is_protected_kvm_enabled() && host_owns_fp_regs())
		kvm_hyp_save_fpsimd_host(vcpu);

	/* Restore the guest state */
	if (sve_guest)
		__hyp_sve_restore_guest(vcpu);
	else
		fpsimd_load_state(&vcpu->arch.ctxt.fp_regs);

	if (kvm_has_fpmr(kern_hyp_va(vcpu->kvm)))
		write_sysreg_s(__vcpu_sys_reg(vcpu, FPMR), SYS_FPMR);

	/* Skip restoring fpexc32 for AArch64 guests */
	if (!(read_sysreg(hcr_el2) & HCR_EL2_RW))
		write_sysreg(__vcpu_sys_reg(vcpu, FPEXC32_EL2), fpexc32_el2);

	*host_data_ptr(fp_owner) = FP_STATE_GUEST_OWNED;

	/*
	 * Re-enable traps necessary for the current state of the guest, e.g.
	 * those enabled by a guest hypervisor. The ERET to the guest will
	 * provide the necessary context synchronization.
	 */
	__activate_cptr_traps(vcpu);

	return true;
}

static inline bool handle_tx2_tvm(struct kvm_vcpu *vcpu)
{
	u32 sysreg = esr_sys64_to_sysreg(kvm_vcpu_get_esr(vcpu));
	int rt = kvm_vcpu_sys_get_rt(vcpu);
	u64 val = vcpu_get_reg(vcpu, rt);

	/*
	 * The normal sysreg handling code expects to see the traps,
	 * let's not do anything here.
	 */
	if (vcpu->arch.hcr_el2 & HCR_EL2_TVM)
		return false;

	switch (sysreg) {
	case SYS_SCTLR_EL1:
		write_sysreg_el1(val, SYS_SCTLR);
		break;
	case SYS_TTBR0_EL1:
		write_sysreg_el1(val, SYS_TTBR0);
		break;
	case SYS_TTBR1_EL1:
		write_sysreg_el1(val, SYS_TTBR1);
		break;
	case SYS_TCR_EL1:
		write_sysreg_el1(val, SYS_TCR);
		break;
	case SYS_ESR_EL1:
		write_sysreg_el1(val, SYS_ESR);
		break;
	case SYS_FAR_EL1:
		write_sysreg_el1(val, SYS_FAR);
		break;
	case SYS_AFSR0_EL1:
		write_sysreg_el1(val, SYS_AFSR0);
		break;
	case SYS_AFSR1_EL1:
		write_sysreg_el1(val, SYS_AFSR1);
		break;
	case SYS_MAIR_EL1:
		write_sysreg_el1(val, SYS_MAIR);
		break;
	case SYS_AMAIR_EL1:
		write_sysreg_el1(val, SYS_AMAIR);
		break;
	case SYS_CONTEXTIDR_EL1:
		write_sysreg_el1(val, SYS_CONTEXTIDR);
		break;
	default:
		return false;
	}

	__kvm_skip_instr(vcpu);
	return true;
}

static inline u64 compute_counter_value(struct arch_timer_context *ctxt)
{
	return arch_timer_read_cntpct_el0() - timer_get_offset(ctxt);
}

static bool kvm_hyp_handle_pvm_counter(struct kvm_vcpu *vcpu)
{
	u64 esr = kvm_vcpu_get_esr(vcpu);
	u64 val, access;

	if (!is_pvm_mode() || !(esr & ESR_ELx_SYS64_ISS_DIR_READ))
		return false;

	switch (esr_sys64_to_sysreg(esr)) {
	case SYS_CNTPCT_EL0:
		access = ARCH_TIMER_USR_PCT_ACCESS_EN;
		break;
	case SYS_CNTVCT_EL0:
		access = ARCH_TIMER_USR_VCT_ACCESS_EN;
		break;
	default:
		return false;
	}

	if (pvm_vcpu_in_user_ctxt(vcpu) &&
	    !(__vcpu_sys_reg(vcpu, CNTKCTL_EL1) & access))
		return false;

	val = kvm_rv_timer_get_reg(vcpu, KVM_REG_ARM_TIMER_CNT);
	vcpu_set_reg(vcpu, kvm_vcpu_sys_get_rt(vcpu), val);
	__kvm_skip_instr(vcpu);
	return true;
}

static bool kvm_handle_cntxct(struct kvm_vcpu *vcpu)
{
	struct arch_timer_context *ctxt;
	u32 sysreg;
	u64 val;

	if (is_pvm_mode())
		return false;

	/*
	 * We only get here for 64bit guests, 32bit guests will hit
	 * the long and winding road all the way to the standard
	 * handling. Yes, it sucks to be irrelevant.
	 *
	 * Also, we only deal with non-hypervisor context here (either
	 * an EL1 guest, or a non-HYP context of an EL2 guest).
	 */
	if (is_hyp_ctxt(vcpu))
		return false;

	sysreg = esr_sys64_to_sysreg(kvm_vcpu_get_esr(vcpu));

	switch (sysreg) {
	case SYS_CNTPCT_EL0:
	case SYS_CNTPCTSS_EL0:
		if (vcpu_has_nv(vcpu)) {
			/* Check for guest hypervisor trapping */
			val = __vcpu_sys_reg(vcpu, CNTHCTL_EL2);
			if (!vcpu_el2_e2h_is_set(vcpu))
				val = (val & CNTHCTL_EL1PCTEN) << 10;

			if (!(val & (CNTHCTL_EL1PCTEN << 10)))
				return false;
		}

		ctxt = vcpu_ptimer(vcpu);
		break;
	case SYS_CNTVCT_EL0:
	case SYS_CNTVCTSS_EL0:
		if (vcpu_has_nv(vcpu)) {
			/* Check for guest hypervisor trapping */
			val = __vcpu_sys_reg(vcpu, CNTHCTL_EL2);

			if (val & CNTHCTL_EL1TVCT)
				return false;
		}

		ctxt = vcpu_vtimer(vcpu);
		break;
	default:
		return false;
	}

	val = compute_counter_value(ctxt);

	vcpu_set_reg(vcpu, kvm_vcpu_sys_get_rt(vcpu), val);
	__kvm_skip_instr(vcpu);
	return true;
}

static bool handle_ampere1_tcr(struct kvm_vcpu *vcpu)
{
	u32 sysreg = esr_sys64_to_sysreg(kvm_vcpu_get_esr(vcpu));
	int rt = kvm_vcpu_sys_get_rt(vcpu);
	u64 val = vcpu_get_reg(vcpu, rt);

	if (sysreg != SYS_TCR_EL1)
		return false;

	/*
	 * Affected parts do not advertise support for hardware Access Flag /
	 * Dirty state management in ID_AA64MMFR1_EL1.HAFDBS, but the underlying
	 * control bits are still functional. The architecture requires these be
	 * RES0 on systems that do not implement FEAT_HAFDBS.
	 *
	 * Uphold the requirements of the architecture by masking guest writes
	 * to TCR_EL1.{HA,HD} here.
	 */
	val &= ~(TCR_HD | TCR_HA);
	write_sysreg_el1(val, SYS_TCR);
	__kvm_skip_instr(vcpu);
	return true;
}

/*
 * With SCTLR_EL1.UMA clear, DAIF accesses at physical EL0 trap to EL1.
 * DAIFSet and DAIFClr encode their immediate in CRm. Update the virtual
 * masks before __kvm_skip_instr() so it preserves them while clearing
 * DAIF in the physical return state.
 */
static bool kvm_hyp_handle_daif(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u64 esr = kvm_vcpu_get_esr(vcpu);
	u32 sysreg = esr_sys64_to_sysreg(esr);
	u32 imm = sys_reg_CRm(sysreg);
	u64 old = *vcpu_cpsr(vcpu);
	u64 daif;

	/* Let the host reflect traps caused by the guest's SCTLR_EL1.UMA. */
	if (pvm_vcpu_traps_daif(vcpu))
		return false;

	if (sysreg == SYS_DAIF) {
		int rt = kvm_vcpu_sys_get_rt(vcpu);

		if (esr & ESR_ELx_SYS64_ISS_DIR_READ) {
			vcpu_set_reg(vcpu, rt, old & DAIF_MASK);
			__kvm_skip_instr(vcpu);
			return true;
		}
		daif = vcpu_get_reg(vcpu, rt);
	} else if (sysreg == SYS_DAIFSET(imm)) {
		daif = old | FIELD_PREP(DAIF_MASK, imm);
	} else if (sysreg == SYS_DAIFCLR(imm)) {
		daif = old & ~FIELD_PREP(DAIF_MASK, imm);
	} else {
		return false;
	}

	*vcpu_cpsr(vcpu) = pvm_set_daif(old, daif);
	__kvm_skip_instr(vcpu);

	if (((old & PSR_I_BIT) && !(daif & PSR_I_BIT) &&
	     pvm_vcpu_irq_queued(vcpu)) ||
	    ((old & PSR_A_BIT) && !(daif & PSR_A_BIT) &&
	     (*vcpu_hcr(vcpu) & HCR_EL2_VSE))) {
		/*
		 * The write has retired. Return to the host to deliver the
		 * newly unmasked exception before the next instruction.
		 */
		*exit_code = ARM_EXCEPTION_IRQ;
		return false;
	}

	return true;
}

static inline bool kvm_hyp_handle_sysreg(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	if (kvm_hyp_handle_pvm_counter(vcpu))
		return true;

	if (is_pvm_mode() && kvm_hyp_handle_daif(vcpu, exit_code))
		return true;

	if (cpus_have_final_cap(ARM64_WORKAROUND_CAVIUM_TX2_219_TVM) &&
	    handle_tx2_tvm(vcpu))
		return true;

	if (cpus_have_final_cap(ARM64_WORKAROUND_AMPERE_AC03_CPU_38) &&
	    handle_ampere1_tcr(vcpu))
		return true;

	if (static_branch_unlikely(&vgic_v3_cpuif_trap) &&
	    __vgic_v3_perform_cpuif_access(vcpu) == 1)
		return true;

	if (kvm_handle_cntxct(vcpu))
		return true;

	return false;
}

static inline bool kvm_hyp_handle_cp15_32(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	if (static_branch_unlikely(&vgic_v3_cpuif_trap) &&
	    __vgic_v3_perform_cpuif_access(vcpu) == 1)
		return true;

	return false;
}

static inline bool kvm_hyp_handle_memory_fault(struct kvm_vcpu *vcpu,
					       u64 *exit_code)
{
	if (!__populate_fault_info(vcpu))
		return true;

	return false;
}
#define kvm_hyp_handle_iabt_low		kvm_hyp_handle_memory_fault
#define kvm_hyp_handle_watchpt_low	kvm_hyp_handle_memory_fault

/*
 * A PC alignment fault of a PVM guest reports the faulting PC in FAR, which
 * the host may overwrite with faults of its own before handle_exit() reflects
 * the exception, so record it here.
 */
static inline bool kvm_hyp_handle_pc_align(struct kvm_vcpu *vcpu,
					   u64 *exit_code)
{
	if (is_pvm_mode())
		vcpu->arch.fault.far_el2 = read_sysreg_el2(SYS_FAR);

	return false;
}

static inline bool kvm_hyp_handle_dabt_low(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	if (kvm_hyp_handle_memory_fault(vcpu, exit_code))
		return true;

	if (static_branch_unlikely(&vgic_v2_cpuif_trap)) {
		bool valid;

		valid = kvm_vcpu_trap_is_translation_fault(vcpu) &&
			kvm_vcpu_dabt_isvalid(vcpu) &&
			!kvm_vcpu_abt_issea(vcpu) &&
			!kvm_vcpu_abt_iss1tw(vcpu);

		if (valid) {
			int ret = __vgic_v2_perform_cpuif_access(vcpu);

			if (ret == 1)
				return true;

			/* Promote an illegal access to an SError.*/
			if (ret == -1)
				*exit_code = ARM_EXCEPTION_EL1_SERROR;
		}
	}

	return false;
}

typedef bool (*exit_handler_fn)(struct kvm_vcpu *, u64 *);

/*
 * Allow the hypervisor to handle the exit with an exit handler if it has one.
 *
 * Returns true if the hypervisor handled the exit, and control should go back
 * to the guest, or false if it hasn't.
 */
static inline bool kvm_hyp_handle_exit(struct kvm_vcpu *vcpu, u64 *exit_code,
				       const exit_handler_fn *handlers)
{
	exit_handler_fn fn = handlers[kvm_vcpu_trap_get_class(vcpu)];
	if (fn)
		return fn(vcpu, exit_code);

	return false;
}

static inline void synchronize_vcpu_pstate(struct kvm_vcpu *vcpu)
{
	/*
	 * Check for the conditions of Cortex-A510's #2077057. When these occur
	 * SPSR_EL2 can't be trusted, but isn't needed either as it is
	 * unchanged from the value in vcpu_cpsr(vcpu).
	 * Are we single-stepping the guest, and took a PAC exception from the
	 * active-not-pending state?
	 */
	if (cpus_have_final_cap(ARM64_WORKAROUND_2077057)		&&
	    vcpu->guest_debug & KVM_GUESTDBG_SINGLESTEP			&&
	    *vcpu_cpsr(vcpu) & DBG_SPSR_SS				&&
	    ESR_ELx_EC(read_sysreg_el2(SYS_ESR)) == ESR_ELx_EC_PAC)
		kvm_write_guest_pstate(*vcpu_cpsr(vcpu));

	*vcpu_cpsr(vcpu) = kvm_read_guest_pstate(vcpu);
}

/*
 * Return true when we were able to fixup the guest exit and should return to
 * the guest, false when we should restore the host state and return to the
 * main run loop.
 */
static inline bool __fixup_guest_exit(struct kvm_vcpu *vcpu, u64 *exit_code,
				      const exit_handler_fn *handlers)
{
	if (ARM_EXCEPTION_CODE(*exit_code) != ARM_EXCEPTION_IRQ)
		vcpu->arch.fault.esr_el2 = read_sysreg_el2(SYS_ESR);

	if (ARM_SERROR_PENDING(*exit_code) &&
	    ARM_EXCEPTION_CODE(*exit_code) != ARM_EXCEPTION_IRQ) {
		u8 esr_ec = kvm_vcpu_trap_get_class(vcpu);

		/*
		 * HVC and a guest SVC taken at EL1 in PVM leave the PC
		 * past the instruction. Rewind it for replay after SError.
		 * A trapped SMC already points at the instruction itself.
		 */
		if (esr_ec == ESR_ELx_EC_HVC32 || esr_ec == ESR_ELx_EC_HVC64 ||
		    (is_pvm_mode() && esr_ec == ESR_ELx_EC_SVC64 &&
		     ARM_EXCEPTION_IS_TRAP(*exit_code)))
			write_sysreg_el2(read_sysreg_el2(SYS_ELR) - 4, SYS_ELR);
	}

	/*
	 * We're using the raw exception code in order to only process
	 * the trap if no SError is pending. We will come back to the
	 * same PC once the SError has been injected, and replay the
	 * trapping instruction.
	 */
	if (*exit_code != ARM_EXCEPTION_TRAP)
		goto exit;

	/* Check if there's an exit handler and allow it to handle the exit. */
	if (kvm_hyp_handle_exit(vcpu, exit_code, handlers))
		goto guest;
exit:
	/* Return to the host kernel and handle the exit */
	return false;

guest:
	/* Re-enter the guest */
	asm(ALTERNATIVE("nop", "dmb sy", ARM64_WORKAROUND_1508412));
	return true;
}

static __always_inline void __kvm_unexpected_el2_exception(void)
{
	extern char __guest_exit_restore_elr_and_panic[];
	struct kvm_cpu_context *ctxt;
	unsigned long addr, fixup;
	struct kvm_exception_table_entry *entry, *end;
	unsigned long elr = read_sysreg_el2(SYS_ELR);

	entry = &__start___kvm_ex_table;
	end = &__stop___kvm_ex_table;

	while (entry < end) {
		addr = (unsigned long)&entry->insn + entry->insn;
		fixup = (unsigned long)&entry->fixup + entry->fixup;

		if (addr != elr) {
			entry++;
			continue;
		}

		write_sysreg_el2(fixup, SYS_ELR);
		return;
	}

	/* Trigger a panic after restoring the hyp context. */
	ctxt = this_cpu_ptr(&kvm_hyp_ctxt);
	ctxt->sys_regs[ELR_EL2] = elr;

	if (is_pvm_mode()) {
		extern char __pvm_guest_exit_restore_elr_and_panic[];

		/* ERET to the panic path makes the EL1 exception state UNKNOWN. */
		ctxt->sys_regs[SPSR_EL2] = read_sysreg_el2(SYS_SPSR);
		ctxt->sys_regs[ESR_EL2] = read_sysreg_el2(SYS_ESR);
		ctxt->sys_regs[FAR_EL2] = read_sysreg_el2(SYS_FAR);
		write_sysreg_el2(__pvm_guest_exit_restore_elr_and_panic, SYS_ELR);
		return;
	}

	write_sysreg_el2(__guest_exit_restore_elr_and_panic, SYS_ELR);
}

/*
 * The live shadow S1 can lose the guest PC mapping while PVM handles an
 * exit.  The normal host exception table does not serve the PVM vector, so
 * use the KVM exception table for this load and recover through its fixup.
 */
#define __pvm_load_insn(op, addr, insn)                          \
({                                                              \
	int __err = 0;                                          \
	asm volatile(                                           \
	"1: " op " %w[i], [%[a]]\n"                            \
	"   b 3f\n"                                            \
	"2: mov %w[e], %[efault]\n"                           \
	"3:\n"                                                \
	__KVM_EXTABLE(1b, 2b)                                  \
	: [e] "+r" (__err), [i] "+r" (insn)                     \
	: [a] "r" (addr), [efault] "i" (-EFAULT)                \
	: "memory");                                            \
	__err;                                                  \
})

static __always_inline int kvm_pvm_guest_insn_read(u32 *insnp)
{
	u64 elr, spsr, esr, far;
	u32 insn = 0;
	int err;

	/* An intervening data abort overwrites these exit registers. */
	elr = read_sysreg_el2(SYS_ELR);
	spsr = read_sysreg_el2(SYS_SPSR);
	esr = read_sysreg_el2(SYS_ESR);
	far = read_sysreg_el2(SYS_FAR);

	if (elr & BIT(55)) {
		__uaccess_disable_hw_pan();
		err = __pvm_load_insn("ldr", elr, insn);
		__uaccess_enable_hw_pan();
	} else {
		err = __pvm_load_insn("ldtr", elr, insn);
	}

	if (err) {
		write_sysreg_el2(elr, SYS_ELR);
		write_sysreg_el2(spsr, SYS_SPSR);
		write_sysreg_el2(esr, SYS_ESR);
		write_sysreg_el2(far, SYS_FAR);
		*insnp = 0;
		return err;
	}

	*insnp = le32_to_cpu((__force __le32)insn);
	return 0;
}

/*
 * A PVM guest kernel runs at physical EL0, so the privileged system-register
 * accesses it performs on every exception entry and exit trap as EC=UNKNOWN.
 * They are plain reads and writes with no side effects, yet each one would
 * otherwise exit to the host for a full system-register table walk.  Under a
 * timer-tick workload these are the hottest trapped instructions, and the
 * exits alone can keep a vCPU from making progress, to the point where the
 * guest never reports a quiescent state and RCU stalls.  Emulate them in the
 * hypervisor and resume the guest instead.
 *
 * Advance the PC here because fixup_guest_exit() resumes the guest
 * without processing the pending PC increment from kvm_incr_pc().
 */
static bool kvm_pvm_try_fast_sysreg(struct kvm_vcpu *vcpu, u32 insn)
{
	bool is_read = aarch64_insn_is_mrs(insn);
	enum vcpu_sysreg reg;
	u32 sysreg, rt;

	if (!is_read && !aarch64_insn_is_msr_reg(insn))
		return false;

	/* Decode the accessed system register from the instruction. */
	sysreg = (u32)aarch64_insn_decode_immediate(AARCH64_INSN_IMM_16,
						    insn) << 5;
	rt = aarch64_insn_decode_register(AARCH64_INSN_REGTYPE_RT, insn);

	switch (sysreg) {
	case SYS_CurrentEL:
		if (!is_read)
			return false;
		vcpu_set_reg(vcpu, rt, CurrentEL_EL1);
		__kvm_skip_instr(vcpu);
		return true;
	case SYS_SP_EL0:
		/* Backed by gp_regs.sp, which the guest exit path has saved. */
		if (is_read)
			vcpu_set_reg(vcpu, rt, *vcpu_sp(vcpu));
		else
			*vcpu_sp(vcpu) = vcpu_get_reg(vcpu, rt);
		__kvm_skip_instr(vcpu);
		return true;
	case SYS_TPIDRRO_EL0:
		/*
		 * Backed by hardware, since guest userspace reads it directly
		 * at EL0.  Those reads do not trap, so only a guest kernel
		 * write lands here; leave any other access to the host path.
		 */
		if (is_read)
			return false;
		write_sysreg_s(vcpu_get_reg(vcpu, rt), SYS_TPIDRRO_EL0);
		__kvm_skip_instr(vcpu);
		return true;
	case SYS_TPIDR_EL1:
		reg = TPIDR_EL1;
		break;
	case SYS_ELR_EL1:
		reg = ELR_EL1;
		break;
	case SYS_SPSR_EL1:
		reg = SPSR_EL1;
		break;
	case SYS_ESR_EL1:
		reg = ESR_EL1;
		break;
	case SYS_FAR_EL1:
		reg = FAR_EL1;
		break;
	default:
		return false;
	}

	/*
	 * These only ever live in the context, as PVM does not restore the EL1
	 * state to hardware for the guest.
	 */
	if (is_read) {
		vcpu_set_reg(vcpu, rt, ctxt_sys_reg(&vcpu->arch.ctxt, reg));
	} else {
		u64 val = vcpu_get_reg(vcpu, rt);

		if (reg == SPSR_EL1)
			val = pvm_sanitize_pstate(val);
		ctxt_sys_reg(&vcpu->arch.ctxt, reg) = val;
	}

	__kvm_skip_instr(vcpu);
	return true;
}

/* A fast return changes only the EL0 FP/SIMD enable in CPACR_EL1. */
static inline void kvm_pvm_sync_fpen(struct kvm_vcpu *vcpu)
{
	sysreg_clear_set(cpacr_el1, CPACR_EL1_FPEN_EL0EN,
			 pvm_vcpu_fp_enabled(vcpu) ? CPACR_EL1_FPEN_EL0EN : 0);
}

/*
 * The fixup loop resumes the guest without restoring its system registers.
 * Update the live return state as well as the virtual PC and PSTATE, then
 * adjust FP/SIMD access for the new virtual mode.
 */
static inline void kvm_pvm_hyp_set_pc_pstate(struct kvm_vcpu *vcpu,
					     u64 pc, u64 pstate)
{
	*vcpu_pc(vcpu) = pc;
	*vcpu_cpsr(vcpu) = pstate;

	write_sysreg_el2(pc, SYS_ELR);
	kvm_write_guest_pstate(pstate);
	kvm_pvm_sync_fpen(vcpu);
}

static inline bool kvm_pvm_try_fast_eret(struct kvm_vcpu *vcpu)
{
	u64 spsr = ctxt_sys_reg(&vcpu->arch.ctxt, SPSR_EL1);

	/* Leave exception delivery to kvm_pvm_emulate_eret(). */
	if ((spsr & PSR_IL_BIT) || pvm_eret_target(spsr) != PVM_ERET_LEGAL)
		return false;

	/* The host must check pending interrupts before resuming the guest. */
	if (pvm_vcpu_irq_queued(vcpu) || (*vcpu_hcr(vcpu) & HCR_EL2_VSE))
		return false;

	kvm_pvm_hyp_set_pc_pstate(vcpu, pvm_eret_pc(&vcpu->arch.ctxt), spsr);
	return true;
}

static inline bool kvm_hyp_handle_unknown(struct kvm_vcpu *vcpu,
					  u64 *exit_code)
{
	u32 insn;

	if (!is_pvm_mode())
		return false;

	vcpu->arch.trapped_insn_valid = false;

	/*
	 * Only the guest kernel's privileged instructions are emulated here;
	 * those of its userspace are UNDEFINED at EL0, which the host delivers.
	 */
	if (!vcpu_mode_priv(vcpu))
		return false;

	/* A failed read leaves EC=UNKNOWN. */
	if (kvm_pvm_guest_insn_read(&insn))
		return false;

	/* Absorb the hot exception entry and exit system registers. */
	if (kvm_pvm_try_fast_sysreg(vcpu, insn))
		return true;

	if (aarch64_insn_is_eret(insn) && kvm_pvm_try_fast_eret(vcpu))
		return true;

	/* Hand the opcode to the host without reading guest memory again. */
	vcpu->arch.trapped_insn = insn;
	vcpu->arch.trapped_insn_valid = true;

	return false;
}

/*
 * An SVC from a PVM guest, typically from its userspace, is the inverse of the
 * emulated ERET: it moves the guest to virtual EL1 and delivers a synchronous
 * exception to the guest kernel.  Together with ERET it accounts for most
 * guest exits under load, so deliver it in the hypervisor as well.
 *
 * Deliver the exception here because __kvm_adjust_pc() runs outside the
 * fixup_guest_exit() loop. Use the hardware return address, which already
 * points past the SVC, because the vCPU context PC has not been updated.
 * synchronize_vcpu_pstate() has already saved the trapped PSTATE.
 */
static inline bool kvm_hyp_handle_svc(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	struct kvm_cpu_context *ctxt = &vcpu->arch.ctxt;
	u64 old, mode;

	if (!is_pvm_mode())
		return false;

	old = *vcpu_cpsr(vcpu);
	mode = old & (PSR_MODE_MASK | PSR_MODE32_BIT);

	ctxt_sys_reg(ctxt, ELR_EL1) = read_sysreg_el2(SYS_ELR);
	ctxt_sys_reg(ctxt, SPSR_EL1) = old;
	ctxt_sys_reg(ctxt, ESR_EL1) = kvm_vcpu_get_esr(vcpu);

	kvm_pvm_hyp_set_pc_pstate(vcpu,
		ctxt_sys_reg(ctxt, VBAR_EL1) + except_type_sync +
		kvm_exception64_offset(mode, PSR_MODE_EL1h),
		kvm_exception64_pstate(vcpu, old, ctxt_sys_reg(ctxt, SCTLR_EL1),
				       PSR_MODE_EL1h));
	return true;
}

#endif /* __ARM64_KVM_HYP_SWITCH_H__ */
