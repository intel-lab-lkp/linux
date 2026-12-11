// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 Google LLC
 * Author: Colton Lewis <coltonlewis@google.com>
 */

#include <linux/cleanup.h>
#include <linux/kvm_host.h>
#include <linux/lockdep.h>
#include <linux/perf/arm_pmu.h>
#include <linux/perf/arm_pmuv3.h>

#include <asm/arm_pmuv3.h>
#include <asm/daifflags.h>
#include <asm/kvm_emulate.h>
#include <asm/virt.h>

/**
 * has_host_pmu_partition_support() - Determine if partitioning is possible
 *
 * Partitioning is only supported in VHE mode with PMUv3
 *
 * Return: True if partitioning is possible, false otherwise
 */
static bool has_host_pmu_partition_support(void)
{
	return has_vhe() &&
		system_supports_pmuv3();
}

/**
 * has_kvm_pmu_partition_support() - If we can enable/disable partition
 *
 * Return: true if allowed, false otherwise.
 */
bool has_kvm_pmu_partition_support(void)
{
	return has_host_pmu_partition_support() &&
		kvm_supports_guest_pmuv3();
}

/**
 * kvm_pmu_partition_enable() - Enable/disable partition flag
 * @kvm: Pointer to kvm struct
 * @enable: Whether to enable or disable
 *
 * If we want to enable the partition, the guest is free to grab
 * hardware by accessing PMU registers. Otherwise, the host maintains
 * control.
 */
void kvm_pmu_partition_enable(struct kvm *kvm, bool enable)
{
	if (enable)
		set_bit(KVM_ARCH_FLAG_PARTITION_PMU_ENABLED, &kvm->arch.flags);
	else
		clear_bit(KVM_ARCH_FLAG_PARTITION_PMU_ENABLED, &kvm->arch.flags);
}

/**
 * kvm_pmu_is_partitioned() - Determine if KVM has a partitioned PMU
 * @kvm: Pointer to kvm struct
 *
 * Return: True if the KVM PMU is partitioned, false otherwise
 */
bool kvm_pmu_is_partitioned(struct kvm *kvm)
{
	return kvm && test_bit(KVM_ARCH_FLAG_PARTITION_PMU_ENABLED, &kvm->arch.flags);
}

static bool kvm_pmu_part_on_cpu(struct kvm_vcpu *vcpu)
{
	lockdep_assert_preemption_disabled();

	return vcpu == kvm_get_running_vcpu() && vcpu->arch.pmu.loaded_on_cpu;
}

static u64 kvm_vcpu_pmu_guest_counter_mask(struct kvm_vcpu *vcpu)
{
	if (vcpu && kvm_pmu_is_partitioned(vcpu->kvm)) {
		u64 mask = ARMV8_PMU_CNT_MASK_C;
		unsigned int guest_counters = vcpu->kvm->arch.nr_pmu_counters;

		if (guest_counters > 0)
			mask |= GENMASK_ULL(guest_counters - 1, 0);

		return mask;
	}

	return 0;
}

static u64 kvm_vcpu_pmu_reserved_counter_mask(struct kvm_vcpu *vcpu)
{
	if (vcpu && kvm_pmu_is_partitioned(vcpu->kvm)) {
		u64 mask = ARMV8_PMU_CNT_MASK_C;
		unsigned int hpmn =
			kvm_arm_pmu_part_hpmn(vcpu->kvm->arch.nr_pmu_counters);

		if (hpmn > 0)
			mask |= GENMASK_ULL(hpmn - 1, 0);

		return mask;
	}

	return 0;
}

static void kvm_pmu_set_guest_owned(struct kvm_vcpu *vcpu);

/**
 * kvm_pmu_part_ovf32_mask() - Counters requiring 32-bit overflow emulation
 * @vcpu: Pointer to vcpu struct
 *
 * When L1 sub-partitions its counters (vHPMN < N_L1) on FEAT_PMUv3p5 and
 * configures mismatched overflow widths (vPMCR_EL0.LP != vMDCR_EL2.HLP),
 * physical PMCR_EL0.LP is forced to 1 and the 32-bit sub-range is biased
 * 2^32 events below 64-bit overflow.
 *
 * Return: Bitmask of general-purpose counters requiring 32-bit overflow bias
 */
u64 kvm_pmu_part_ovf32_mask(struct kvm_vcpu *vcpu)
{
	u64 hyp_mask = kvm_pmu_hyp_counter_mask(vcpu);
	u64 pmcr, mdcr, ev_mask;
	bool lp, hlp;

	if (!hyp_mask ||
	    !kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
		return 0;

	pmcr = __vcpu_sys_reg(vcpu, PMCR_EL0);
	mdcr = __vcpu_sys_reg(vcpu, MDCR_EL2);
	lp = !!(pmcr & ARMV8_PMU_PMCR_LP);
	hlp = !!(mdcr & MDCR_EL2_HLP);
	if (lp == hlp)
		return 0;

	ev_mask = kvm_vcpu_pmu_guest_counter_mask(vcpu) &
		  ~BIT_ULL(ARMV8_PMU_CYCLE_IDX);
	if (!(ev_mask & ~hyp_mask))
		return 0;

	return lp ? hyp_mask : (ev_mask & ~hyp_mask);
}

static u64 kvm_pmu_part_active_cnten_mask(struct kvm_vcpu *vcpu)
{
	u64 guest_mask = kvm_vcpu_pmu_guest_counter_mask(vcpu);
	u64 hyp_mask = kvm_pmu_hyp_counter_mask(vcpu);
	u64 pmcr = __vcpu_sys_reg(vcpu, PMCR_EL0);
	u64 mdcr = __vcpu_sys_reg(vcpu, MDCR_EL2);
	u64 active = 0;

	if (pmcr & ARMV8_PMU_PMCR_E)
		active |= guest_mask & ~hyp_mask;
	if (mdcr & MDCR_EL2_HPME)
		active |= hyp_mask;

	return active;
}

static void kvm_pmu_part_sync_hw_enables(struct kvm_vcpu *vcpu)
{
	u64 guest_mask = kvm_vcpu_pmu_guest_counter_mask(vcpu);
	u64 ev_mask = guest_mask & ~BIT_ULL(ARMV8_PMU_CYCLE_IDX);
	u64 hyp_mask = kvm_pmu_hyp_counter_mask(vcpu);
	u64 cnten = __vcpu_sys_reg(vcpu, PMCNTENSET_EL0) &
		    kvm_pmu_part_active_cnten_mask(vcpu);
	u64 pmcr = __vcpu_sys_reg(vcpu, PMCR_EL0);
	u64 mdcr = __vcpu_sys_reg(vcpu, MDCR_EL2);
	u64 pmcr_mask = ARMV8_PMU_PMCR_MASK &
			~(ARMV8_PMU_PMCR_P | ARMV8_PMU_PMCR_C);

	if (!kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
		pmcr_mask &= ~ARMV8_PMU_PMCR_LP;

	pmcr &= pmcr_mask;
	if (mdcr & MDCR_EL2_HPME)
		pmcr |= ARMV8_PMU_PMCR_E;
	if (kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5)) {
		if (ev_mask && !(ev_mask & ~hyp_mask)) {
			if (mdcr & MDCR_EL2_HLP)
				pmcr |= ARMV8_PMU_PMCR_LP;
			else
				pmcr &= ~ARMV8_PMU_PMCR_LP;
		} else if (vcpu->arch.pmu.ovf32_mask) {
			pmcr |= ARMV8_PMU_PMCR_LP;
		}
	}

	write_sysreg(~cnten & guest_mask, pmcntenclr_el0);
	write_sysreg(cnten & guest_mask, pmcntenset_el0);
	write_sysreg(pmcr, pmcr_el0);
}

static void kvm_pmu_part_write_hw_cntr(struct kvm_vcpu *vcpu, u8 idx, u64 val)
{
	if (idx == ARMV8_PMU_CYCLE_IDX) {
		write_pmccntr(val);
		return;
	}

	if (vcpu->arch.pmu.ovf32_mask & BIT_ULL(idx)) {
		vcpu->arch.pmu.ovf32_offset[idx] =
			(val & GENMASK_ULL(63, 32)) + BIT_ULL(32);
		val = GENMASK_ULL(63, 32) | lower_32_bits(val);
	}

	write_pmevcntrn(idx, val);
}

static void kvm_pmu_part_rebias_single(struct kvm_vcpu *vcpu, u8 idx)
{
	u64 phys_val, arch_val, cnten;

	phys_val = read_pmevcntrn(idx);
	if (upper_32_bits(phys_val) == U32_MAX)
		return;

	cnten = read_sysreg(pmcntenset_el0) & BIT_ULL(idx);
	if (cnten) {
		write_sysreg(cnten, pmcntenclr_el0);
		isb();
	}

	if (read_sysreg(pmovsset_el0) & BIT_ULL(idx)) {
		write_sysreg(BIT_ULL(idx), pmovsclr_el0);
		isb();
		WRITE_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMOVSSET_EL0),
			   __vcpu_sys_reg(vcpu, PMOVSSET_EL0) | BIT_ULL(idx));
	}

	phys_val = read_pmevcntrn(idx);
	arch_val = phys_val + vcpu->arch.pmu.ovf32_offset[idx];
	kvm_pmu_part_write_hw_cntr(vcpu, idx, arch_val);

	if (cnten) {
		isb();
		write_sysreg(cnten, pmcntenset_el0);
	}
}

static void kvm_pmu_part_rebias_ovf32(struct kvm_vcpu *vcpu)
{
	unsigned long mask = vcpu->arch.pmu.ovf32_mask;
	u8 i;

	for_each_set_bit(i, &mask, ARMV8_PMU_MAX_GENERAL_COUNTERS)
		kvm_pmu_part_rebias_single(vcpu, i);
}

static void kvm_pmu_direct_cntr_write(struct kvm_vcpu *vcpu, u8 idx, u64 val)
{
	lockdep_assert_preemption_disabled();

	__vcpu_assign_sys_reg(vcpu, PMEVCNTR0_EL0 + idx, val);
	if (kvm_pmu_part_on_cpu(vcpu))
		kvm_pmu_part_write_hw_cntr(vcpu, idx, val);
}

static u64 kvm_pmu_direct_cntr_read(struct kvm_vcpu *vcpu, u8 idx)
{
	lockdep_assert_preemption_disabled();

	if (!kvm_pmu_part_on_cpu(vcpu))
		return __vcpu_sys_reg(vcpu, PMEVCNTR0_EL0 + idx);

	if (idx == ARMV8_PMU_CYCLE_IDX)
		return read_pmccntr();

	if (vcpu->arch.pmu.ovf32_mask & BIT_ULL(idx)) {
		unsigned long flags;
		u64 val;

		local_irq_save(flags);
		kvm_pmu_part_rebias_single(vcpu, idx);
		val = read_pmevcntrn(idx) + vcpu->arch.pmu.ovf32_offset[idx];
		local_irq_restore(flags);
		return val;
	}

	return read_pmevcntrn(idx);
}

static void kvm_pmu_direct_cnten_write(struct kvm_vcpu *vcpu, u64 val, bool set)
{
	u64 mask = kvm_vcpu_pmu_guest_counter_mask(vcpu);

	lockdep_assert_preemption_disabled();

	val &= mask;
	if (set) {
		__vcpu_rmw_sys_reg(vcpu, PMCNTENSET_EL0, |=, val);
		if (val)
			kvm_pmu_set_guest_owned(vcpu);
	} else {
		__vcpu_rmw_sys_reg(vcpu, PMCNTENSET_EL0, &=, ~val);
	}

	if (!kvm_pmu_part_on_cpu(vcpu))
		return;

	if (vcpu->arch.pmu.multiplex_enables)
		kvm_pmu_part_sync_hw_enables(vcpu);
	else if (set)
		write_sysreg(val, pmcntenset_el0);
	else
		write_sysreg(val, pmcntenclr_el0);
}

static u64 kvm_pmu_direct_cnten_read(struct kvm_vcpu *vcpu)
{
	u64 mask = kvm_vcpu_pmu_guest_counter_mask(vcpu);

	lockdep_assert_preemption_disabled();

	if (kvm_pmu_part_on_cpu(vcpu) && !vcpu->arch.pmu.multiplex_enables)
		return read_sysreg(pmcntenset_el0) & mask;

	return __vcpu_sys_reg(vcpu, PMCNTENSET_EL0) & mask;
}

static void kvm_pmu_direct_pmcr_write(struct kvm_vcpu *vcpu, u64 val)
{
	bool reset_p = val & ARMV8_PMU_PMCR_P;
	bool reset_c = val & ARMV8_PMU_PMCR_C;
	unsigned long mask;
	u64 old, pmcr_mask, new_pmcr;
	int i;

	lockdep_assert_preemption_disabled();

	old = __vcpu_sys_reg(vcpu, PMCR_EL0);
	if (!kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
		val &= ~ARMV8_PMU_PMCR_LP;

	pmcr_mask = ARMV8_PMU_PMCR_MASK &
		    ~(ARMV8_PMU_PMCR_P | ARMV8_PMU_PMCR_C);
	new_pmcr = (old & ~ARMV8_PMU_PMCR_MASK) | (val & pmcr_mask);
	WRITE_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMCR_EL0), new_pmcr);

	if (reset_c)
		__vcpu_assign_sys_reg(vcpu, PMCCNTR_EL0, 0);

	mask = kvm_pmu_accessible_counter_mask(vcpu) &
	       ~BIT(ARMV8_PMU_CYCLE_IDX);
	if (reset_p) {
		for_each_set_bit(i, &mask, ARMV8_PMU_MAX_GENERAL_COUNTERS)
			__vcpu_assign_sys_reg(vcpu, PMEVCNTR0_EL0 + i, 0);
	}

	if (((old ^ val) & ARMV8_PMU_PMCR_LP) && kvm_pmu_hyp_counter_mask(vcpu))
		kvm_make_request(KVM_REQ_RELOAD_PMU, vcpu);

	if (val & ARMV8_PMU_PMCR_E)
		kvm_pmu_set_guest_owned(vcpu);

	if (!kvm_pmu_part_on_cpu(vcpu))
		return;

	if (reset_c)
		write_pmccntr(0);

	if (reset_p) {
		for_each_set_bit(i, &mask, ARMV8_PMU_MAX_GENERAL_COUNTERS)
			kvm_pmu_part_write_hw_cntr(vcpu, i, 0);
	}

	if (vcpu->arch.pmu.multiplex_enables)
		kvm_pmu_part_sync_hw_enables(vcpu);
	else
		write_sysreg(val & pmcr_mask, pmcr_el0);
}

static u64 kvm_pmu_direct_pmcr_read(struct kvm_vcpu *vcpu)
{
	u64 n = vcpu->kvm->arch.nr_pmu_counters;
	u64 pmcr;

	lockdep_assert_preemption_disabled();

	if (!kvm_pmu_part_on_cpu(vcpu))
		return kvm_vcpu_read_pmcr(vcpu);

	pmcr = read_sysreg(pmcr_el0);
	if (vcpu->arch.pmu.multiplex_enables) {
		pmcr &= ~ARMV8_PMU_PMCR_MASK;
		pmcr |= __vcpu_sys_reg(vcpu, PMCR_EL0) & ARMV8_PMU_PMCR_MASK;
	}
	if (!kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
		pmcr &= ~ARMV8_PMU_PMCR_LP;

	if (vcpu_has_nv(vcpu) && !vcpu_is_el2(vcpu)) {
		u64 hpmn = FIELD_GET(MDCR_EL2_HPMN, __vcpu_sys_reg(vcpu, MDCR_EL2));

		if (hpmn < n)
			n = hpmn;
	}

	return u64_replace_bits(pmcr, n, ARMV8_PMU_PMCR_N);
}

/* Callback to update counter mask between perf scheduling */
static void kvm_pmu_update_mask(struct pmu *pmu, void *data)
{
	struct arm_pmu *arm_pmu = to_arm_pmu(pmu);
	struct pmu_hw_events *cpuc = this_cpu_ptr(arm_pmu->hw_events);
	unsigned long *new_mask = data;

	bitmap_copy(cpuc->cntr_mask, new_mask, ARMPMU_MAX_HWEVENTS);
}

/**
 * kvm_pmu_set_guest_counters() - Handle dynamic counter reservations
 * @cpu_pmu: struct arm_pmu to potentially modify
 * @guest_mask: new guest mask for the pmu
 *
 * Check if guest counters will interfere with current host events and
 * call into perf_pmu_resched_update if a reschedule is required.
 */
static void kvm_pmu_set_guest_counters(struct arm_pmu *cpu_pmu, u64 guest_mask)
{
	struct pmu_hw_events *cpuc;
	DECLARE_BITMAP(guest_bitmap, ARMPMU_MAX_HWEVENTS);
	DECLARE_BITMAP(new_mask, ARMPMU_MAX_HWEVENTS);
	unsigned long flags;
	bool need_resched = false;

	if (!cpu_pmu)
		return;

	local_irq_save(flags);
	cpuc = this_cpu_ptr(cpu_pmu->hw_events);

	bitmap_from_arr64(guest_bitmap, &guest_mask, ARMPMU_MAX_HWEVENTS);
	bitmap_copy(new_mask, cpu_pmu->cntr_mask, ARMPMU_MAX_HWEVENTS);

	if (guest_mask) {
		/* Subtract guest counters from available host mask */
		bitmap_andnot(new_mask, new_mask, guest_bitmap, ARMPMU_MAX_HWEVENTS);

		/* Did we collide with an active host event? */
		if (bitmap_intersects(cpuc->used_mask, guest_bitmap, ARMPMU_MAX_HWEVENTS))
			need_resched = true;
	} else {
		/*
		 * Restoring to full mask.
		 * Only resched if we previously squeezed an event.
		 */
		if (cpuc->host_squeezed) {
			need_resched = true;
			cpuc->host_squeezed = false;
		}
	}

	if (need_resched)
		/* Collision: run full perf reschedule */
		perf_pmu_resched_update(&cpu_pmu->pmu, kvm_pmu_update_mask, new_mask);
	else
		/* Host was never using guest counters anyway */
		bitmap_copy(cpuc->cntr_mask, new_mask, ARMPMU_MAX_HWEVENTS);
	local_irq_restore(flags);
}

/*
 * Drain live hardware guest overflow flags and any IRQ/NMI-latched overflow
 * bits into shadow PMOVSSET_EL0. Must be called outside interrupt context with
 * preemption disabled.
 */
static void kvm_pmu_drain_pending_ovf(struct kvm_vcpu *vcpu)
{
	u64 ovf = 0, pending;

	lockdep_assert_preemption_disabled();

	if (kvm_pmu_part_on_cpu(vcpu)) {
		ovf = read_sysreg(pmovsset_el0) &
		      kvm_vcpu_pmu_guest_counter_mask(vcpu);
		if (ovf) {
			write_sysreg(ovf, pmovsclr_el0);
			isb();
		}
	}

	pending = atomic64_read(&vcpu->arch.pmu.pmovs_pending);
	ovf |= pending;
	if (ovf)
		WRITE_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMOVSSET_EL0),
			   __vcpu_sys_reg(vcpu, PMOVSSET_EL0) | ovf);
	if (pending) {
		/*
		 * Order shadow PMOVSSET_EL0 update before clearing
		 * pmovs_pending so lockless readers sampling pmovs_pending
		 * then PMOVSSET_EL0 cannot observe both as zero.
		 */
		smp_wmb();
		atomic64_andnot(pending, &vcpu->arch.pmu.pmovs_pending);
	}
}

/**
 * kvm_pmu_direct_reg_read() - Read a guest PMU register for Partitioned PMU
 * @vcpu: Pointer to vcpu struct
 * @reg: vCPU system register index
 *
 * Return: Register value read from hardware or shadow state
 */
u64 kvm_pmu_direct_reg_read(struct kvm_vcpu *vcpu, unsigned int reg)
{
	guard(preempt)();

	switch (reg) {
	case PMCR_EL0:
		return kvm_pmu_direct_pmcr_read(vcpu);
	case PMSELR_EL0:
		if (kvm_pmu_part_on_cpu(vcpu) &&
		    !(vcpu->arch.mdcr_el2 & MDCR_EL2_TPM))
			return read_sysreg(pmselr_el0);
		return __vcpu_sys_reg(vcpu, reg);
	case PMEVCNTR0_EL0 ... PMCCNTR_EL0:
		return kvm_pmu_direct_cntr_read(vcpu, reg - PMEVCNTR0_EL0);
	case PMEVTYPER0_EL0 ... PMCCFILTR_EL0:
		return __vcpu_sys_reg(vcpu, reg);
	case PMCNTENSET_EL0:
		return kvm_pmu_direct_cnten_read(vcpu);
	case PMINTENSET_EL1:
		if (kvm_pmu_part_on_cpu(vcpu))
			return read_sysreg(pmintenset_el1) &
			       kvm_vcpu_pmu_guest_counter_mask(vcpu);
		return __vcpu_sys_reg(vcpu, reg);
	case PMOVSSET_EL0:
		kvm_pmu_drain_pending_ovf(vcpu);
		return __vcpu_sys_reg(vcpu, reg);
	case PMUSERENR_EL0:
		if (kvm_pmu_part_on_cpu(vcpu) &&
		    !(vcpu->arch.mdcr_el2 & MDCR_EL2_TPM))
			return read_sysreg(pmuserenr_el0);
		return __vcpu_sys_reg(vcpu, reg);
	default:
		WARN_ON(1);
		return 0;
	}
}

static void kvm_pmu_apply_single_event_filter(struct kvm_vcpu *vcpu, u8 idx)
{
	struct kvm_pmc *pmc;
	u64 guest_counters;
	bool count_el0, count_el1;
	u64 val, evsel;

	guard(preempt)();

	if (!kvm_pmu_part_on_cpu(vcpu))
		return;

	guest_counters = kvm_vcpu_pmu_guest_counter_mask(vcpu);
	if (KVM_BUG_ON(idx >= KVM_ARMV8_PMU_MAX_COUNTERS ||
		       !(guest_counters & BIT_ULL(idx)), vcpu->kvm))
		return;

	pmc = kvm_vcpu_idx_to_pmc(vcpu, idx);

	if (idx == ARMV8_PMU_CYCLE_IDX) {
		val = __vcpu_sys_reg(vcpu, PMCCFILTR_EL0);
		val &= kvm_pmu_evtyper_mask(vcpu->kvm) &
		       ~kvm_pmu_event_mask(vcpu->kvm);
		evsel = ARMV8_PMUV3_PERFCTR_CPU_CYCLES;
	} else {
		val = __vcpu_sys_reg(vcpu, PMEVTYPER0_EL0 + idx);
		val &= kvm_pmu_evtyper_mask(vcpu->kvm);
		evsel = val & kvm_pmu_event_mask(vcpu->kvm);
	}

	if (vcpu->kvm->arch.pmu_filter &&
	    evsel != ARMV8_PMUV3_PERFCTR_SW_INCR &&
	    evsel != ARMV8_PMUV3_PERFCTR_CHAIN &&
	    !test_bit(evsel, vcpu->kvm->arch.pmu_filter)) {
		count_el0 = false;
		count_el1 = false;
	} else {
		count_el0 = kvm_pmc_counts_at_el0(pmc);
		if (is_hyp_ctxt(vcpu))
			count_el1 = kvm_pmc_counts_at_el2(pmc);
		else
			count_el1 = kvm_pmc_counts_at_el1(pmc);
	}

	val &= ~(ARMV8_PMU_INCLUDE_EL2 |
		 ARMV8_PMU_EXCLUDE_EL0 | ARMV8_PMU_EXCLUDE_EL1 |
		 ARMV8_PMU_EXCLUDE_NS_EL0 | ARMV8_PMU_EXCLUDE_NS_EL1 |
		 ARMV8_PMU_EXCLUDE_EL3);
	if (!count_el0)
		val |= ARMV8_PMU_EXCLUDE_EL0;
	if (!count_el1)
		val |= ARMV8_PMU_EXCLUDE_EL1;

	if (idx == ARMV8_PMU_CYCLE_IDX)
		write_pmccfiltr(val);
	else
		write_pmevtypern(idx, val);
}

/**
 * kvm_pmu_direct_reg_write() - Write a guest PMU register for Partitioned PMU
 * @vcpu: Pointer to vcpu struct
 * @reg: vCPU system register index
 * @val: Value to write
 * @set: True when setting bits, false when clearing bits in mask registers
 */
void kvm_pmu_direct_reg_write(struct kvm_vcpu *vcpu, unsigned int reg,
			      u64 val, bool set)
{
	u64 mask;
	int idx;

	guard(preempt)();

	switch (reg) {
	case PMCR_EL0:
		kvm_pmu_direct_pmcr_write(vcpu, val);
		break;
	case PMSELR_EL0:
		if (kvm_pmu_part_on_cpu(vcpu) &&
		    !(vcpu->arch.mdcr_el2 & MDCR_EL2_TPM))
			write_sysreg(val, pmselr_el0);
		__vcpu_assign_sys_reg(vcpu, reg, val);
		break;
	case PMEVCNTR0_EL0 ... PMCCNTR_EL0:
		idx = reg - PMEVCNTR0_EL0;
		if (vcpu_mode_is_32bit(vcpu) && idx != ARMV8_PMU_CYCLE_IDX)
			val = (kvm_pmu_direct_cntr_read(vcpu, idx) &
			       GENMASK_ULL(63, 32)) |
			      lower_32_bits(val);
		kvm_pmu_direct_cntr_write(vcpu, idx, val);
		break;
	case PMEVTYPER0_EL0 ... PMCCFILTR_EL0:
		mask = kvm_pmu_evtyper_mask(vcpu->kvm);
		if (reg == PMCCFILTR_EL0)
			mask &= ~kvm_pmu_event_mask(vcpu->kvm);
		__vcpu_assign_sys_reg(vcpu, reg, val & mask);
		kvm_pmu_apply_single_event_filter(vcpu, reg - PMEVTYPER0_EL0);
		break;
	case PMCNTENSET_EL0:
		kvm_pmu_direct_cnten_write(vcpu, val, set);
		break;
	case PMINTENSET_EL1:
		val &= kvm_vcpu_pmu_guest_counter_mask(vcpu);
		if (set) {
			__vcpu_rmw_sys_reg(vcpu, PMINTENSET_EL1, |=, val);
			if (val)
				kvm_pmu_set_guest_owned(vcpu);
			if (kvm_pmu_part_on_cpu(vcpu))
				write_sysreg(val, pmintenset_el1);
		} else {
			__vcpu_rmw_sys_reg(vcpu, PMINTENSET_EL1, &=, ~val);
			if (kvm_pmu_part_on_cpu(vcpu))
				write_sysreg(val, pmintenclr_el1);
		}
		break;
	case PMOVSSET_EL0:
		kvm_pmu_drain_pending_ovf(vcpu);
		if (set)
			WRITE_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMOVSSET_EL0),
				   __vcpu_sys_reg(vcpu, PMOVSSET_EL0) | val);
		else
			WRITE_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMOVSSET_EL0),
				   __vcpu_sys_reg(vcpu, PMOVSSET_EL0) & ~val);
		break;
	case PMUSERENR_EL0: {
		u64 old = __vcpu_sys_reg(vcpu, reg);

		val &= ARMV8_PMU_USERENR_MASK;
		if (kvm_pmu_part_on_cpu(vcpu) &&
		    !(vcpu->arch.mdcr_el2 & MDCR_EL2_TPM))
			write_sysreg(val, pmuserenr_el0);
		__vcpu_assign_sys_reg(vcpu, reg, val);
		if (vcpu_has_nv(vcpu) && ((old ^ val) & ARMV8_PMU_USERENR_MASK))
			kvm_make_request(KVM_REQ_RELOAD_PMU, vcpu);
		break;
	}
	default:
		WARN_ON(1);
		break;
	}
}

/**
 * kvm_pmu_guest_counter_mask() - Compute bitmask of guest-reserved counters
 *
 * Compute the bitmask that selects the guest-reserved counters in the
 * {PMCNTEN,PMINTEN,PMOVS}{SET,CLR} registers. These are the event counters
 * in 0..HPMN-1 and the cycle counter (PMCCNTR_EL0).
 *
 * Return: Bitmask
 */
u64 kvm_pmu_guest_counter_mask(void)
{
	struct kvm_vcpu *vcpu = kvm_get_running_vcpu();

	if (vcpu && vcpu->arch.pmu.loaded_on_cpu)
		return kvm_vcpu_pmu_guest_counter_mask(vcpu);

	return 0;
}

static void kvm_pmu_apply_event_filter(struct kvm_vcpu *vcpu)
{
	struct arm_pmu *pmu = vcpu->kvm->arch.arm_pmu;
	unsigned long guest_counters;
	u8 i;

	if (!pmu)
		return;

	guest_counters = kvm_vcpu_pmu_guest_counter_mask(vcpu);

	for_each_set_bit(i, &guest_counters, ARMPMU_MAX_HWEVENTS)
		kvm_pmu_apply_single_event_filter(vcpu, i);
}

static void __kvm_pmu_load(struct kvm_vcpu *vcpu, bool reserve_counters)
{
	struct arm_pmu *pmu = vcpu->kvm->arch.arm_pmu;
	unsigned long reserved_counters;
	unsigned long guest_counters;
	unsigned long flags;
	unsigned long daif;
	u64 mask;
	u8 i;
	u64 val;

	/*
	 * If we aren't guest-owned then we know the guest isn't using
	 * the PMU anyway, so no need to bother with the swap.
	 */
	if (!kvm_pmu_is_partitioned(vcpu->kvm) ||
	    !vcpu->arch.pmu.created ||
	    kvm_pmu_get_access(vcpu) != VCPU_PMU_ACCESS_GUEST_OWNED ||
	    vcpu->arch.pmu.loaded_on_cpu || !vcpu->wants_to_run || !pmu)
		return;

	preempt_disable();
	if (!cpumask_test_cpu(smp_processor_id(), &pmu->supported_cpus) ||
	    KVM_BUG_ON(kvm_arm_pmu_part_hpmn(vcpu->kvm->arch.nr_pmu_counters) >=
		       *host_data_ptr(nr_event_counters), vcpu->kvm)) {
		preempt_enable();
		return;
	}
	local_irq_save(flags);

	reserved_counters = kvm_vcpu_pmu_reserved_counter_mask(vcpu);
	guest_counters = kvm_vcpu_pmu_guest_counter_mask(vcpu);
	if (reserve_counters)
		kvm_pmu_set_guest_counters(pmu, reserved_counters);

	daif = local_daif_save();

	/*
	 * Ensure guest counters, interrupts, and overflow flags are quiesced
	 * in hardware before lowering MDCR_EL2.HPMN and marking the partition
	 * live on this CPU. If counter 0 is reserved solely to satisfy HPMN=1
	 * without FEAT_HPMN0, scrub and filter it so it cannot count or leak.
	 */
	write_sysreg(reserved_counters, pmcntenclr_el0);
	write_sysreg(reserved_counters, pmintenclr_el1);
	write_sysreg(reserved_counters, pmovsclr_el0);
	if (reserved_counters & ~guest_counters) {
		write_pmevcntrn(0, 0);
		write_pmevtypern(0, ARMV8_PMU_EXCLUDE_EL0 |
				    ARMV8_PMU_EXCLUDE_EL1);
	}
	isb();

	vcpu->arch.pmu.loaded_on_cpu = true;
	vcpu->arch.pmu.multiplex_enables = !!kvm_pmu_hyp_counter_mask(vcpu);
	vcpu->arch.pmu.ovf32_mask = kvm_pmu_part_ovf32_mask(vcpu);
	kvm_arm_setup_mdcr_el2(vcpu);
	isb();

	kvm_pmu_apply_event_filter(vcpu);

	for_each_set_bit(i, &guest_counters, ARMPMU_MAX_HWEVENTS) {
		val = __vcpu_sys_reg(vcpu, PMEVCNTR0_EL0 + i);
		kvm_pmu_part_write_hw_cntr(vcpu, i, val);
	}

	if (!(vcpu->arch.mdcr_el2 & MDCR_EL2_TPM)) {
		val = __vcpu_sys_reg(vcpu, PMSELR_EL0);
		write_sysreg(val, pmselr_el0);

		val = __vcpu_sys_reg(vcpu, PMUSERENR_EL0) &
		      ARMV8_PMU_USERENR_MASK;
		write_sysreg(val, pmuserenr_el0);
	}

	/*
	 * When handling these:
	 * 1. Apply only the bits for guest counters (indicated by mask)
	 * 2. Use the different registers for set and clear
	 */
	mask = guest_counters;

	/*
	 * Clear the hardware overflow flags so there is no chance of
	 * creating spurious interrupts. The hardware here is never
	 * the canonical version anyway.
	 */
	write_sysreg(mask, pmovsclr_el0);
	isb();

	if (vcpu->arch.pmu.multiplex_enables) {
		kvm_pmu_part_sync_hw_enables(vcpu);
	} else {
		u64 pmcr_mask = ARMV8_PMU_PMCR_MASK &
				~(ARMV8_PMU_PMCR_P | ARMV8_PMU_PMCR_C);

		if (!kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
			pmcr_mask &= ~ARMV8_PMU_PMCR_LP;

		/* Save only the stateful writable bits. */
		val = __vcpu_sys_reg(vcpu, PMCR_EL0);
		write_sysreg(val & pmcr_mask, pmcr_el0);

		val = __vcpu_sys_reg(vcpu, PMCNTENSET_EL0);
		write_sysreg(val & mask, pmcntenset_el0);
		write_sysreg(~val & mask, pmcntenclr_el0);
	}

	val = __vcpu_sys_reg(vcpu, PMINTENSET_EL1);
	write_sysreg(val & mask, pmintenset_el1);
	write_sysreg(~val & mask, pmintenclr_el1);

	local_daif_restore(daif);
	local_irq_restore(flags);
	preempt_enable();
}

/**
 * kvm_pmu_load() - Load untrapped PMU registers
 * @vcpu: Pointer to struct kvm_vcpu
 *
 * Load all untrapped PMU registers from the VCPU into the PCPU. Mask
 * to only bits belonging to guest-reserved counters and leave
 * host-reserved counters alone in bitmask registers.
 */
void kvm_pmu_load(struct kvm_vcpu *vcpu)
{
	bool reserve = !vcpu_get_flag(vcpu, IN_NESTED_ERET) &&
		       !vcpu_get_flag(vcpu, IN_NESTED_EXCEPTION);

	if (reserve && kvm_test_request(KVM_REQ_RELOAD_PMU, vcpu))
		return;

	__kvm_pmu_load(vcpu, reserve);
}

static void __kvm_pmu_put(struct kvm_vcpu *vcpu, bool release_counters)
{
	struct arm_pmu *pmu = vcpu->kvm->arch.arm_pmu;
	unsigned long guest_counters;
	unsigned long flags;
	unsigned long daif;
	u64 pmcr_mask;
	u64 mask;
	u8 i;
	u64 val;

	/*
	 * If we aren't loaded on the CPU then we know the guest is not
	 * accessing the PMU anyway, so no need to bother with the
	 * swap.
	 */
	if (!kvm_pmu_is_partitioned(vcpu->kvm) ||
	    !vcpu->arch.pmu.loaded_on_cpu || !pmu)
		return;

	preempt_disable();
	local_irq_save(flags);
	if (!cpumask_test_cpu(smp_processor_id(), &pmu->supported_cpus)) {
		local_irq_restore(flags);
		preempt_enable();
		return;
	}

	guest_counters = kvm_vcpu_pmu_guest_counter_mask(vcpu);
	mask = guest_counters;

	daif = local_daif_save();

	/* Mask these to only save the guest relevant bits. */
	if (!vcpu->arch.pmu.multiplex_enables) {
		val = read_sysreg(pmcntenset_el0);
		__vcpu_assign_sys_reg(vcpu, PMCNTENSET_EL0, val & mask);
	}

	val = read_sysreg(pmintenset_el1);
	__vcpu_assign_sys_reg(vcpu, PMINTENSET_EL1, val & mask);

	/* Stop guest counters and disable interrupts in hardware first. */
	write_sysreg(mask, pmcntenclr_el0);
	write_sysreg(mask, pmintenclr_el1);
	isb();

	for_each_set_bit(i, &guest_counters, ARMPMU_MAX_HWEVENTS) {
		if (i == ARMV8_PMU_CYCLE_IDX) {
			val = read_pmccntr();
			write_pmccntr(0);
		} else {
			val = read_pmevcntrn(i);
			if (vcpu->arch.pmu.ovf32_mask & BIT_ULL(i))
				val += vcpu->arch.pmu.ovf32_offset[i];
			write_pmevcntrn(i, 0);
		}

		__vcpu_assign_sys_reg(vcpu, PMEVCNTR0_EL0 + i, val);
	}

	if (!(vcpu->arch.mdcr_el2 & MDCR_EL2_TPM)) {
		val = read_sysreg(pmselr_el0);
		__vcpu_assign_sys_reg(vcpu, PMSELR_EL0, val);
		write_sysreg(0, pmselr_el0);

		val = read_sysreg(pmuserenr_el0) & ARMV8_PMU_USERENR_MASK;
		__vcpu_assign_sys_reg(vcpu, PMUSERENR_EL0, val);
		write_sysreg(ARMV8_PMU_USERENR_MASK, pmuserenr_el0);
	}

	if (!vcpu->arch.pmu.multiplex_enables) {
		pmcr_mask = ARMV8_PMU_PMCR_MASK;
		if (!kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
			pmcr_mask &= ~ARMV8_PMU_PMCR_LP;
		val = read_sysreg(pmcr_el0);
		__vcpu_rmw_sys_reg(vcpu, PMCR_EL0, &=, ~ARMV8_PMU_PMCR_MASK);
		__vcpu_rmw_sys_reg(vcpu, PMCR_EL0, |=, val & pmcr_mask);
	}

	val = ARMV8_PMU_PMCR_LC;
	if (host_data_test_flag(HAS_PMUV3P5))
		val |= ARMV8_PMU_PMCR_LP;
	if (host_data_test_flag(HOST_PMU_ENABLED))
		val |= ARMV8_PMU_PMCR_E;
	write_sysreg(val, pmcr_el0);

	/* Save pending guest hardware and IRQ/NMI-latched overflows. */
	kvm_pmu_drain_pending_ovf(vcpu);

	vcpu->arch.pmu.loaded_on_cpu = false;
	vcpu->arch.pmu.multiplex_enables = false;
	vcpu->arch.pmu.ovf32_mask = 0;
	kvm_arm_setup_mdcr_el2(vcpu);
	isb();

	local_daif_restore(daif);

	if (release_counters)
		kvm_pmu_set_guest_counters(pmu, 0);
	local_irq_restore(flags);
	preempt_enable();
}

/**
 * kvm_pmu_put() - Put untrapped PMU registers
 * @vcpu: Pointer to struct kvm_vcpu
 *
 * Put all untrapped PMU registers from the PCPU into the VCPU. Mask
 * to only bits belonging to guest-reserved counters and leave
 * host-reserved counters alone in bitmask registers.
 */
void kvm_pmu_put(struct kvm_vcpu *vcpu)
{
	bool release = !vcpu_get_flag(vcpu, IN_NESTED_ERET) &&
		       !vcpu_get_flag(vcpu, IN_NESTED_EXCEPTION);

	__kvm_pmu_put(vcpu, release);
}

/**
 * kvm_pmu_direct_swinc() - Emulate trapped PMSWINC_EL0 writes
 * @vcpu: Pointer to vcpu struct
 * @val: Accessible counter bitmask written to PMSWINC_EL0
 *
 * Executing MSR PMSWINC_EL0 at physical EL2 is ignored by hardware because
 * physical MDCR_EL2.HPMD is set and guest PMEVTYPER<n>_EL0.NSH is cleared.
 * Flush live hardware state if loaded, apply kvm_pmu_software_increment(),
 * and reload hardware.
 */
void kvm_pmu_direct_swinc(struct kvm_vcpu *vcpu, u64 val)
{
	bool was_loaded;

	guard(preempt)();

	val &= kvm_vcpu_pmu_guest_counter_mask(vcpu) &
	       ~BIT_ULL(ARMV8_PMU_CYCLE_IDX);
	if (!val)
		return;

	was_loaded = kvm_pmu_part_on_cpu(vcpu);
	if (was_loaded)
		__kvm_pmu_put(vcpu, false);

	kvm_pmu_software_increment(vcpu, val);

	if (was_loaded)
		__kvm_pmu_load(vcpu, false);

	if (kvm_pmu_part_overflow_status(vcpu))
		kvm_make_request(KVM_REQ_IRQ_PENDING, vcpu);
}

/**
 * kvm_pmu_reload_part() - Reload partitioned PMU traps, filters, and state
 * @vcpu: Pointer to struct kvm_vcpu
 *
 * Refresh fine-grained traps, MDCR_EL2 trap bits, event filters, enable
 * multiplexing, and 32-bit overflow bias without releasing the host counter
 * reservation when the partitioned PMU is already loaded on the CPU.
 */
void kvm_pmu_reload_part(struct kvm_vcpu *vcpu)
{
	u64 mask = kvm_pmu_implemented_counter_mask(vcpu);
	bool was_loaded;

	guard(preempt)();

	was_loaded = vcpu->arch.pmu.loaded_on_cpu;
	if (was_loaded)
		__kvm_pmu_put(vcpu, false);
	else
		kvm_pmu_drain_pending_ovf(vcpu);

	if (!kvm_has_feat(vcpu->kvm, ID_AA64DFR0_EL1, PMUVer, V3P5))
		__vcpu_rmw_sys_reg(vcpu, PMCR_EL0, &=, ~ARMV8_PMU_PMCR_LP);

	__vcpu_rmw_sys_reg(vcpu, PMOVSSET_EL0, &=, mask);
	__vcpu_rmw_sys_reg(vcpu, PMINTENSET_EL1, &=, mask);
	__vcpu_rmw_sys_reg(vcpu, PMCNTENSET_EL0, &=, mask);

	kvm_vcpu_load_fgt(vcpu);
	if (vcpu == kvm_get_running_vcpu() && has_vhe() &&
	    cpus_have_final_cap(ARM64_HAS_FGT)) {
		write_sysreg_s(*vcpu_fgt(vcpu, HDFGRTR_EL2), SYS_HDFGRTR_EL2);
		write_sysreg_s(*vcpu_fgt(vcpu, HDFGWTR_EL2), SYS_HDFGWTR_EL2);
		isb();
	}

	if (was_loaded) {
		__kvm_pmu_load(vcpu, false);
	} else {
		bool hpme_active = (__vcpu_sys_reg(vcpu, MDCR_EL2) &
				    MDCR_EL2_HPME) &&
				   kvm_pmu_hyp_counter_mask(vcpu);

		if ((__vcpu_sys_reg(vcpu, PMCR_EL0) & ARMV8_PMU_PMCR_E) ||
		    hpme_active)
			kvm_pmu_set_guest_owned(vcpu);
		else if (kvm_pmu_get_access(vcpu) == VCPU_PMU_ACCESS_GUEST_OWNED)
			__kvm_pmu_load(vcpu, true);

		if (!vcpu->arch.pmu.loaded_on_cpu &&
		    vcpu == kvm_get_running_vcpu())
			kvm_arm_setup_mdcr_el2(vcpu);
	}
}

static void kvm_pmu_set_guest_owned(struct kvm_vcpu *vcpu)
{
	lockdep_assert_preemption_disabled();

	if (kvm_pmu_is_partitioned(vcpu->kvm) &&
	    vcpu == kvm_get_running_vcpu()) {
		vcpu->arch.pmu.access = VCPU_PMU_ACCESS_GUEST_OWNED;
		__kvm_pmu_load(vcpu, true);
	}
}

/**
 * kvm_pmu_handle_guest_irq() - Record IRQs in guest counters
 * @pmovsr: Overflow flags reported by driver
 *
 * Clear hardware overflow flags for guest-reserved counters and accumulate
 * them into pmovs_pending so vCPU context drains them into PMOVSSET_EL0
 * without modifying vcpu->arch.ctxt.sys_regs from interrupt/NMI context.
 */
void kvm_pmu_handle_guest_irq(u64 pmovsr)
{
	struct kvm_vcpu *vcpu = kvm_get_running_vcpu();
	u64 govf;

	if (!vcpu || !vcpu->arch.pmu.loaded_on_cpu)
		return;

	govf = pmovsr & kvm_vcpu_pmu_guest_counter_mask(vcpu);
	if (!govf)
		return;

	write_pmovsclr(govf);
	isb();
	atomic64_or(govf, &vcpu->arch.pmu.pmovs_pending);

	if (kvm_pmu_part_overflow_status(vcpu)) {
		kvm_make_request(KVM_REQ_IRQ_PENDING, vcpu);

		if (!in_nmi())
			kvm_vcpu_kick(vcpu);
		else
			irq_work_queue(&vcpu->arch.pmu.overflow_work);
	}
}

/**
 * kvm_pmu_part_overflow_status() - Determine if any guest counters have overflowed
 * @vcpu: Pointer to struct kvm_vcpu
 *
 * Determine if any guest counters have overflowed and therefore an
 * IRQ needs to be injected into the guest. Outside interrupt context,
 * drain live hardware overflows and pmovs_pending into shadow
 * PMOVSSET_EL0 so guest-visible state is architectural before entry.
 * If an overflow is detected while access is VCPU_PMU_ACCESS_FREE
 * (for example, after state restoration via KVM_SET_ONE_REG),
 * transition the vCPU to VCPU_PMU_ACCESS_GUEST_OWNED.
 *
 * Return: True if there was an overflow, false otherwise
 */
bool kvm_pmu_part_overflow_status(struct kvm_vcpu *vcpu)
{
	u64 mask = kvm_vcpu_pmu_guest_counter_mask(vcpu);
	u64 hyp_mask = kvm_pmu_hyp_counter_mask(vcpu);
	bool in_irq = in_hardirq() || in_nmi();
	bool irqs_saved = false;
	bool running = false;
	unsigned long flags = 0;
	u64 pmovs, pmint, pmcr, reg;
	bool overflow;

	if (!in_irq) {
		preempt_disable();
		running = vcpu == kvm_get_running_vcpu();
		if (kvm_pmu_part_on_cpu(vcpu)) {
			local_irq_save(flags);
			irqs_saved = true;
			if (vcpu->arch.pmu.ovf32_mask)
				kvm_pmu_part_rebias_ovf32(vcpu);
			kvm_pmu_drain_pending_ovf(vcpu);
		} else if (running) {
			kvm_pmu_drain_pending_ovf(vcpu);
		}
	} else if (kvm_pmu_part_on_cpu(vcpu)) {
		u64 hw_ovf = read_sysreg(pmovsset_el0) & mask;

		if (hw_ovf) {
			write_sysreg(hw_ovf, pmovsclr_el0);
			isb();
			atomic64_or(hw_ovf, &vcpu->arch.pmu.pmovs_pending);
		}
	}

	pmovs = atomic64_read(&vcpu->arch.pmu.pmovs_pending);
	if (in_irq || !running) {
		/* Pairs with smp_wmb() in kvm_pmu_drain_pending_ovf(). */
		smp_rmb();
	}
	pmovs |= READ_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMOVSSET_EL0));
	if (!(pmovs & mask)) {
		if (irqs_saved)
			local_irq_restore(flags);
		if (!in_irq)
			preempt_enable();
		return false;
	}

	if (kvm_pmu_part_on_cpu(vcpu)) {
		pmint = read_pmintenset();
		if (vcpu->arch.pmu.multiplex_enables)
			pmcr = READ_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt,
						      PMCR_EL0));
		else
			pmcr = read_pmcr();
	} else {
		pmint = READ_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt,
					       PMINTENSET_EL1));
		pmcr = READ_ONCE(ctxt_sys_reg(&vcpu->arch.ctxt, PMCR_EL0));
	}

	if (irqs_saved)
		local_irq_restore(flags);
	if (!in_irq)
		preempt_enable();

	reg = pmovs & pmint & mask;
	if (!(pmcr & ARMV8_PMU_PMCR_E))
		reg &= hyp_mask;
	if (hyp_mask && !(__vcpu_sys_reg(vcpu, MDCR_EL2) & MDCR_EL2_HPME))
		reg &= ~hyp_mask;

	overflow = !!reg;

	if (overflow && !in_irq &&
	    kvm_pmu_get_access(vcpu) == VCPU_PMU_ACCESS_FREE) {
		scoped_guard(preempt)
			kvm_pmu_set_guest_owned(vcpu);
	}

	return overflow;
}

/**
 * kvm_pmu_host_start() - Publish host PMU enablement and enable host counters
 *
 * On VHE hosts, record per-CPU host PMU enablement in kvm_host_data and enable
 * host counters atomically under DAIF masking so GICv3 pseudo-NMIs cannot leave
 * HOST_PMU_ENABLED out of sync with hardware. Toggle MDCR_EL2.HPME when a
 * partitioned guest owns the PMU on this CPU, or PMCR_EL0.E otherwise.
 *
 * Return: True if handled by KVM, false if caller should update PMCR_EL0.E
 */
bool kvm_pmu_host_start(void)
{
	struct kvm_vcpu *vcpu;
	unsigned long daif = 0;
	bool nmi;

	if (!has_vhe())
		return false;

	nmi = in_nmi();
	if (!nmi)
		daif = local_daif_save();

	host_data_set_flag(HOST_PMU_ENABLED);

	vcpu = kvm_get_running_vcpu();
	if (vcpu && kvm_pmu_part_on_cpu(vcpu)) {
		vcpu->arch.mdcr_el2 |= MDCR_EL2_HPME;
		isb();
		write_sysreg(vcpu->arch.mdcr_el2, mdcr_el2);
		isb();
	} else {
		u64 pmcr = (read_pmcr() & ARMV8_PMU_PMCR_MASK) |
			   ARMV8_PMU_PMCR_E;

		isb();
		write_pmcr(pmcr);
		isb();
	}

	if (!nmi)
		local_daif_restore(daif);
	return true;
}

/**
 * kvm_pmu_host_stop() - Clear host PMU enablement and disable host counters
 *
 * On VHE hosts, clear per-CPU host PMU enablement in kvm_host_data and disable
 * host counters atomically under DAIF masking so GICv3 pseudo-NMIs cannot leave
 * HOST_PMU_ENABLED out of sync with hardware. Clear MDCR_EL2.HPME when a
 * partitioned guest owns the PMU on this CPU, or PMCR_EL0.E otherwise.
 *
 * Return: True if handled by KVM, false if caller should update PMCR_EL0.E
 */
bool kvm_pmu_host_stop(void)
{
	struct kvm_vcpu *vcpu;
	unsigned long daif = 0;
	bool nmi;

	if (!has_vhe())
		return false;

	nmi = in_nmi();
	if (!nmi)
		daif = local_daif_save();

	host_data_clear_flag(HOST_PMU_ENABLED);

	vcpu = kvm_get_running_vcpu();
	if (vcpu && kvm_pmu_part_on_cpu(vcpu)) {
		vcpu->arch.mdcr_el2 &= ~MDCR_EL2_HPME;
		isb();
		write_sysreg(vcpu->arch.mdcr_el2, mdcr_el2);
		isb();
	} else {
		u64 pmcr = (read_pmcr() & ARMV8_PMU_PMCR_MASK) &
			   ~ARMV8_PMU_PMCR_E;

		isb();
		write_pmcr(pmcr);
		isb();
	}

	if (!nmi)
		local_daif_restore(daif);
	return true;
}
