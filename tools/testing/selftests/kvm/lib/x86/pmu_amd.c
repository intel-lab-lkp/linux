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

static u32 amd_guest_gp_pmc_msr(u8 idx)
{
	if (this_cpu_has(X86_FEATURE_PERFCTR_CORE))
		return MSR_F15H_PERF_CTR0 + 2 * idx;
	else
		return MSR_K7_PERFCTR0 + idx;
}

static u32 amd_guest_eventsel_msr(u8 idx)
{
	if (this_cpu_has(X86_FEATURE_PERFCTR_CORE))
		return MSR_F15H_PERF_CTL0 + 2 * idx;
	else
		return MSR_K7_EVNTSEL0 + idx;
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
}

const struct x86_pmu_info amd_pmu_info = {
	.INSTRUCTIONS_RETIRED = AMD_ZEN_INSTRUCTIONS_RETIRED,
	.BRANCHES_RETIRED = AMD_ZEN_BRANCHES_RETIRED,

	.guest_gp_pmc_msr = amd_guest_gp_pmc_msr,
	.guest_eventsel_msr = amd_guest_eventsel_msr,

	.init = amd_init_pmu,
};
