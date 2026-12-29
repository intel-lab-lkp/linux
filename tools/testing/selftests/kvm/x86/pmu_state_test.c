// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026, Google LLC.
 */
#include <x86intrin.h>

#include "kvm_util.h"
#include "pmu.h"
#include "processor.h"

#define PMC			0
#define OVERFLOW_LOOPS		64

#define GUEST_PMC_MAGIC		0x4444
#define HOST_PMC_MAGIC		0x5555

static u64 active_pmc_eventsel(void)
{
	return ARCH_PERFMON_EVENTSEL_ENABLE | ARCH_PERFMON_EVENTSEL_OS |
	       pmu_info.INSTRUCTIONS_RETIRED;
}

static void guest_code(void)
{
	u32 pmc_msr = guest_pmc_msr(PMC);
	u32 eventsel_msr = guest_eventsel_msr(PMC);

	wrmsr(pmu_global_ctrl_msr(), 0);
	wrmsr(pmu_global_status_clr_msr(), rdmsr(pmu_global_status_msr()));

	/*
	 * Stage 0: stopped counter with a known guest-written value.  Bit 32 is
	 * set to test full-width guest writes on MSR_IA32_PMC0 and AMD, while
	 * legacy MSR_IA32_PERFCTR0 ignores bits 63:32 and sign-extends bit 31
	 * (which is 0).
	 */
	wrmsr(pmc_msr, BIT_ULL(32) | GUEST_PMC_MAGIC);

	/* Host verifies the stopped counter's guest-written value. */
	GUEST_SYNC(0);

	/*
	 * Stage 1: preload all-ones and run OVERFLOW_LOOPS iterations so the
	 * first counted instruction wraps the counter and sets PMC's overflow
	 * bit in GLOBAL_STATUS without generating a PMI (EVENTSEL_INT is
	 * clear), leaving the counter active across GUEST_SYNC(1).
	 *
	 * Writing pmu_counter_mask(PMC) works on legacy MSR_IA32_PERFCTR0
	 * too because bit 31 is set and sign-extends back to all-ones.
	 */
	wrmsr(pmc_msr, pmu_counter_mask(PMC));
	wrmsr(eventsel_msr, active_pmc_eventsel());
	wrmsr(pmu_global_ctrl_msr(), BIT_ULL(PMC));
	__asm__ __volatile__("loop ." : "+c"((int){OVERFLOW_LOOPS}));

	/*
	 * Host verifies active overflow state, clears controls/status, and
	 * writes BIT_ULL(33) | HOST_PMC_MAGIC.
	 */
	GUEST_SYNC(1);

	GUEST_ASSERT_EQ(rdmsr(pmu_global_ctrl_msr()), 0);
	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);
	GUEST_ASSERT_EQ(rdmsr(eventsel_msr), 0);
	GUEST_ASSERT_EQ(rdmsr(pmc_msr), BIT_ULL(33) | HOST_PMC_MAGIC);
	GUEST_ASSERT_EQ(_rdpmc(PMC), BIT_ULL(33) | HOST_PMC_MAGIC);

	/*
	 * Stage 2: host sets PMC's overflow bit in GLOBAL_STATUS via
	 * KVM_SET_MSRS; verify it is visible to the guest and clearable via
	 * GLOBAL_STATUS_CLR.
	 */
	GUEST_SYNC(2);

	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), BIT_ULL(PMC));
	wrmsr(pmu_global_status_clr_msr(), BIT_ULL(PMC));
	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);

	GUEST_DONE();
}

static void handle_sync(struct kvm_vcpu *vcpu, int stage)
{
	u32 pmc_msr = vcpu_pmc_msr(vcpu, PMC);
	u32 eventsel_msr = vcpu_eventsel_msr(vcpu, PMC);
	u64 expected_guest_val, val;

	switch (stage) {
	case 0:
		/*
		 * Guest writes to legacy MSR_IA32_PERFCTR0 ignore bits 63:32
		 * and sign-extend bit 31 (0 here), so bit 32 must be dropped.
		 */
		if (pmc_msr == MSR_IA32_PERFCTR0)
			expected_guest_val = GUEST_PMC_MAGIC;
		else
			expected_guest_val = BIT_ULL(32) | GUEST_PMC_MAGIC;

		TEST_ASSERT_EQ(vcpu_get_msr(vcpu, pmc_msr), expected_guest_val);
		break;
	case 1:
		TEST_ASSERT_EQ(vcpu_get_msr(vcpu, eventsel_msr),
			       active_pmc_eventsel());
		TEST_ASSERT_EQ(vcpu_get_msr(vcpu, pmu_global_ctrl_msr()),
			       BIT_ULL(PMC));
		TEST_ASSERT(vcpu_get_msr(vcpu, pmu_global_status_msr()) &
			    BIT_ULL(PMC),
			    "Expected GLOBAL_STATUS bit %u to be set after overflow",
			    PMC);

		/*
		 * The first counted instruction wraps all-ones to 0, so at
		 * least OVERFLOW_LOOPS - 1 instructions are counted after wrap.
		 */
		val = vcpu_get_msr(vcpu, pmc_msr);
		TEST_ASSERT(val >= OVERFLOW_LOOPS - 1 &&
			    val < pmu_counter_mask(PMC),
			    "Expected wrapped PMC count in [%u, 0x%lx), got 0x%lx",
			    OVERFLOW_LOOPS - 1, pmu_counter_mask(PMC), val);

		vcpu_set_msr(vcpu, pmu_global_ctrl_msr(), 0);
		vcpu_set_msr(vcpu, pmu_global_status_msr(), 0);
		vcpu_set_msr(vcpu, eventsel_msr, 0);

		/*
		 * Bit 33 verifies host-initiated KVM_SET_MSRS writes full-width
		 * values even through legacy MSR_IA32_PERFCTR0.
		 */
		vcpu_set_msr(vcpu, pmc_msr, BIT_ULL(33) | HOST_PMC_MAGIC);
		break;
	case 2:
		vcpu_set_msr(vcpu, pmu_global_status_msr(), BIT_ULL(PMC));
		break;
	default:
		TEST_FAIL("Unexpected stage: %d", stage);
	}
}

static void test_live_pmu_state(bool fw_writes)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	int stage = 0;

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	if (kvm_cpu_has(X86_FEATURE_PDCM))
		vcpu_set_msr(vcpu, MSR_IA32_PERF_CAPABILITIES,
			     fw_writes ? PMU_CAP_FW_WRITES : 0);

	for (;;) {
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			break;
		case UCALL_SYNC:
			TEST_ASSERT_EQ(uc.args[1], stage);
			handle_sync(vcpu, stage++);
			break;
		case UCALL_DONE:
			TEST_ASSERT_EQ(stage, 3);
			goto done;
		default:
			TEST_FAIL("Unexpected ucall: %lu", uc.cmd);
		}
	}

done:
	kvm_vm_free(vm);
}

static void test_global_ctrl_rsvd_bits(u8 nr_gp_counters)
{
	int expected_nr_msr_writes = pmu_info.global_ctrl_rsvd_gp ? 0 : 1;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	int r;

	vm = vm_create_with_one_vcpu(&vcpu, NULL);
	vcpu_set_pmu_nr_gp_counters(vcpu, nr_gp_counters);

	/*
	 * Host writes of reserved bits in GLOBAL_CTRL are rejected on Intel,
	 * whereas AMD ignores reserved bits without making them sticky.
	 */
	vcpu_set_msr(vcpu, pmu_global_ctrl_msr(), 0);
	r = _vcpu_set_msr(vcpu, pmu_global_ctrl_msr(), BIT_ULL(nr_gp_counters));
	TEST_ASSERT_EQ(r, expected_nr_msr_writes);
	TEST_ASSERT_EQ(vcpu_get_msr(vcpu, pmu_global_ctrl_msr()), 0);

	kvm_vm_free(vm);
}

int main(int argc, char *argv[])
{
	u8 nr_host_gp_counters;

	TEST_REQUIRE(kvm_is_pmu_enabled());
	TEST_REQUIRE(kvm_pmu_has_global_ctrl());
	TEST_REQUIRE(kvm_pmu_nr_gp_counters() >= 1);
	TEST_REQUIRE(kvm_pmu_has_insns_retired());
	TEST_REQUIRE(pmu_info.GP_COUNTER_BITS > 33);

	test_live_pmu_state(false);
	if (kvm_cpu_has(X86_FEATURE_PDCM))
		test_live_pmu_state(true);

	nr_host_gp_counters = kvm_pmu_nr_gp_counters();
	if (nr_host_gp_counters > 1)
		test_global_ctrl_rsvd_bits(nr_host_gp_counters - 1);

	return 0;
}
