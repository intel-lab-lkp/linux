// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023, Tencent, Inc.
 */

#include <linux/kernel.h>

#include "kvm_util.h"
#include "processor.h"
#include "pmu.h"

const u64 intel_pmu_arch_events[] = {
	INTEL_ARCH_CPU_CYCLES,
	INTEL_ARCH_INSTRUCTIONS_RETIRED,
	INTEL_ARCH_REFERENCE_CYCLES,
	INTEL_ARCH_LLC_REFERENCES,
	INTEL_ARCH_LLC_MISSES,
	INTEL_ARCH_BRANCHES_RETIRED,
	INTEL_ARCH_BRANCHES_MISPREDICTED,
	INTEL_ARCH_TOPDOWN_SLOTS,
	INTEL_ARCH_TOPDOWN_BE_BOUND,
	INTEL_ARCH_TOPDOWN_BAD_SPEC,
	INTEL_ARCH_TOPDOWN_FE_BOUND,
	INTEL_ARCH_TOPDOWN_RETIRING,
	INTEL_ARCH_LBR_INSERTS,
};
kvm_static_assert(ARRAY_SIZE(intel_pmu_arch_events) == NR_INTEL_ARCH_EVENTS);

/*
 * For Intel Atom CPUs, the PMU events "Instruction Retired" or
 * "Branch Instruction Retired" may be overcounted for some certain
 * instructions, like FAR CALL/JMP, RETF, IRET, VMENTRY/VMEXIT/VMPTRLD
 * and complex SGX/SMX/CSTATE instructions/flows.
 *
 * The detailed information can be found in the errata (section SRF7):
 * https://edc.intel.com/content/www/us/en/design/products-and-solutions/processors-and-chipsets/sierra-forest/xeon-6700-series-processor-with-e-cores-specification-update/errata-details/
 *
 * For the Atom platforms before Sierra Forest (including Sierra Forest),
 * Both 2 events "Instruction Retired" and "Branch Instruction Retired" would
 * be overcounted on these certain instructions, but for Clearwater Forest
 * only "Instruction Retired" event is overcounted on these instructions.
 */
static u64 intel_get_pmu_errata(void)
{
	if (!this_cpu_is_intel())
		return 0;

	if (this_cpu_family() != 0x6)
		return 0;

	switch (this_cpu_model()) {
	case 0xDD: /* Clearwater Forest */
		return BIT_ULL(INSTRUCTIONS_RETIRED_OVERCOUNT);
	case 0xAF: /* Sierra Forest */
	case 0x4D: /* Avaton, Rangely */
	case 0x5F: /* Denverton */
	case 0x86: /* Jacobsville */
		return BIT_ULL(INSTRUCTIONS_RETIRED_OVERCOUNT) |
		       BIT_ULL(BRANCHES_RETIRED_OVERCOUNT);
	default:
		return 0;
	}
}

static u32 __intel_gp_pmc_msr(bool fw_writes, u8 idx)
{
	if (fw_writes)
		return MSR_IA32_PMC0 + idx;
	else
		return MSR_IA32_PERFCTR0 + idx;
}

static u32 intel_guest_gp_pmc_msr(u8 idx)
{
	bool fw_writes = this_cpu_has(X86_FEATURE_PDCM) &&
			 (rdmsr(MSR_IA32_PERF_CAPABILITIES) & PMU_CAP_FW_WRITES);

	return __intel_gp_pmc_msr(fw_writes, idx);
}

static u32 intel_guest_eventsel_msr(u8 idx)
{
	return MSR_P6_EVNTSEL0 + idx;
}

static bool intel_kvm_pmu_has_global_ctrl(void)
{
	return kvm_cpu_has_p(X86_PROPERTY_PMU_VERSION) &&
	       kvm_cpu_property(X86_PROPERTY_PMU_VERSION) >= 2;
}

static bool intel_kvm_pmu_has_insns_retired(void)
{
	return kvm_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED);
}

static bool intel_kvm_pmu_has_branches_retired(void)
{
	return kvm_pmu_has(X86_PMU_FEATURE_BRANCH_INSNS_RETIRED);
}

static u32 intel_vcpu_gp_pmc_msr(struct kvm_vcpu *vcpu, u8 idx)
{
	bool fw_writes = vcpu_cpuid_has(vcpu, X86_FEATURE_PDCM) &&
			 (vcpu_get_msr(vcpu, MSR_IA32_PERF_CAPABILITIES) &
			  PMU_CAP_FW_WRITES);

	return __intel_gp_pmc_msr(fw_writes, idx);
}

static u32 intel_vcpu_eventsel_msr(struct kvm_vcpu *vcpu, u8 idx)
{
	return MSR_P6_EVNTSEL0 + idx;
}

static void intel_init_pmu(void)
{
	pmu_errata_mask = intel_get_pmu_errata();
	pmu_info.nr_gp_counters_prop = X86_PROPERTY_PMU_NR_GP_COUNTERS;
	if (this_cpu_has_p(X86_PROPERTY_PMU_GP_COUNTERS_BIT_WIDTH))
		pmu_info.GP_COUNTER_BITS =
			this_cpu_property(X86_PROPERTY_PMU_GP_COUNTERS_BIT_WIDTH);
	if (this_cpu_has_p(X86_PROPERTY_PMU_FIXED_COUNTERS_BIT_WIDTH))
		pmu_info.FIXED_COUNTER_BITS =
			this_cpu_property(X86_PROPERTY_PMU_FIXED_COUNTERS_BIT_WIDTH);
	/*
	 * Early Intel PMU v2 CPUs (Core 2) report 0 in CPUID.0Ah.EDX even
	 * though 3 fixed counters exist at the GP counter width.
	 */
	if (!pmu_info.FIXED_COUNTER_BITS)
		pmu_info.FIXED_COUNTER_BITS = pmu_info.GP_COUNTER_BITS;
}

const struct x86_pmu_info intel_pmu_info = {
	.PERF_GLOBAL_CTRL = MSR_CORE_PERF_GLOBAL_CTRL,
	.PERF_GLOBAL_STATUS = MSR_CORE_PERF_GLOBAL_STATUS,
	.PERF_GLOBAL_STATUS_CLR = MSR_CORE_PERF_GLOBAL_OVF_CTRL,
	.INSTRUCTIONS_RETIRED = INTEL_ARCH_INSTRUCTIONS_RETIRED,
	.BRANCHES_RETIRED = INTEL_ARCH_BRANCHES_RETIRED,

	.counts_vmentry_in_guest = false,
	.global_ctrl_rsvd_gp = true,
	.lvtpc_masked_on_pmi = true,

	.guest_gp_pmc_msr = intel_guest_gp_pmc_msr,
	.guest_eventsel_msr = intel_guest_eventsel_msr,

	.init = intel_init_pmu,
	.vcpu_gp_pmc_msr = intel_vcpu_gp_pmc_msr,
	.vcpu_eventsel_msr = intel_vcpu_eventsel_msr,
	.kvm_has_global_ctrl = intel_kvm_pmu_has_global_ctrl,
	.kvm_has_insns_retired = intel_kvm_pmu_has_insns_retired,
	.kvm_has_branches_retired = intel_kvm_pmu_has_branches_retired,
};
