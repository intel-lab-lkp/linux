/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2023, Tencent, Inc.
 */
#ifndef SELFTEST_KVM_PMU_H
#define SELFTEST_KVM_PMU_H

#include <stdbool.h>

#include <linux/types.h>
#include <linux/bits.h>

#include "processor.h"

#define KVM_PMU_EVENT_FILTER_MAX_EVENTS			300

/*
 * Encode an eventsel+umask pair into event-select MSR format.  Note, this is
 * technically AMD's format, as Intel's format only supports 8 bits for the
 * event selector, i.e. doesn't use bits 24:16 for the selector.  But, OR-ing
 * in '0' is a nop and won't clobber the CMASK.
 */
#define RAW_EVENT(eventsel, umask) (((eventsel & 0xf00UL) << 24) |	\
				    ((eventsel) & 0xff) |		\
				    ((umask) & 0xff) << 8)

/*
 * These are technically Intel's definitions, but except for CMASK (see above),
 * AMD's layout is compatible with Intel's.
 */
#define ARCH_PERFMON_EVENTSEL_EVENT		GENMASK_ULL(7, 0)
#define ARCH_PERFMON_EVENTSEL_UMASK		GENMASK_ULL(15, 8)
#define ARCH_PERFMON_EVENTSEL_USR		BIT_ULL(16)
#define ARCH_PERFMON_EVENTSEL_OS		BIT_ULL(17)
#define ARCH_PERFMON_EVENTSEL_EDGE		BIT_ULL(18)
#define ARCH_PERFMON_EVENTSEL_PIN_CONTROL	BIT_ULL(19)
#define ARCH_PERFMON_EVENTSEL_INT		BIT_ULL(20)
#define ARCH_PERFMON_EVENTSEL_ANY		BIT_ULL(21)
#define ARCH_PERFMON_EVENTSEL_ENABLE		BIT_ULL(22)
#define ARCH_PERFMON_EVENTSEL_INV		BIT_ULL(23)
#define ARCH_PERFMON_EVENTSEL_CMASK		GENMASK_ULL(31, 24)

/*
 * These are AMD-specific bits.
 */
#define AMD64_EVENTSEL_GUESTONLY		BIT_ULL(40)
#define AMD64_EVENTSEL_HOSTONLY			BIT_ULL(41)

/* RDPMC control flags, Intel only. */
#define INTEL_RDPMC_METRICS			BIT_ULL(29)
#define INTEL_RDPMC_FIXED			BIT_ULL(30)
#define INTEL_RDPMC_FAST			BIT_ULL(31)

/* Fixed PMC controls, Intel only. */
#define FIXED_PMC_GLOBAL_CTRL_ENABLE(_idx)	BIT_ULL((32 + (_idx)))

#define FIXED_PMC_KERNEL			BIT_ULL(0)
#define FIXED_PMC_USER				BIT_ULL(1)
#define FIXED_PMC_ANYTHREAD			BIT_ULL(2)
#define FIXED_PMC_ENABLE_PMI			BIT_ULL(3)
#define FIXED_PMC_NR_BITS			4
#define FIXED_PMC_CTRL(_idx, _val)		((_val) << ((_idx) * FIXED_PMC_NR_BITS))

#define PMU_CAP_FW_WRITES			BIT_ULL(13)
#define PMU_CAP_LBR_FMT				0x3f

#define	INTEL_ARCH_CPU_CYCLES			RAW_EVENT(0x3c, 0x00)
#define	INTEL_ARCH_INSTRUCTIONS_RETIRED		RAW_EVENT(0xc0, 0x00)
#define	INTEL_ARCH_REFERENCE_CYCLES		RAW_EVENT(0x3c, 0x01)
#define	INTEL_ARCH_LLC_REFERENCES		RAW_EVENT(0x2e, 0x4f)
#define	INTEL_ARCH_LLC_MISSES			RAW_EVENT(0x2e, 0x41)
#define	INTEL_ARCH_BRANCHES_RETIRED		RAW_EVENT(0xc4, 0x00)
#define	INTEL_ARCH_BRANCHES_MISPREDICTED	RAW_EVENT(0xc5, 0x00)
#define	INTEL_ARCH_TOPDOWN_SLOTS		RAW_EVENT(0xa4, 0x01)
#define	INTEL_ARCH_TOPDOWN_BE_BOUND		RAW_EVENT(0xa4, 0x02)
#define	INTEL_ARCH_TOPDOWN_BAD_SPEC		RAW_EVENT(0x73, 0x00)
#define	INTEL_ARCH_TOPDOWN_FE_BOUND		RAW_EVENT(0x9c, 0x01)
#define	INTEL_ARCH_TOPDOWN_RETIRING		RAW_EVENT(0xc2, 0x02)
#define	INTEL_ARCH_LBR_INSERTS			RAW_EVENT(0xe4, 0x01)

#define	AMD_ZEN_CORE_CYCLES			RAW_EVENT(0x76, 0x00)
#define	AMD_ZEN_INSTRUCTIONS_RETIRED		RAW_EVENT(0xc0, 0x00)
#define	AMD_ZEN_BRANCHES_RETIRED		RAW_EVENT(0xc2, 0x00)
#define	AMD_ZEN_BRANCHES_MISPREDICTED		RAW_EVENT(0xc3, 0x00)

/*
 * Note!  The order and thus the index of the architectural events matters as
 * support for each event is enumerated via CPUID using the index of the event.
 */
enum intel_pmu_architectural_events {
	INTEL_ARCH_CPU_CYCLES_INDEX,
	INTEL_ARCH_INSTRUCTIONS_RETIRED_INDEX,
	INTEL_ARCH_REFERENCE_CYCLES_INDEX,
	INTEL_ARCH_LLC_REFERENCES_INDEX,
	INTEL_ARCH_LLC_MISSES_INDEX,
	INTEL_ARCH_BRANCHES_RETIRED_INDEX,
	INTEL_ARCH_BRANCHES_MISPREDICTED_INDEX,
	INTEL_ARCH_TOPDOWN_SLOTS_INDEX,
	INTEL_ARCH_TOPDOWN_BE_BOUND_INDEX,
	INTEL_ARCH_TOPDOWN_BAD_SPEC_INDEX,
	INTEL_ARCH_TOPDOWN_FE_BOUND_INDEX,
	INTEL_ARCH_TOPDOWN_RETIRING_INDEX,
	INTEL_ARCH_LBR_INSERTS_INDEX,
	NR_INTEL_ARCH_EVENTS,
};

enum amd_pmu_zen_events {
	AMD_ZEN_CORE_CYCLES_INDEX,
	AMD_ZEN_INSTRUCTIONS_INDEX,
	AMD_ZEN_BRANCHES_INDEX,
	AMD_ZEN_BRANCH_MISSES_INDEX,
	NR_AMD_ZEN_EVENTS,
};

extern const u64 intel_pmu_arch_events[];
extern const u64 amd_pmu_zen_events[];

enum pmu_errata {
	INSTRUCTIONS_RETIRED_OVERCOUNT,
	BRANCHES_RETIRED_OVERCOUNT,
};

struct x86_pmu_info {
	u32 PERF_GLOBAL_CTRL;
	u32 PERF_GLOBAL_STATUS;
	u32 PERF_GLOBAL_STATUS_CLR;
	u64 INSTRUCTIONS_RETIRED;
	u64 BRANCHES_RETIRED;
	u8 GP_COUNTER_BITS;
	u8 FIXED_COUNTER_BITS;

	bool counts_vmentry_in_guest;
	bool global_ctrl_rsvd_gp;
	bool lvtpc_masked_on_pmi;

	struct kvm_x86_cpu_property nr_gp_counters_prop;

	/* Guest-only callbacks querying the guest's CPUID and MSRs. */
	u32 (*guest_gp_pmc_msr)(u8 idx);
	u32 (*guest_eventsel_msr)(u8 idx);

	/* Host-only callbacks; never call from guest. */
	void (*init)(void);
	u32 (*vcpu_gp_pmc_msr)(struct kvm_vcpu *vcpu, u8 idx);
	u32 (*vcpu_eventsel_msr)(struct kvm_vcpu *vcpu, u8 idx);
	bool (*kvm_has_global_ctrl)(void);
	bool (*kvm_has_insns_retired)(void);
	bool (*kvm_has_branches_retired)(void);
};

extern u64 pmu_errata_mask;
extern struct x86_pmu_info pmu_info;
extern const struct x86_pmu_info amd_pmu_info;
extern const struct x86_pmu_info intel_pmu_info;

void kvm_init_pmu(void);
bool host_can_open_perf_event(int cpu);

static inline bool this_pmu_has_errata(enum pmu_errata errata)
{
	return pmu_errata_mask & BIT_ULL(errata);
}

/*
 * Unified counter index: GP counters use 0..N-1, and Intel fixed counters
 * start at 32 (matching PERF_GLOBAL_CTRL/STATUS bit layout).
 */
#define PMU_FIXED_PMC_BASE		32
#define PMU_FIXED_PMC(_idx)		(PMU_FIXED_PMC_BASE + (_idx))

static inline bool is_fixed_pmc(u32 pmc)
{
	return pmc >= PMU_FIXED_PMC_BASE;
}

static inline u32 guest_pmc_msr(u32 pmc)
{
	if (is_fixed_pmc(pmc))
		return MSR_CORE_PERF_FIXED_CTR0 + pmc - PMU_FIXED_PMC_BASE;
	return pmu_info.guest_gp_pmc_msr(pmc);
}

static inline u32 guest_eventsel_msr(u32 pmc)
{
	GUEST_ASSERT(!is_fixed_pmc(pmc));
	return pmu_info.guest_eventsel_msr(pmc);
}

static inline u32 vcpu_pmc_msr(struct kvm_vcpu *vcpu, u32 pmc)
{
	if (is_fixed_pmc(pmc))
		return MSR_CORE_PERF_FIXED_CTR0 + pmc - PMU_FIXED_PMC_BASE;
	return pmu_info.vcpu_gp_pmc_msr(vcpu, pmc);
}

static inline u32 vcpu_eventsel_msr(struct kvm_vcpu *vcpu, u32 pmc)
{
	TEST_ASSERT(!is_fixed_pmc(pmc), "Fixed PMC %u has no EVNTSEL MSR", pmc);
	return pmu_info.vcpu_eventsel_msr(vcpu, pmc);
}

static inline u32 pmu_global_ctrl_msr(void)
{
	return pmu_info.PERF_GLOBAL_CTRL;
}

static inline u32 pmu_global_status_msr(void)
{
	return pmu_info.PERF_GLOBAL_STATUS;
}

static inline u32 pmu_global_status_clr_msr(void)
{
	return pmu_info.PERF_GLOBAL_STATUS_CLR;
}

static inline u64 pmu_counter_mask(u32 pmc)
{
	u8 bits = is_fixed_pmc(pmc) ? pmu_info.FIXED_COUNTER_BITS :
				      pmu_info.GP_COUNTER_BITS;

	if (!bits)
		return 0;

	return GENMASK_ULL(bits - 1, 0);
}

/*
 * On AMD, leaf 0x80000022 only exists with PerfMonV2.  Pre-PerfMonV2 CPUs
 * aren't supported here as no current tests need it (they also require
 * PERF_GLOBAL_CTRL), so assert that the property is present.
 */
static inline u8 kvm_pmu_nr_gp_counters(void)
{
	TEST_ASSERT(kvm_cpu_has_p(pmu_info.nr_gp_counters_prop),
		    "GP counter count CPUID property unavailable");
	return kvm_cpu_property(pmu_info.nr_gp_counters_prop);
}

static inline void vcpu_set_pmu_nr_gp_counters(struct kvm_vcpu *vcpu, u8 nr)
{
	TEST_ASSERT(kvm_cpu_has_p(pmu_info.nr_gp_counters_prop),
		    "GP counter count CPUID property unavailable");
	vcpu_set_cpuid_property(vcpu, pmu_info.nr_gp_counters_prop, nr);
}

static inline u8 this_pmu_nr_gp_counters(void)
{
	GUEST_ASSERT(this_cpu_has_p(pmu_info.nr_gp_counters_prop));
	return this_cpu_property(pmu_info.nr_gp_counters_prop);
}

static inline bool kvm_pmu_has_global_ctrl(void)
{
	return pmu_info.kvm_has_global_ctrl();
}

static inline bool kvm_pmu_has_insns_retired(void)
{
	return pmu_info.kvm_has_insns_retired();
}

static inline bool kvm_pmu_has_branches_retired(void)
{
	return pmu_info.kvm_has_branches_retired();
}

/*
 * Allow up to 50us (polled in 1us steps) for hardware overflow PMI delivery,
 * matching the bound the host AMD perf driver uses to wait for an overflow NMI.
 */
#define PMI_WAIT_USEC		50

#endif /* SELFTEST_KVM_PMU_H */
