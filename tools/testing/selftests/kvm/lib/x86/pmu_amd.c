// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023, Tencent, Inc.
 */

#include <linux/kernel.h>

#include "kvm_util.h"
#include "processor.h"
#include "pmu.h"

const u64 amd_pmu_zen_events[] = {
	AMD_ZEN_CORE_CYCLES,
	AMD_ZEN_INSTRUCTIONS_RETIRED,
	AMD_ZEN_BRANCHES_RETIRED,
	AMD_ZEN_BRANCHES_MISPREDICTED,
};
kvm_static_assert(ARRAY_SIZE(amd_pmu_zen_events) == NR_AMD_ZEN_EVENTS);

static u32 __amd_gp_pmc_msr(bool perfctr_core, u8 idx)
{
	if (perfctr_core)
		return MSR_F15H_PERF_CTR0 + 2 * idx;
	else
		return MSR_K7_PERFCTR0 + idx;
}

static u32 amd_guest_gp_pmc_msr(u8 idx)
{
	return __amd_gp_pmc_msr(this_cpu_has(X86_FEATURE_PERFCTR_CORE), idx);
}

static u32 __amd_eventsel_msr(bool perfctr_core, u8 idx)
{
	if (perfctr_core)
		return MSR_F15H_PERF_CTL0 + 2 * idx;
	else
		return MSR_K7_EVNTSEL0 + idx;
}

static u32 amd_guest_eventsel_msr(u8 idx)
{
	return __amd_eventsel_msr(this_cpu_has(X86_FEATURE_PERFCTR_CORE), idx);
}

static bool amd_kvm_pmu_has_perfmon_v2(void)
{
	return kvm_cpu_has(X86_FEATURE_PERFMON_V2);
}

static bool amd_kvm_pmu_has_zen_events(void)
{
	return (host_cpu_is_amd && kvm_cpu_family() >= 0x17) ||
	       host_cpu_is_hygon;
}

static u32 amd_vcpu_gp_pmc_msr(struct kvm_vcpu *vcpu, u8 idx)
{
	return __amd_gp_pmc_msr(vcpu_cpuid_has(vcpu, X86_FEATURE_PERFCTR_CORE), idx);
}

static u32 amd_vcpu_eventsel_msr(struct kvm_vcpu *vcpu, u8 idx)
{
	return __amd_eventsel_msr(vcpu_cpuid_has(vcpu, X86_FEATURE_PERFCTR_CORE), idx);
}

static void amd_init_pmu(void)
{
	/*
	 * AMD Zen 3-5 CPUs occasionally overcount Instructions Retired
	 * (PMCx0C0), coinciding with a retired microcoded instruction
	 * (PMCx1C1) and retired microcode ops (PMCx1C2), with no extra
	 * branches (PMCx0C2).  Assume older Zen (Family 17h) and Hygon
	 * (Family 18h) CPUs are also affected.
	 */
	if (this_cpu_family() >= 0x17)
		pmu_errata_mask = BIT_ULL(INSTRUCTIONS_RETIRED_OVERCOUNT);

	pmu_info.nr_gp_counters_prop = X86_PROPERTY_NR_PERFCTR_CORE;
}

const struct x86_pmu_info amd_pmu_info = {
	.PERF_GLOBAL_CTRL = MSR_AMD64_PERF_CNTR_GLOBAL_CTL,
	.PERF_GLOBAL_STATUS = MSR_AMD64_PERF_CNTR_GLOBAL_STATUS,
	.PERF_GLOBAL_STATUS_CLR = MSR_AMD64_PERF_CNTR_GLOBAL_STATUS_CLR,
	.INSTRUCTIONS_RETIRED = AMD_ZEN_INSTRUCTIONS_RETIRED,
	.BRANCHES_RETIRED = AMD_ZEN_BRANCHES_RETIRED,
	.GP_COUNTER_BITS = 48,

	.counts_vmentry_in_guest = true,
	.global_ctrl_rsvd_gp = false,
	.lvtpc_masked_on_pmi = false,

	.guest_gp_pmc_msr = amd_guest_gp_pmc_msr,
	.guest_eventsel_msr = amd_guest_eventsel_msr,

	.init = amd_init_pmu,
	.vcpu_gp_pmc_msr = amd_vcpu_gp_pmc_msr,
	.vcpu_eventsel_msr = amd_vcpu_eventsel_msr,
	.kvm_has_global_ctrl = amd_kvm_pmu_has_perfmon_v2,
	.kvm_has_insns_retired = amd_kvm_pmu_has_zen_events,
	.kvm_has_branches_retired = amd_kvm_pmu_has_zen_events,
};
