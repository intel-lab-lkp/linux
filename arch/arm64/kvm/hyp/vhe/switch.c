// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2015 - ARM Ltd
 * Author: Marc Zyngier <marc.zyngier@arm.com>
 */

#include <hyp/switch.h>
#include <hyp/sysreg-sr.h>

#include <linux/arm-smccc.h>
#include <linux/kvm_host.h>
#include <linux/types.h>
#include <linux/jump_label.h>
#include <linux/percpu.h>
#include <uapi/linux/psci.h>

#include <kvm/arm_psci.h>

#include <asm/barrier.h>
#include <asm/cpufeature.h>
#include <asm/kprobes.h>
#include <asm/kvm_asm.h>
#include <asm/kvm_emulate.h>
#include <asm/kvm_hyp.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_ptrauth.h>
#include <asm/kvm_pvm.h>
#include <asm/mmu_context.h>
#include <asm/fpsimd.h>
#include <asm/debug-monitors.h>
#include <asm/processor.h>
#include <asm/thread_info.h>
#include <asm/vectors.h>

#include "../../pvm/mmu.h"

/* VHE specific context */
DEFINE_PER_CPU(struct kvm_host_data, kvm_host_data);
DEFINE_PER_CPU(struct kvm_cpu_context, kvm_hyp_ctxt);
DEFINE_PER_CPU(unsigned long, kvm_hyp_vector);

/*
 * Controls shared by both guest modes. Keep the host's EL1 controls
 * unless overridden below, as the host handles exits under the same SCTLR.
 * In particular, EE controls host data accesses and translation table walks.
 */
#define PVM_SCTLR_GUEST_MASK	(SCTLR_EL1_TWEDEn | SCTLR_EL1_TWEDEL_MASK | \
				 SCTLR_EL1_nAA)

/*
 * SCTLR_EL1 bits forced on for the guest run:
 *  M:           PVM has no stage 2, so stage 1 is the only translation
 *               between the guest and host memory.
 *  C, I:        the host maps guest memory cacheable; keep the guest's
 *               accesses cacheable as well, so the attributes never mismatch.
 */
#define PVM_SCTLR_SET		(SCTLR_EL1_M | SCTLR_EL1_C | SCTLR_EL1_I)

/*
 * SCTLR_EL1 bits forced off for the guest run:
 *  A:           PVM only supports guests with alignment checking disabled.
 *  E0E:         PVM supports only little-endian guests.
 *  ATA0, TCF0:  Both guest modes run at EL0. PVM does not expose MTE or
 *               switch the host's tag generation state.
 *  UCT:         trap EL0 reads of CTR_EL0, so the guest sees the VM's value.
 *  nTWI, nTWE:  trap WFI so KVM can block the vCPU and WFE so it can
 *               yield to another vCPU.
 *  SPAN:        set PSTATE.PAN on exception entry to EL1, where the host
 *               handles guest exits, so the host does not reach
 *               EL0-accessible guest memory by accident.
 *  UMA:         trap DAIF accesses so KVM can emulate them against the
 *               guest kernel's virtual PSTATE.
 *  EnTP2:       trap TPIDR2_EL0; PVM does not preserve SME thread state.
 *  EnIA, EnIB, EnDA, EnDB:
 *               PVM does not switch the address authentication keys, so the
 *               guest would sign and authenticate with the host's keys.
 *  MSCEn, EnRCTX, EnFPM:
 *               Keep MOPS, context restriction instructions and FPMR
 *               inaccessible to the guest at physical EL0.
 *  EnALS, EnASR, EnAS0:
 *               Trap all LS64 instructions at EL0. PVM hides LS64 and
 *               does not switch ACCDATA_EL1, which ST64BV0 uses.
 */
#define PVM_SCTLR_CLEAR		(SCTLR_ELx_A | SCTLR_EL1_E0E | SCTLR_EL1_UCT | \
				 SCTLR_EL1_ATA0 | SCTLR_EL1_TCF0_MASK | \
				 SCTLR_EL1_nTWI | SCTLR_EL1_nTWE | \
				 SCTLR_EL1_SPAN | SCTLR_EL1_UMA | \
				 SCTLR_ELx_ENTP2 | SCTLR_EL1_EnIA | \
				 SCTLR_EL1_EnIB | SCTLR_EL1_EnDA | \
				 SCTLR_EL1_EnDB | SCTLR_EL1_EnALS | \
				 SCTLR_EL1_EnASR | SCTLR_EL1_EnAS0 | \
				 SCTLR_EL1_MSCEn | SCTLR_EL1_EnRCTX | \
				 SCTLR_EL1_EnFPM)

/*
 * The guest-run TCR_EL1 describes the page tables installed for the run,
 * which the host side builds, not the guest's own: it is the host's value,
 * with the shadow input size and virtual EL0 access controls projected.
 * TCR2_EL1, PIR_EL1 and PIRE0_EL1 also describe the installed page tables, so
 * they are not switched at all and keep the host's value. Hosts with S1PIE
 * are rejected because shadow leaves use the classic AP permission encoding.
 *
 * TCR_TBI1 is deliberately not part of this mask.  The run TCR also governs
 * host EL1 accesses taken before the translation registers are restored: the
 * entry/exit assembly, the current-EL vectors and the C code they call.
 * KASAN_SW_TAGS and MTE hosts carry tags in ordinary kernel pointers, which
 * rely on the host's TBI1.  Clearing it for a guest with TBI1=0 would make
 * those pointers non-canonical.  Keeping the host bit preserves valid guest
 * kernel addresses, but it also ignores the top byte of non-canonical ones:
 * such an address could hit an existing shadow mapping instead of taking the
 * address-size fault the guest expects.  A guest that requires TBI1=0 is
 * therefore rejected when its MMU is enabled, and a guest that sets TBI1 is
 * only added to, never subtracted from, the host value below.
 *
 * PVM hides PAuth from the guest, so TBI applies to both instruction and
 * data addresses. Clear host TBID bits for the run; the host entry/exit
 * code uses canonical instruction addresses. Restore the saved host TCR
 * when leaving the run loop.
 */
#define PVM_TCR_GUEST_MASK	(TCR_TBI0 | TCR_E0PD0 | TCR_E0PD1)

/* PVM does not switch SVE or SME state. */
#define PVM_CPACR_FLAGS		(CPACR_EL1_ZEN_EL0EN | CPACR_EL1_SMEN_EL0EN)

/*
 * Only EVNTI, EVNTDIR and EVNTEN drive the guest event stream. Keep
 * all EL0 timer and counter accesses trapped for software emulation.
 */
#define PVM_CNTKCTL_EVT_MASK	GENMASK_ULL(7, 2)

/*
 * HCR_EL2 bits that the NV guest can freely change (no RES0/RES1
 * semantics, irrespective of the configuration), but that cannot be
 * applied to the actual HW as things would otherwise break badly.
 *
 * - TGE: we want the guest to use EL1, which is incompatible with
 *   this bit being set
 *
 * - API/APK: they are already accounted for by vcpu_load(), and can
 *   only take effect across a load/put cycle (such as ERET)
 *
 * - FIEN: no way we let a guest have access to the RAS "Common Fault
 *   Injection" thing, whatever that does
 */
#define NV_HCR_GUEST_EXCLUDE	(HCR_EL2_TGE | HCR_EL2_API | HCR_EL2_APK | HCR_EL2_FIEN)

static u64 __compute_hcr(struct kvm_vcpu *vcpu)
{
	u64 guest_hcr, hcr = vcpu->arch.hcr_el2;

	if (!vcpu_has_nv(vcpu))
		return hcr;

	/*
	 * We rely on the invariant that a vcpu entered from HYP
	 * context must also exit in the same context, as only an ERET
	 * instruction can kick us out of it, and we obviously trap
	 * that sucker. PSTATE.M will get fixed-up on exit.
	 */
	if (is_hyp_ctxt(vcpu)) {
		host_data_set_flag(VCPU_IN_HYP_CONTEXT);

		hcr |= HCR_EL2_NV | HCR_EL2_NV2 | HCR_EL2_AT | HCR_EL2_TTLB;

		if (!vcpu_el2_e2h_is_set(vcpu))
			hcr |= HCR_EL2_NV1;

		/* Publish the guest's view of HCR_EL2 to the HW */
		if (cpus_have_final_cap(ARM64_HAS_NV3) && vcpu_el2_e2h_is_set(vcpu))
			write_sysreg_s(__vcpu_sys_reg(vcpu, HCR_EL2), SYS_NVHCR_EL2);
		else
			__vcpu_assign_sys_reg(vcpu, NVHCR_EL2, __vcpu_sys_reg(vcpu, HCR_EL2));

		/*
		 * Nothing in HCR_EL2 should impact running in hypervisor
		 * context, apart from bits we have defined as RESx (E2H,
		 * HCD and co), or that cannot be set directly (the EXCLUDE
		 * bits). Given that we OR the guest's view with the host's,
		 * we can use the 0 value as the starting point, and only
		 * use the config-driven RES1 bits.
		 */
		guest_hcr = kvm_vcpu_apply_reg_masks(vcpu, HCR_EL2, 0);

		write_sysreg_s(vcpu->arch.ctxt.vncr_array, SYS_VNCR_EL2);
	} else {
		host_data_clear_flag(VCPU_IN_HYP_CONTEXT);

		guest_hcr = __vcpu_sys_reg(vcpu, HCR_EL2);
		if (guest_hcr & HCR_EL2_NV) {
			u64 va = __fix_to_virt(vncr_fixmap(smp_processor_id()));

			/* Inherit the low bits from the actual register */
			va |= __vcpu_sys_reg(vcpu, VNCR_EL2) & GENMASK(PAGE_SHIFT - 1, 0);
			write_sysreg_s(va, SYS_VNCR_EL2);

			/* Force NV2 in case the guest is forgetful... */
			guest_hcr |= HCR_EL2_NV2;
		}

		/*
		 * Exclude the guest's TWED configuration if it hasn't set TWE
		 * to avoid potentially delaying traps for the host.
		 */
		if (!(guest_hcr & HCR_EL2_TWE))
			guest_hcr &= ~(HCR_EL2_TWEDEn | HCR_EL2_TWEDEL);
	}

	BUG_ON(host_data_test_flag(VCPU_IN_HYP_CONTEXT) &&
	       host_data_test_flag(L1_VNCR_MAPPED));

	return hcr | (guest_hcr & ~NV_HCR_GUEST_EXCLUDE);
}

static void __activate_traps(struct kvm_vcpu *vcpu)
{
	u64 val;

	if (is_pvm_mode()) {
		u64 cntkctl;

		cntkctl = __vcpu_sys_reg(vcpu, CNTKCTL_EL1);
		write_sysreg_el2(cntkctl & PVM_CNTKCTL_EVT_MASK, SYS_CNTKCTL);

		write_sysreg(__this_cpu_read(kvm_hyp_vector), vbar_el1);
		return;
	}

	___activate_traps(vcpu, __compute_hcr(vcpu));

	if (has_cntpoff()) {
		struct timer_map map;

		get_timer_map(vcpu, &map);

		/*
		 * We're entrering the guest. Reload the correct
		 * values from memory now that TGE is clear.
		 */
		if (map.direct_ptimer == vcpu_ptimer(vcpu))
			val = __vcpu_sys_reg(vcpu, CNTP_CVAL_EL0);
		if (map.direct_ptimer == vcpu_hptimer(vcpu))
			val = __vcpu_sys_reg(vcpu, CNTHP_CVAL_EL2);

		if (map.direct_ptimer) {
			write_sysreg_el0(val, SYS_CNTP_CVAL);
			isb();
		}
	}

	__activate_cptr_traps(vcpu);

	write_sysreg(__this_cpu_read(kvm_hyp_vector), vbar_el1);
}
NOKPROBE_SYMBOL(__activate_traps);

static void __deactivate_traps(struct kvm_vcpu *vcpu)
{
	const char *host_vectors = vectors;

	if (is_pvm_mode()) {
		if (!arm64_kernel_unmapped_at_el0())
			host_vectors = __this_cpu_read(this_cpu_vector);
		write_sysreg(host_vectors, vbar_el1);
		return;
	}

	___deactivate_traps(vcpu);

	write_sysreg_hcr(HCR_HOST_VHE_FLAGS);

	if (has_cntpoff()) {
		struct timer_map map;
		u64 val, offset;

		get_timer_map(vcpu, &map);

		/*
		 * We're exiting the guest. Save the latest CVAL value
		 * to memory and apply the offset now that TGE is set.
		 */
		val = read_sysreg_el0(SYS_CNTP_CVAL);
		if (map.direct_ptimer == vcpu_ptimer(vcpu))
			__vcpu_assign_sys_reg(vcpu, CNTP_CVAL_EL0, val);
		if (map.direct_ptimer == vcpu_hptimer(vcpu))
			__vcpu_assign_sys_reg(vcpu, CNTHP_CVAL_EL2, val);

		offset = read_sysreg_s(SYS_CNTPOFF_EL2);

		if (map.direct_ptimer && offset) {
			val = timer_apply_offset(val, offset, arch_timer_read_cntpct_el0());
			write_sysreg_el0(val, SYS_CNTP_CVAL);
			isb();
		}
	}

	/*
	 * ARM errata 1165522 and 1530923 require the actual execution of the
	 * above before we can switch to the EL2/EL0 translation regime used by
	 * the host.
	 */
	asm(ALTERNATIVE("nop", "isb", ARM64_WORKAROUND_SPECULATIVE_AT));

	__deactivate_cptr_traps(vcpu);

	if (!arm64_kernel_unmapped_at_el0())
		host_vectors = __this_cpu_read(this_cpu_vector);
	write_sysreg(host_vectors, vbar_el1);
}
NOKPROBE_SYMBOL(__deactivate_traps);

/*
 * Disable IRQs in __vcpu_{load,put}_{activate,deactivate}_traps() to
 * prevent a race condition between context switching of PMUSERENR_EL0
 * in __{activate,deactivate}_traps_common() and IPIs that attempts to
 * update PMUSERENR_EL0. See also kvm_set_pmuserenr().
 */
static void __vcpu_load_activate_traps(struct kvm_vcpu *vcpu)
{
	unsigned long flags;

	local_irq_save(flags);
	__activate_traps_common(vcpu);
	local_irq_restore(flags);
}

static void __vcpu_put_deactivate_traps(struct kvm_vcpu *vcpu)
{
	unsigned long flags;

	local_irq_save(flags);
	__deactivate_traps_common(vcpu);
	local_irq_restore(flags);
}

void kvm_vcpu_load_vhe(struct kvm_vcpu *vcpu)
{
	host_data_ptr(host_ctxt)->__hyp_running_vcpu = vcpu;

	__vcpu_load_switch_sysregs(vcpu);
	__vcpu_load_activate_traps(vcpu);
	__load_stage2(vcpu->arch.hw_mmu);
}

void kvm_vcpu_put_vhe(struct kvm_vcpu *vcpu)
{
	__vcpu_put_deactivate_traps(vcpu);
	__vcpu_put_switch_sysregs(vcpu);

	host_data_ptr(host_ctxt)->__hyp_running_vcpu = NULL;
}

/*
 * The host runs at EL1, so only switch the EL0 thread IDs here.
 * Leave SYSREGS_ON_CPU clear to keep guest EL1 accesses in memory.
 */
void kvm_vcpu_load_pvm(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *host_ctxt = host_data_ptr(host_ctxt);

	host_ctxt->__hyp_running_vcpu = vcpu;

	__sysreg_save_user_state(host_ctxt);
	__sysreg_restore_user_state(&vcpu->arch.ctxt);
}

void kvm_vcpu_put_pvm(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *host_ctxt = host_data_ptr(host_ctxt);

	__sysreg_save_user_state(&vcpu->arch.ctxt);
	__sysreg_restore_user_state(host_ctxt);

	host_ctxt->__hyp_running_vcpu = NULL;
}

static u64 compute_emulated_cntx_ctl_el0(struct kvm_vcpu *vcpu,
					 enum vcpu_sysreg reg)
{
	unsigned long ctl;
	u64 cval, cnt;
	bool stat;

	switch (reg) {
	case CNTP_CTL_EL0:
		cval = __vcpu_sys_reg(vcpu, CNTP_CVAL_EL0);
		ctl  = __vcpu_sys_reg(vcpu, CNTP_CTL_EL0);
		cnt  = compute_counter_value(vcpu_ptimer(vcpu));
		break;
	case CNTV_CTL_EL0:
		cval = __vcpu_sys_reg(vcpu, CNTV_CVAL_EL0);
		ctl  = __vcpu_sys_reg(vcpu, CNTV_CTL_EL0);
		cnt  = compute_counter_value(vcpu_vtimer(vcpu));
		break;
	default:
		BUG();
	}

	stat = cval <= cnt;
	__assign_bit(__ffs(ARCH_TIMER_CTRL_IT_STAT), &ctl, stat);

	return ctl;
}

static bool kvm_hyp_handle_timer(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u64 esr, val;

	/*
	 * Having FEAT_ECV allows for a better quality of timer emulation.
	 * However, this comes at a huge cost in terms of traps. Try and
	 * satisfy the reads from guest's hypervisor context without
	 * returning to the kernel if we can.
	 */
	if (!is_hyp_ctxt(vcpu))
		return false;

	esr = kvm_vcpu_get_esr(vcpu);
	if ((esr & ESR_ELx_SYS64_ISS_DIR_MASK) != ESR_ELx_SYS64_ISS_DIR_READ)
		return false;

	switch (esr_sys64_to_sysreg(esr)) {
	case SYS_CNTP_CTL_EL02:
		val = compute_emulated_cntx_ctl_el0(vcpu, CNTP_CTL_EL0);
		break;
	case SYS_CNTP_CTL_EL0:
		if (vcpu_el2_e2h_is_set(vcpu))
			val = read_sysreg_el0(SYS_CNTP_CTL);
		else
			val = compute_emulated_cntx_ctl_el0(vcpu, CNTP_CTL_EL0);
		break;
	case SYS_CNTP_CVAL_EL02:
		val = __vcpu_sys_reg(vcpu, CNTP_CVAL_EL0);
		break;
	case SYS_CNTP_CVAL_EL0:
		if (vcpu_el2_e2h_is_set(vcpu)) {
			if (!has_cntpoff() && timer_get_offset(vcpu_hptimer(vcpu)))
				val = __vcpu_sys_reg(vcpu, CNTHP_CVAL_EL2);
			else
				val = read_sysreg_el0(SYS_CNTP_CVAL);
		} else {
			val = __vcpu_sys_reg(vcpu, CNTP_CVAL_EL0);
		}
		break;
	case SYS_CNTPCT_EL0:
	case SYS_CNTPCTSS_EL0:
		val = compute_counter_value(vcpu_hptimer(vcpu));
		break;
	case SYS_CNTV_CTL_EL02:
		val = compute_emulated_cntx_ctl_el0(vcpu, CNTV_CTL_EL0);
		break;
	case SYS_CNTV_CTL_EL0:
		if (vcpu_el2_e2h_is_set(vcpu))
			val = read_sysreg_el0(SYS_CNTV_CTL);
		else
			val = compute_emulated_cntx_ctl_el0(vcpu, CNTV_CTL_EL0);
		break;
	case SYS_CNTV_CVAL_EL02:
		val = __vcpu_sys_reg(vcpu, CNTV_CVAL_EL0);
		break;
	case SYS_CNTV_CVAL_EL0:
		if (vcpu_el2_e2h_is_set(vcpu)) {
			if (has_broken_cntvoff() && timer_get_offset(vcpu_hvtimer(vcpu)))
				val = __vcpu_sys_reg(vcpu, CNTHV_CVAL_EL2);
			else
				val = read_sysreg_el0(SYS_CNTV_CVAL);
		} else {
			val = __vcpu_sys_reg(vcpu, CNTV_CVAL_EL0);
		}
		break;
	case SYS_CNTVCT_EL0:
	case SYS_CNTVCTSS_EL0:
		val = compute_counter_value(vcpu_hvtimer(vcpu));
		break;
	default:
		return false;
	}

	vcpu_set_reg(vcpu, kvm_vcpu_sys_get_rt(vcpu), val);
	__kvm_skip_instr(vcpu);

	return true;
}

static bool kvm_hyp_handle_eret(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u64 esr = kvm_vcpu_get_esr(vcpu);
	u64 spsr, elr, mode;

	/* With NV3, the fast path is handled in HW */
	if (cpus_have_final_cap(ARM64_HAS_NV3) && vcpu_el2_e2h_is_set(vcpu))
		return false;

	/*
	 * Going through the whole put/load motions is a waste of time
	 * if this is a VHE guest hypervisor returning to its own
	 * userspace, or the hypervisor performing a local exception
	 * return. No need to save/restore registers, no need to
	 * switch S2 MMU. Just do the canonical ERET unless we are in
	 * nested context.
	 *
	 * Note that this is made possible because KVM itself never traps
	 * ERET when running an L2. The consequence is that any ERET trap is
	 * the result of HCR_EL2 or HFGITR_EL2 programming by L1 for its own
	 * guest, and the exception must be forwarded to L1.
	 */
	if (is_nested_ctxt(vcpu))
		return false;

	spsr = read_sysreg_el1(SYS_SPSR);
	mode = spsr & (PSR_MODE_MASK | PSR_MODE32_BIT);

	switch (mode) {
	case PSR_MODE_EL0t:
		if (!(vcpu_el2_e2h_is_set(vcpu) && vcpu_el2_tge_is_set(vcpu)))
			return false;
		break;
	case PSR_MODE_EL2t:
		mode = PSR_MODE_EL1t;
		break;
	case PSR_MODE_EL2h:
		mode = PSR_MODE_EL1h;
		break;
	default:
		return false;
	}

	/* If ERETAx fails, take the slow path */
	if (esr_iss_is_eretax(esr)) {
		if (!(vcpu_has_ptrauth(vcpu) && kvm_auth_eretax(vcpu, &elr)))
			return false;
	} else {
		elr = read_sysreg_el1(SYS_ELR);
	}

	spsr = (spsr & ~(PSR_MODE_MASK | PSR_MODE32_BIT)) | mode;

	write_sysreg_el2(spsr, SYS_SPSR);
	write_sysreg_el2(elr, SYS_ELR);

	return true;
}

static bool kvm_hyp_handle_tlbi_el2(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	int ret = -EINVAL;
	u32 instr;
	u64 val;

	/*
	 * Ideally, we would never trap on EL2 S1 TLB invalidations using
	 * the EL1 instructions when the guest's HCR_EL2.{E2H,TGE}=={1,1}.
	 * But "thanks" to FEAT_NV2, we don't trap writes to HCR_EL2,
	 * meaning that we can't track changes to the virtual TGE bit. So we
	 * have to leave HCR_EL2.TTLB set on the host. Oopsie...
	 *
	 * Try and handle these invalidation as quickly as possible, without
	 * fully exiting. Note that we don't need to consider any forwarding
	 * here, as having E2H+TGE set is the very definition of being
	 * InHost.
	 *
	 * For the lesser hypervisors out there that have failed to get on
	 * with the VHE program, we can also handle the nVHE style of EL2
	 * invalidation.
	 */
	if (!(is_hyp_ctxt(vcpu)))
		return false;

	instr = esr_sys64_to_sysreg(kvm_vcpu_get_esr(vcpu));
	val = vcpu_get_reg(vcpu, kvm_vcpu_sys_get_rt(vcpu));

	if ((kvm_supported_tlbi_s1e1_op(vcpu, instr) &&
	     vcpu_el2_e2h_is_set(vcpu) && vcpu_el2_tge_is_set(vcpu)) ||
	    kvm_supported_tlbi_s1e2_op (vcpu, instr))
		ret = __kvm_tlbi_s1e2(NULL, val, instr);

	if (ret)
		return false;

	/*
	 * If we have to check for any VNCR TLB being invalidated, go back
	 * to the slow path for further processing.
	 *
	 * The synchronisation betweem TLBI and walk is provided by the
	 * speculative increment of the TLB counter on walk, and the
	 * invalidation counter. Yes, this is fiddly.
	 */
	if (vcpu_el2_e2h_is_set(vcpu) && vcpu_el2_tge_is_set(vcpu) &&
	    atomic_read(&vcpu->kvm->arch.vncr_tlb_count))
		return false;

	__kvm_skip_instr(vcpu);

	return true;
}

static bool kvm_hyp_handle_cpacr_el1(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u64 esr = kvm_vcpu_get_esr(vcpu);
	int rt;

	if (cpus_have_final_cap(ARM64_HAS_NV2P1))
		return false;

	if (!is_hyp_ctxt(vcpu) || esr_sys64_to_sysreg(esr) != SYS_CPACR_EL1)
		return false;

	rt = kvm_vcpu_sys_get_rt(vcpu);

	if ((esr & ESR_ELx_SYS64_ISS_DIR_MASK) == ESR_ELx_SYS64_ISS_DIR_READ) {
		vcpu_set_reg(vcpu, rt, __vcpu_sys_reg(vcpu, CPTR_EL2));
	} else {
		vcpu_write_sys_reg(vcpu, vcpu_get_reg(vcpu, rt), CPTR_EL2);
		__activate_cptr_traps(vcpu);
	}

	__kvm_skip_instr(vcpu);

	return true;
}

static bool kvm_hyp_handle_zcr_el2(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u32 sysreg = esr_sys64_to_sysreg(kvm_vcpu_get_esr(vcpu));

	if (!vcpu_has_nv(vcpu))
		return false;

	if (sysreg != SYS_ZCR_EL2)
		return false;

	if (guest_owns_fp_regs())
		return false;

	/*
	 * ZCR_EL2 traps are handled in the slow path, with the expectation
	 * that the guest's FP context has already been loaded onto the CPU.
	 *
	 * Load the guest's FP context and unconditionally forward to the
	 * slow path for handling (i.e. return false).
	 */
	kvm_hyp_handle_fpsimd(vcpu, exit_code);
	return false;
}

static bool kvm_hyp_handle_sysreg_vhe(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	if (kvm_hyp_handle_tlbi_el2(vcpu, exit_code))
		return true;

	if (kvm_hyp_handle_timer(vcpu, exit_code))
		return true;

	if (kvm_hyp_handle_cpacr_el1(vcpu, exit_code))
		return true;

	if (kvm_hyp_handle_zcr_el2(vcpu, exit_code))
		return true;

	return kvm_hyp_handle_sysreg(vcpu, exit_code);
}

static bool kvm_hyp_handle_impdef(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	u64 iss;

	if (!cpus_have_final_cap(ARM64_WORKAROUND_PMUV3_IMPDEF_TRAPS))
		return false;

	/*
	 * Compute a synthetic ESR for a sysreg trap. Conveniently, AFSR1_EL2
	 * is populated with a correct ISS for a sysreg trap. These fruity
	 * parts are 64bit only, so unconditionally set IL.
	 */
	iss = ESR_ELx_ISS(read_sysreg_s(SYS_AFSR1_EL2));
	vcpu->arch.fault.esr_el2 = FIELD_PREP(ESR_ELx_EC_MASK, ESR_ELx_EC_SYS64) |
				   FIELD_PREP(ESR_ELx_ISS_MASK, iss) |
				   ESR_ELx_IL;
	return false;
}

static const exit_handler_fn hyp_exit_handlers[] = {
	[0 ... ESR_ELx_EC_MAX]		= NULL,
	[ESR_ELx_EC_UNKNOWN]		= kvm_hyp_handle_unknown,
	[ESR_ELx_EC_SVC64]		= kvm_hyp_handle_svc,
	[ESR_ELx_EC_PC_ALIGN]		= kvm_hyp_handle_pc_align,
	[ESR_ELx_EC_CP15_32]		= kvm_hyp_handle_cp15_32,
	[ESR_ELx_EC_SYS64]		= kvm_hyp_handle_sysreg_vhe,
	[ESR_ELx_EC_SVE]		= kvm_hyp_handle_fpsimd,
	[ESR_ELx_EC_FP_ASIMD]		= kvm_hyp_handle_fpsimd,
	[ESR_ELx_EC_IABT_LOW]		= kvm_hyp_handle_iabt_low,
	[ESR_ELx_EC_DABT_LOW]		= kvm_hyp_handle_dabt_low,
	[ESR_ELx_EC_WATCHPT_LOW]	= kvm_hyp_handle_watchpt_low,
	[ESR_ELx_EC_ERET]		= kvm_hyp_handle_eret,
	[ESR_ELx_EC_MOPS]		= kvm_hyp_handle_mops,

	/* Apple shenanigans */
	[0x3F]				= kvm_hyp_handle_impdef,
};

static void fixup_nv_guest_exit(struct kvm_vcpu *vcpu)
{
	/*
	 * If we were in HYP context on entry, adjust the PSTATE view
	 * so that the usual helpers work correctly. This enforces our
	 * invariant that the guest's HYP context status is preserved
	 * across a run.
	 */
	if (unlikely(host_data_test_flag(VCPU_IN_HYP_CONTEXT))) {
		u64 mode = *vcpu_cpsr(vcpu) & (PSR_MODE_MASK | PSR_MODE32_BIT);
		u64 hcr;

		switch (mode) {
		case PSR_MODE_EL1t:
			mode = PSR_MODE_EL2t;
			break;
		case PSR_MODE_EL1h:
			mode = PSR_MODE_EL2h;
			break;
		}

		*vcpu_cpsr(vcpu) &= ~(PSR_MODE_MASK | PSR_MODE32_BIT);
		*vcpu_cpsr(vcpu) |= mode;

		/* Publish the latest HCR_EL2 to the emulation */
		hcr = (cpus_have_final_cap(ARM64_HAS_NV3) &&
		       vcpu_el2_e2h_is_set(vcpu)) ?
			read_sysreg_s(SYS_NVHCR_EL2) :
			__vcpu_sys_reg(vcpu, NVHCR_EL2);

		__vcpu_assign_sys_reg(vcpu, HCR_EL2, hcr);
	}

	/* Apply extreme paranoia! */
	BUG_ON(!!host_data_test_flag(VCPU_IN_HYP_CONTEXT) != is_hyp_ctxt(vcpu));
}

static bool fixup_guest_exit(struct kvm_vcpu *vcpu, u64 *exit_code)
{
	synchronize_vcpu_pstate(vcpu);

	if (vcpu_has_nv(vcpu))
		fixup_nv_guest_exit(vcpu);

	return __fixup_guest_exit(vcpu, exit_code, hyp_exit_handlers);
}

/* Keep both TCR switches within the caller's PAC frame. */
static __always_inline void __pvm_load_stage1(struct kvm_vcpu *vcpu,
					      struct kvm_cpu_context *host_ctxt)
{
	struct kvm_pvm_mmu *shadow = vcpu->arch.suser_mmu;
	struct kvm_pvm_mmu *kernel = vcpu->arch.skern_mmu;
	struct kvm_s2_mmu *mmu = shadow ? &shadow->mmu : vcpu->arch.hw_mmu;
	bool mmu_enabled = kvm_pvm_vcpu_mmu_enabled(vcpu);
	u64 guest_tcr = mmu_enabled ? ctxt_sys_reg(&vcpu->arch.ctxt, TCR_EL1) : 0;
	u64 empty_ttbr0 = phys_to_ttbr(__pa_symbol(reserved_pg_dir));
	u64 ttbr0 = phys_to_ttbr(mmu->pgd_phys);
	u64 ttbr1 = phys_to_ttbr(kernel ? kernel->kern_pgd_phys : vcpu->kvm->arch.kern_pgd_phys);
	u64 tcr = ctxt_sys_reg(host_ctxt, TCR_EL1);
	u16 asid = shadow ? shadow->shadow_asid : vcpu->kvm->arch.identity_shadow_asid;

	/* Host mappings require table permissions while the guest runs. */
	tcr &= ~(TCR_T0SZ_MASK | PVM_TCR_GUEST_MASK | TCR_HPD1 |
		 TCR_TBID0 | TCR_TBID1);
	tcr |= FIELD_PREP(TCR_T0SZ_MASK, 64 - mmu->pgt->ia_bits);
	tcr |= guest_tcr & (TCR_TBI0 | TCR_TBI1);
	tcr |= TCR_A1 | TCR_ASID16;
	if (!vcpu_mode_priv(vcpu)) {
		tcr |= guest_tcr & TCR_E0PD0;
		tcr |= TCR_E0PD1;
	}

	/* Unsupported T0SZ must fault on access, not reuse MMU-off mappings. */
	if (mmu_enabled && !shadow)
		ttbr0 = empty_ttbr0;

	/* Keep TTBR0 empty until the table layout is synchronized. */
	cpu_set_reserved_ttbr0();
	local_flush_tlb_all();
	write_sysreg_el2(ttbr1 | FIELD_PREP(TTBRx_EL1_ASID, asid), SYS_TTBR1);
	isb();
	write_sysreg_el2(tcr, SYS_TCR);
	isb();
	/* Remove host global entries before the restricted root is used. */
	local_flush_tlb_all();
	write_sysreg_el2(ttbr0, SYS_TTBR0);
	isb();
}

static u64 __pvm_prepare_sctlr(struct kvm_vcpu *vcpu,
			       struct kvm_cpu_context *host_ctxt)
{
	u64 host = ctxt_sys_reg(host_ctxt, SCTLR_EL1);
	u64 guest = ctxt_sys_reg(&vcpu->arch.ctxt, SCTLR_EL1);
	u64 sctlr;

	if (!kvm_has_feat(vcpu->kvm, ID_AA64MMFR2_EL1, AT, IMP))
		guest &= ~SCTLR_EL1_nAA;

	sctlr = (host & ~PVM_SCTLR_GUEST_MASK) | (guest & PVM_SCTLR_GUEST_MASK);
	return (sctlr | PVM_SCTLR_SET) & ~PVM_SCTLR_CLEAR;
}

/*
 * Hyp fixups can change the virtual EL without leaving the run loop.
 * Both guest modes run at EL0, so use SA0 to enforce the SP alignment
 * check for the current virtual EL without changing the host's SA.
 * E0PD only affects EL0 accesses and needs no TLB maintenance. The
 * guest-entry ERET synchronizes the update.
 */
static __always_inline void __pvm_load_el0_controls(struct kvm_vcpu *vcpu,
						    u64 sctlr)
{
	u64 guest_tcr = kvm_pvm_vcpu_mmu_enabled(vcpu) ?
		ctxt_sys_reg(&vcpu->arch.ctxt, TCR_EL1) : 0;
	u64 tcr = read_sysreg_el2(SYS_TCR);
	u64 val = tcr & ~(TCR_E0PD0 | TCR_E0PD1);
	u64 guest_sctlr = ctxt_sys_reg(&vcpu->arch.ctxt, SCTLR_EL1);
	u64 mask = SCTLR_EL1_SA0 | SCTLR_EL1_UCI | SCTLR_EL1_DZE;

	sctlr &= ~mask;
	if (vcpu_mode_priv(vcpu)) {
		if (guest_sctlr & SCTLR_ELx_SA)
			sctlr |= SCTLR_EL1_SA0;

		/* Allow guest EL1 to maintain caches by VA and issue DC ZVA. */
		sctlr |= SCTLR_EL1_UCI | SCTLR_EL1_DZE;
	} else {
		sctlr |= guest_sctlr & mask;
		val |= guest_tcr & TCR_E0PD0;
		val |= TCR_E0PD1;
	}

	if (val != tcr)
		write_sysreg_el2(val, SYS_TCR);

	write_sysreg_el2(sctlr, SYS_SCTLR);
	isb();
}

static __always_inline void __pvm_restore_stage1(struct kvm_cpu_context *ctxt)
{
	cpu_set_reserved_ttbr0();
	local_flush_tlb_all();
	write_sysreg_el2(ctxt_sys_reg(ctxt, TTBR1_EL1), SYS_TTBR1);
	isb();
	write_sysreg_el2(ctxt_sys_reg(ctxt, TCR_EL1), SYS_TCR);
	isb();
	/* Remove guest restrictions before restoring the host TTBR0. */
	local_flush_tlb_all();
	write_sysreg_el2(ctxt_sys_reg(ctxt, TTBR0_EL1), SYS_TTBR0);
	isb();
}

static void __sysreg_save_host_state_pvm(struct kvm_cpu_context *ctxt)
{
	if (!is_pvm_mode())
		return;

	ctxt_sys_reg(ctxt, SCTLR_EL1) = read_sysreg_el2(SYS_SCTLR);
	ctxt_sys_reg(ctxt, TCR_EL1) = read_sysreg_el2(SYS_TCR);
	ctxt_sys_reg(ctxt, TTBR0_EL1) = read_sysreg_el2(SYS_TTBR0);
	ctxt_sys_reg(ctxt, TTBR1_EL1) = read_sysreg_el2(SYS_TTBR1);
	ctxt_sys_reg(ctxt, CPACR_EL1) = read_sysreg_el2(SYS_CPACR);
	ctxt_sys_reg(ctxt, CNTKCTL_EL1) = read_sysreg_el2(SYS_CNTKCTL);

	if (host_data_test_flag(PVM_GENERIC_AUTH)) {
		__ptrauth_save_key(ctxt, APGA);
		/* PVM exposes no PAuth state; never run PACGA with a host key. */
		write_sysreg_s(0, SYS_APGAKEYLO_EL1);
		write_sysreg_s(0, SYS_APGAKEYHI_EL1);
	}
}

static void __sysreg_restore_host_state_pvm(struct kvm_cpu_context *ctxt)
{
	if (!is_pvm_mode())
		return;

	write_sysreg_el2(ctxt_sys_reg(ctxt, CPACR_EL1), SYS_CPACR);
	write_sysreg_el2(ctxt_sys_reg(ctxt, CNTKCTL_EL1), SYS_CNTKCTL);
	if (host_data_test_flag(PVM_GENERIC_AUTH)) {
		write_sysreg_s(ctxt_sys_reg(ctxt, APGAKEYLO_EL1), SYS_APGAKEYLO_EL1);
		write_sysreg_s(ctxt_sys_reg(ctxt, APGAKEYHI_EL1), SYS_APGAKEYHI_EL1);
	}
}

static void __pvm_load_cpacr(struct kvm_vcpu *vcpu, u64 cpacr)
{
	/* Keep the host's EL1 controls and trap trace register accesses. */
	cpacr &= ~(PVM_CPACR_FLAGS | CPACR_EL1_FPEN_EL0EN);
	cpacr |= CPACR_EL1_TTA;
	if (pvm_vcpu_fp_enabled(vcpu))
		cpacr |= CPACR_EL1_FPEN_EL0EN;

	write_sysreg(cpacr, cpacr_el1);
}

/* Switch to the guest from EL2 with VHE or from EL1 in PVM mode. */
static int __kvm_vcpu_run_vhe(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *host_ctxt;
	struct kvm_cpu_context *guest_ctxt;
	u64 exit_code, run_sctlr = 0;

	host_ctxt = host_data_ptr(host_ctxt);
	guest_ctxt = &vcpu->arch.ctxt;

	if (!is_pvm_mode())
		fpsimd_lazy_switch_to_guest(vcpu);

	sysreg_save_host_state_vhe(host_ctxt);
	__sysreg_save_host_state_pvm(host_ctxt);

	/*
	 * Note that ARM erratum 1165522 requires us to configure both stage 1
	 * and stage 2 translation for the guest context before we clear
	 * HCR_EL2.TGE. The stage 1 and stage 2 guest context has already been
	 * loaded on the CPU in kvm_vcpu_load_vhe().
	 */
	__activate_traps(vcpu);

	__kvm_adjust_pc(vcpu);

	sysreg_restore_guest_state_vhe(guest_ctxt);
	__debug_switch_to_guest(vcpu);

	if (is_pvm_mode()) {
		/* A pending exception may have changed the virtual mode. */
		__pvm_load_cpacr(vcpu, ctxt_sys_reg(host_ctxt, CPACR_EL1));
		__pvm_load_stage1(vcpu, host_ctxt);
		run_sctlr = __pvm_prepare_sctlr(vcpu, host_ctxt);
	}

	do {
		/* Jump in the fire! */
		if (is_pvm_mode()) {
			__pvm_load_el0_controls(vcpu, run_sctlr);
			exit_code = __pvm_guest_enter(vcpu);
		} else {
			exit_code = __guest_enter(vcpu);
		}

		/* And we're baaack! */
	} while (fixup_guest_exit(vcpu, &exit_code));

	if (is_pvm_mode()) {
		/* Pair this function's return authentication with its host entry. */
		write_sysreg_el2(ctxt_sys_reg(host_ctxt, SCTLR_EL1), SYS_SCTLR);
		isb();
		__pvm_restore_stage1(host_ctxt);
	}

	sysreg_save_guest_state_vhe(guest_ctxt);

	__deactivate_traps(vcpu);

	__sysreg_restore_host_state_pvm(host_ctxt);
	sysreg_restore_host_state_vhe(host_ctxt);

	__debug_switch_to_host(vcpu);

	/*
	 * Ensure that all system register writes above have taken effect
	 * before returning to the host. In VHE mode, CPTR traps for
	 * FPSIMD/SVE/SME also apply to EL2, so FPSIMD/SVE/SME state must be
	 * manipulated after the ISB.
	 */
	isb();

	if (!is_pvm_mode())
		fpsimd_lazy_switch_to_host(vcpu);

	if (guest_owns_fp_regs())
		__fpsimd_save_fpexc32(vcpu);

	return exit_code;
}
NOKPROBE_SYMBOL(__kvm_vcpu_run_vhe);

int __kvm_vcpu_run(struct kvm_vcpu *vcpu)
{
	int ret;

	local_daif_mask();

	/*
	 * Having IRQs masked via PMR when entering the guest means the GIC
	 * will not signal the CPU of interrupts of lower priority, and the
	 * only way to get out will be via guest exceptions.
	 * Naturally, we want to avoid this.
	 *
	 * local_daif_mask() already sets GIC_PRIO_PSR_I_SET, we just need a
	 * dsb to ensure the redistributor is forwards EL2 IRQs to the CPU.
	 */
	pmr_sync();

	ret = __kvm_vcpu_run_vhe(vcpu);

	/*
	 * local_daif_restore() takes care to properly restore PSTATE.DAIF
	 * and the GIC PMR if the host is using IRQ priorities.
	 */
	local_daif_restore(DAIF_PROCCTX_NOIRQ);

	return ret;
}

static void __noreturn __hyp_call_panic(u64 spsr, u64 elr, u64 par)
{
	struct kvm_cpu_context *host_ctxt;
	struct kvm_vcpu *vcpu;

	host_ctxt = host_data_ptr(host_ctxt);
	vcpu = host_ctxt->__hyp_running_vcpu;

	if (is_pvm_mode())
		__pvm_restore_stage1(host_ctxt);

	if (vcpu)
		__deactivate_traps(vcpu);
	__sysreg_restore_host_state_pvm(host_ctxt);
	sysreg_restore_host_state_vhe(host_ctxt);

	if (is_pvm_mode())
		panic("PVM panic at EL1:\n"
		      "PS:%08llx PC:%016llx ESR_EL1:%08llx\nFAR_EL1:%016llx PAR_EL1:%016llx\nVCPU:%p\n",
		      spsr, elr, read_sysreg_el2(SYS_ESR), read_sysreg_el2(SYS_FAR), par, vcpu);

	panic("HYP panic:\nPS:%08llx PC:%016llx ESR:%08llx\nFAR:%016llx HPFAR:%016llx PAR:%016llx\nVCPU:%p\n",
	      spsr, elr,
	      read_sysreg_el2(SYS_ESR), read_sysreg_el2(SYS_FAR),
	      read_sysreg(hpfar_el2), par, vcpu);
}
NOKPROBE_SYMBOL(__hyp_call_panic);

void __noreturn hyp_panic(void)
{
	u64 spsr = read_sysreg_el2(SYS_SPSR);
	u64 elr = read_sysreg_el2(SYS_ELR);
	u64 par = read_sysreg_par();

	__hyp_call_panic(spsr, elr, par);
}
NOKPROBE_SYMBOL(hyp_panic);

asmlinkage void kvm_unexpected_el2_exception(void)
{
	__kvm_unexpected_el2_exception();
}
NOKPROBE_SYMBOL(kvm_unexpected_el2_exception);
