// SPDX-License-Identifier: GPL-2.0-only
/*
 * KVM nested SVM PMU Host-Only/Guest-Only test
 *
 * Copyright (C) 2026, Google LLC.
 *
 * Test that KVM correctly virtualizes the AMD PMU Host-Only (bit 41) and
 * Guest-Only (bit 40) event selector bits across all SVM state
 * transitions.
 *
 * Programs 4 PMCs simultaneously with all combinations of Host-Only and
 * Guest-Only bits, then verifies correct counting behavior with different
 * combinations of EFER.SVME and host/guest mode -- as well as event filtering.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "svm_util.h"
#include "pmu.h"

#define EVENTSEL_RETIRED_INSNS	(ARCH_PERFMON_EVENTSEL_OS |	\
				 ARCH_PERFMON_EVENTSEL_USR |	\
				 ARCH_PERFMON_EVENTSEL_ENABLE |	\
				 AMD_ZEN_INSTRUCTIONS_RETIRED)

/* PMC configurations: index corresponds to Host-Only | Guest-Only bits */
#define PMC_NONE	0  /* Neither bit set */
#define PMC_G		1  /* Guest-Only bit set */
#define PMC_H		2  /* Host-Only bit set */
#define PMC_HG		3  /* Both bits set */
#define NR_PMCS		4

#define NR_LOOPS	1000

/*
 * Count NOPs in hardware, CPUIDs handled directly by KVM, and forced-emulation
 * NOPs that exercise KVM's full instruction emulator.
 */
enum { MODE_NOP, MODE_CPUID, MODE_FEP_NOP, NR_MODES };

static int mode;
static uint64_t l2_deltas[NR_PMCS];

/* Zero EAX/ECX so CPUID runs leaf/subleaf 0; clobber E[ABCD]X for CPUID. */
#define RUN_INSN_LOOP(insn)						\
do {									\
	__asm__ __volatile__("mov $" __stringify(NR_LOOPS) ", %%r9d\n\t"\
			     "1:\n\t"					\
			     "xor %%eax, %%eax\n\t"			\
			     "xor %%ecx, %%ecx\n\t"			\
			     insn "\n\t"				\
			     "dec %%r9d\n\t"				\
			     "jnz 1b"					\
			     ::: "eax", "ebx", "ecx", "edx", "r9", "cc");\
} while (0)
#define INSNS_PER_LOOP	5 /* 2 * xor + insn + dec + jnz */

enum sync_cmd {
	SYNC_SET_FILTER,
	SYNC_SET_SVME,
};

static __always_inline void run_instruction_loop(void)
{
	if (mode == MODE_CPUID)
		RUN_INSN_LOOP("cpuid");
	else if (mode == MODE_FEP_NOP)
		RUN_INSN_LOOP(KVM_FEP "nop");
	else
		RUN_INSN_LOOP("nop");
}

static __always_inline void read_counters(uint64_t *counts)
{
	int i;

	for (i = 0; i < NR_PMCS; i++)
		counts[i] = rdmsr(MSR_F15H_PERF_CTR + 2 * i);
}

static __always_inline void run_and_measure(uint64_t *deltas)
{
	uint64_t before[NR_PMCS], after[NR_PMCS];
	int i;

	read_counters(before);
	run_instruction_loop();
	read_counters(after);

	for (i = 0; i < NR_PMCS; i++)
		deltas[i] = after[i] - before[i];
}

static void assert_pmc_counts(uint64_t *deltas, unsigned int expected_counting)
{
	uint64_t expected = NR_LOOPS * INSNS_PER_LOOP;
	int i;

	/*
	 * On AMD, each VMRUN that resumes the guest after an intercepted
	 * instruction also retires as a guest instruction.
	 */
	if (mode != MODE_NOP)
		expected += NR_LOOPS;

	/*
	 * Bound overcounting below expected + NR_LOOPS to tolerate extra
	 * instructions (e.g. host IRQs) while still catching double-counted
	 * emulated instructions.
	 */
	for (i = 0; i < NR_PMCS; i++) {
		if (expected_counting & BIT(i))
			__GUEST_ASSERT(deltas[i] >= expected &&
				       deltas[i] < expected + NR_LOOPS,
				       "mode %d, PMC %d: expected [%lu, %lu), got %lu",
				       mode, i, expected, expected + NR_LOOPS,
				       deltas[i]);
		else
			__GUEST_ASSERT(!deltas[i],
				       "mode %d, PMC %d: expected 0, got %lu",
				       mode, i, deltas[i]);
	}
}

static void l2_guest_code(void)
{
	run_and_measure(l2_deltas);
	vmmcall();
}

static void __l1_guest_code(struct svm_test_data *svm)
{
	struct vmcb *vmcb = svm->vmcb;
	uint64_t deltas[NR_PMCS];
	uint64_t eventsel;
	int i;

	/* Program 4 PMCs with all combinations of Host-Only/Guest-Only bits */
	for (i = 0; i < NR_PMCS; i++) {
		eventsel = EVENTSEL_RETIRED_INSNS;
		if (i & PMC_G)
			eventsel |= AMD64_EVENTSEL_GUESTONLY;
		if (i & PMC_H)
			eventsel |= AMD64_EVENTSEL_HOSTONLY;
		wrmsr(MSR_F15H_PERF_CTL + 2 * i, eventsel);
		wrmsr(MSR_F15H_PERF_CTR + 2 * i, 0);
	}

	/* Step 1: SVME=0 - Only the counter with neither bits set counts */
	wrmsr(MSR_EFER, rdmsr(MSR_EFER) & ~EFER_SVME);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE));

	/* Step 2: Set SVME=1 - In L1 "host mode"; Guest-Only stops */
	wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SVME);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE) | BIT(PMC_H) | BIT(PMC_HG));

	/* Step 3: VMRUN to L2 - In "guest mode"; Host-Only stops */
	generic_svm_setup(svm, l2_guest_code);
	vmcb->control.intercept &= ~(1ULL << INTERCEPT_MSR_PROT);

	run_guest(vmcb, svm->vmcb_gpa);

	GUEST_ASSERT_EQ(vmcb->control.exit_code, SVM_EXIT_VMMCALL);
	assert_pmc_counts(l2_deltas, BIT(PMC_NONE) | BIT(PMC_G) | BIT(PMC_HG));

	/* Step 4: After VMEXIT to L1 - Back in "host mode"; Guest-Only stops */
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE) | BIT(PMC_H) | BIT(PMC_HG));

	/* Step 5: Set KVM_PMU_EVENT_DENY - all counters stop */
	GUEST_SYNC2(SYNC_SET_FILTER, KVM_PMU_EVENT_DENY);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, 0);

	/* Step 6: Set KVM_PMU_EVENT_ALLOW - back to all except Guest-only */
	GUEST_SYNC2(SYNC_SET_FILTER, KVM_PMU_EVENT_ALLOW);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE) | BIT(PMC_H) | BIT(PMC_HG));

	/* Step 7: Clear Host-Only for PMC_HG - counter stops in "host mode" */
	eventsel = rdmsr(MSR_F15H_PERF_CTL + 2 * PMC_HG);
	wrmsr(MSR_F15H_PERF_CTL + 2 * PMC_HG, eventsel & ~AMD64_EVENTSEL_HOSTONLY);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE) | BIT(PMC_H));

	/* Step 8: Restore Host-Only for PMC_HG - counter counts again */
	wrmsr(MSR_F15H_PERF_CTL + 2 * PMC_HG, eventsel);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE) | BIT(PMC_H) | BIT(PMC_HG));

	/* Step 9: Clear SVME - Only the counter with neither bits set counts */
	wrmsr(MSR_EFER, rdmsr(MSR_EFER) & ~EFER_SVME);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE));

	/* Step 10: Set SVME via KVM_SET_SREGS - Host-Only counters resume */
	GUEST_SYNC1(SYNC_SET_SVME);
	run_and_measure(deltas);
	assert_pmc_counts(deltas, BIT(PMC_NONE) | BIT(PMC_H) | BIT(PMC_HG));
}

static void l1_guest_code(struct svm_test_data *svm)
{
	for (mode = MODE_NOP; mode < NR_MODES; mode++) {
		if (mode == MODE_FEP_NOP && !is_forced_emulation_enabled)
			continue;
		__l1_guest_code(svm);
	}
	GUEST_DONE();
}

static struct kvm_pmu_event_filter *alloc_event_filter(u64 event)
{
	struct kvm_pmu_event_filter *filter;

	filter = malloc(sizeof(*filter) + sizeof(event));
	TEST_ASSERT(filter != NULL, "Filter allocation failed");

	memset(filter, 0, sizeof(*filter));
	memcpy(filter->events, &event, sizeof(event));
	filter->nevents = 1;
	filter->action = KVM_PMU_EVENT_ALLOW;

	return filter;
}

int main(int argc, char *argv[])
{
	struct kvm_pmu_event_filter *filter;
	struct kvm_sregs sregs;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	gva_t svm_gva;

	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_SVM));
	TEST_REQUIRE(kvm_is_pmu_enabled());
	TEST_REQUIRE(kvm_is_mediated_pmu_enabled());

	vm = vm_create_with_one_vcpu(&vcpu, l1_guest_code);

	vcpu_alloc_svm(vm, &svm_gva);
	vcpu_args_set(vcpu, 1, svm_gva);

	filter = alloc_event_filter(AMD_ZEN_INSTRUCTIONS_RETIRED);

	for (;;) {
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			goto done;
		case UCALL_DONE:
			goto done;
		case UCALL_SYNC:
			switch (uc.args[0]) {
			case SYNC_SET_FILTER:
				filter->action = uc.args[1];
				vm_ioctl(vm, KVM_SET_PMU_EVENT_FILTER, filter);
				break;
			case SYNC_SET_SVME:
				vcpu_sregs_get(vcpu, &sregs);
				sregs.efer |= EFER_SVME;
				vcpu_sregs_set(vcpu, &sregs);
				break;
			default:
				TEST_FAIL("Unknown sync cmd %lu", uc.args[0]);
				goto done;
			}
			break;
		default:
			TEST_FAIL("Unknown ucall %lu", uc.cmd);
			goto done;
		}
	}
done:
	kvm_vm_free(vm);
	return 0;
}
