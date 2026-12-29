// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026, Google LLC.
 */
#include <sched.h>

#include "kvm_syscalls.h"
#include "kvm_util.h"
#include "pmu.h"
#include "processor.h"

/* Number of iterations of the loop for the guest measurement payload. */
#define NUM_LOOPS		10

/* I/O port used by the guest to generate exits to userspace. */
#define TEST_PIO_PORT		0x80

/* GP counter indices used by the guest. */
#define INSNS_GP_PMC		0
#define BRANCHES_GP_PMC		1
#define MIN_GP_COUNTERS		2

enum pmu_count_mode {
	COUNT_KERNEL,
	COUNT_USER,
};

static enum pmu_count_mode count_mode;

/*
 * Run NUM_LOOPS iterations of @_insn, enabling and disabling the counters via
 * the global control MSR.  Zero EAX and ECX before @_insn so CPUID always
 * executes a valid leaf/subleaf and every iteration retires the same number of
 * instructions.
 *
 * Exactly one of the enabling/disabling WRMSRs is counted, regardless of
 * whether counting observes GLOBAL_CTRL before (hardware) or after (KVM
 * emulation) the WRMSR.
 */
#define GUEST_MEASURE_LOOP(_insn, _mask)					\
({										\
	const u64 NUM_INSNS_PER_LOOP = 5; /* 2 * xor + _insn + dec + jnz */	\
	const u64 NUM_EXTRA_INSNS = 4;    /* mov + 2 * xor + wrmsr */		\
	u32 __global_ctrl = pmu_global_ctrl_msr();				\
	u32 __eax = (u32)(_mask), __edx = (_mask) >> 32;			\
	u32 __ecx = __global_ctrl;						\
										\
	__asm__ __volatile__("mov $" __stringify(NUM_LOOPS) ", %%r9d\n\t"	\
			     "wrmsr\n\t"					\
			     "1:\n\t"						\
			     "xor %%eax, %%eax\n\t"				\
			     "xor %%ecx, %%ecx\n\t"				\
			     _insn "\n\t"					\
			     "dec %%r9d\n\t"					\
			     "jnz 1b\n\t"					\
			     "mov %%esi, %%ecx\n\t"				\
			     "xor %%eax, %%eax\n\t"				\
			     "xor %%edx, %%edx\n\t"				\
			     "wrmsr\n\t"					\
			     : "+a"(__eax), "+c"(__ecx), "+d"(__edx)		\
			     : "S"(__global_ctrl)				\
			     : "rbx", "r9", "cc", "memory");			\
	NUM_EXTRA_INSNS + NUM_LOOPS * NUM_INSNS_PER_LOOP;			\
})

static void guest_assert_insns_retired(u32 pmc_msr, u64 expected,
				       const char *insn)
{
	u64 count = rdmsr(pmc_msr);

	/* Relax precise count check on CPUs that may overcount instructions. */
	if (this_pmu_has_errata(INSTRUCTIONS_RETIRED_OVERCOUNT))
		__GUEST_ASSERT(count >= expected,
			       "%s (MSR 0x%x): expected >= %lu instructions, got %lu",
			       insn, pmc_msr, expected, count);
	else
		__GUEST_ASSERT(count == expected,
			       "%s (MSR 0x%x): expected %lu instructions, got %lu",
			       insn, pmc_msr, expected, count);
}

#define GUEST_TEST_PMU_EXITS(_mask, _name, _insn)				\
do {										\
	u32 __insns_msr = guest_pmc_msr(INSNS_GP_PMC);				\
	u32 __branches_msr = guest_pmc_msr(BRANCHES_GP_PMC);			\
	u64 __expected_insns, __counted_branches;				\
										\
	wrmsr(__insns_msr, 0);							\
	wrmsr(__branches_msr, 0);						\
	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))			\
		wrmsr(MSR_CORE_PERF_FIXED_CTR0, 0);				\
										\
	__expected_insns = GUEST_MEASURE_LOOP(_insn, _mask);			\
	__counted_branches = rdmsr(__branches_msr);				\
										\
	if (count_mode == COUNT_USER) {						\
		GUEST_ASSERT_EQ(__counted_branches, 0);				\
		GUEST_ASSERT_EQ(rdmsr(__insns_msr), 0);				\
		if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))		\
			GUEST_ASSERT_EQ(rdmsr(MSR_CORE_PERF_FIXED_CTR0), 0);	\
		break;								\
	}									\
										\
	if (pmu_info.counts_vmentry_in_guest ||					\
	    this_pmu_has_errata(BRANCHES_RETIRED_OVERCOUNT))			\
		__GUEST_ASSERT(__counted_branches >= NUM_LOOPS,			\
			       "%s: expected >= %u branches, got %lu",		\
			       _name, NUM_LOOPS, __counted_branches);		\
	else									\
		__GUEST_ASSERT(__counted_branches == NUM_LOOPS,			\
			       "%s: expected %u branches, got %lu",		\
			       _name, NUM_LOOPS, __counted_branches);		\
										\
	/*									\
	 * On AMD, VMRUN retires in guest context at guest CPL, so every	\
	 * VM-Entry while counting is enabled retires one extra instruction	\
	 * and one extra branch.  Each loop iteration retires exactly one	\
	 * branch (JNZ), so branches retired above NUM_LOOPS gives the exact	\
	 * number of VM-Entries to account for.					\
	 */									\
	if (pmu_info.counts_vmentry_in_guest) {					\
		GUEST_ASSERT(!this_pmu_has_errata(BRANCHES_RETIRED_OVERCOUNT));	\
		__expected_insns += __counted_branches - NUM_LOOPS;		\
	}									\
										\
	guest_assert_insns_retired(__insns_msr, __expected_insns, _name);	\
	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))			\
		guest_assert_insns_retired(MSR_CORE_PERF_FIXED_CTR0,		\
					   __expected_insns, _name);		\
} while (0)

/*
 * Verify that instructions and branches retired are counted accurately when the
 * measured loop repeatedly exits to KVM or to userspace (COUNT_KERNEL), and
 * that CPL0 execution and KVM emulation do not bleed into user-only counters
 * (COUNT_USER).
 */
static void guest_run_pmu_exit_tests(enum pmu_count_mode mode)
{
	u64 mask = BIT_ULL(INSNS_GP_PMC) | BIT_ULL(BRANCHES_GP_PMC);
	u64 gp_cpl, fixed_cpl;

	count_mode = mode;

	if (count_mode == COUNT_KERNEL) {
		gp_cpl = ARCH_PERFMON_EVENTSEL_OS;
		fixed_cpl = FIXED_PMC_KERNEL;
	} else {
		gp_cpl = ARCH_PERFMON_EVENTSEL_USR;
		fixed_cpl = FIXED_PMC_USER;
	}

	wrmsr(pmu_global_ctrl_msr(), 0);
	wrmsr(guest_eventsel_msr(INSNS_GP_PMC),
	      ARCH_PERFMON_EVENTSEL_ENABLE | gp_cpl |
	      pmu_info.INSTRUCTIONS_RETIRED);
	wrmsr(guest_eventsel_msr(BRANCHES_GP_PMC),
	      ARCH_PERFMON_EVENTSEL_ENABLE | gp_cpl |
	      pmu_info.BRANCHES_RETIRED);

	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED)) {
		wrmsr(MSR_CORE_PERF_FIXED_CTR_CTRL,
		      FIXED_PMC_CTRL(0, fixed_cpl));
		mask |= FIXED_PMC_GLOBAL_CTRL_ENABLE(0);
	}

	/* Baseline with no forced VM-Exits. */
	GUEST_TEST_PMU_EXITS(mask, "NOP", "nop");

	/* Unconditionally intercepted instruction handled in KVM. */
	GUEST_TEST_PMU_EXITS(mask, "CPUID", "cpuid");

	/* Intercepted instruction handled in KVM (fastpath on legacy vPMU). */
	GUEST_TEST_PMU_EXITS(mask, "INVD", "invd");

	/* PIO instruction exiting all the way to userspace. */
	GUEST_TEST_PMU_EXITS(mask, "OUT",
			     "outb %%al, $" __stringify(TEST_PIO_PORT));
}

static void guest_test_global_ctrl_rsvd_bit(void)
{
	u8 expected_vector = pmu_info.global_ctrl_rsvd_gp ? GP_VECTOR : 0;
	u8 nr_gp_counters = this_pmu_nr_gp_counters();
	u8 vector;

	/*
	 * Enabling a counter beyond the vCPU's counters must fail even though
	 * the counter exists in hardware, proving KVM intercepts writes to the
	 * global control MSR.  Intel raises #GP on writes to reserved bits,
	 * whereas AMD ignores them (reads back 0).
	 */
	wrmsr(pmu_global_ctrl_msr(), 0);
	vector = wrmsr_safe(pmu_global_ctrl_msr(), BIT_ULL(nr_gp_counters));
	GUEST_ASSERT_EQ(vector, expected_vector);
	GUEST_ASSERT_EQ(rdmsr(pmu_global_ctrl_msr()), 0);
}

static void guest_code(u8 nr_host_gp_counters)
{
	if (this_pmu_nr_gp_counters() < nr_host_gp_counters)
		guest_test_global_ctrl_rsvd_bit();

	guest_run_pmu_exit_tests(COUNT_KERNEL);
	guest_run_pmu_exit_tests(COUNT_USER);
	GUEST_DONE();
}

static void __test_pmu_exits(u8 nr_guest_gp_counters, const int *cpus)
{
	u8 nr_host_gp_counters = kvm_pmu_nr_gp_counters();
	unsigned int nr_pio_exits = 0;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vcpu_set_pmu_nr_gp_counters(vcpu, nr_guest_gp_counters);
	vcpu_args_set(vcpu, 1, nr_host_gp_counters);

	if (cpus)
		pin_self_to_cpu(cpus[0]);

	for (;;) {
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		if (vcpu->run->io.port == TEST_PIO_PORT) {
			nr_pio_exits++;
			if (cpus)
				pin_self_to_cpu(cpus[nr_pio_exits & 1]);
			continue;
		}

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			break;
		case UCALL_DONE:
			goto done;
		default:
			TEST_FAIL("Unexpected ucall: %lu", uc.cmd);
		}
	}

done:
	TEST_ASSERT_EQ(nr_pio_exits, 2 * NUM_LOOPS);
	kvm_vm_free(vm);
}

static void test_pmu_exits(u8 nr_guest_gp_counters)
{
	__test_pmu_exits(nr_guest_gp_counters, NULL);
}

static void test_pmu_exits_migration(u8 nr_guest_gp_counters)
{
	cpu_set_t orig_mask;
	int cpus[2];

	if (kvm_pick_random_cpus(cpus, 2) < 2) {
		pr_info("Skipping %s: < 2 online CPUs\n", __func__);
		return;
	}

	kvm_sched_getaffinity(0, sizeof(orig_mask), &orig_mask);
	__test_pmu_exits(nr_guest_gp_counters, cpus);
	kvm_sched_setaffinity(0, sizeof(orig_mask), &orig_mask);
}

int main(int argc, char *argv[])
{
	u8 nr_host_gp_counters;

	TEST_REQUIRE(kvm_is_pmu_enabled());
	TEST_REQUIRE(kvm_pmu_has_global_ctrl());
	TEST_REQUIRE(kvm_pmu_nr_gp_counters() >= MIN_GP_COUNTERS);
	TEST_REQUIRE(kvm_pmu_has_insns_retired());
	TEST_REQUIRE(kvm_pmu_has_branches_retired());

	nr_host_gp_counters = kvm_pmu_nr_gp_counters();
	test_pmu_exits(nr_host_gp_counters);

	/*
	 * Rerun with fewer GP counters than are supported, which forces a
	 * mediated PMU to intercept writes to the global control MSR.
	 */
	if (nr_host_gp_counters > MIN_GP_COUNTERS)
		test_pmu_exits(MIN_GP_COUNTERS);

	test_pmu_exits_migration(nr_host_gp_counters);

	return 0;
}
