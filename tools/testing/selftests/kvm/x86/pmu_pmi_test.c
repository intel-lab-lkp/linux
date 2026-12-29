// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026, Google LLC.
 */
#include "apic.h"
#include "kvm_util.h"
#include "pmu.h"
#include "processor.h"

#define PMI_VECTOR		0xe1

#define GP_PMI_PMC		0
#define FIXED_PMI_PMC		0

#define PRELOAD_INSNS		64
#define NUM_LOOPS		128
#define NR_PMIS			8

enum pmi_type {
	HW_PMI,		/* Overflow on hardware instructions in guest mode. */
	EMUL_PMI,	/* Overflow on a KVM-emulated WRMSR. */
	NR_PMI_TYPES,
};

/*
 * Incremented by guest_pmi_handler() and polled by the main guest loop;
 * READ_ONCE/WRITE_ONCE prevents compiler hoisting across wait loops.
 */
static u32 nr_pmis;
static enum pmi_type active_pmi_type;

extern char enable_pmc_wrmsr_end;

/*
 * Force guest_wrmsr_enable_pmc() to not be inlined to prevent
 * enable_pmc_wrmsr_end from being defined multiple times.
 */
static noinline void guest_wrmsr_enable_pmc(u32 msr, u64 val)
{
	/*
	 * Use an inline asm block instead of wrmsr() so enable_pmc_wrmsr_end
	 * sits directly after wrmsr, allowing guest_pmi_handler() to verify
	 * KVM injected EMUL_PMI on the emulated WRMSR itself rather than the
	 * counter overflowing on a subsequent hardware instruction.
	 */
	__asm__ __volatile__("wrmsr; enable_pmc_wrmsr_end:" ::
			     "a"((u32)val), "d"((u32)(val >> 32)),
			     "c"(msr) : "memory");
}

static void guest_enable_pmc(u32 pmc)
{
	u32 msr;
	u64 val;

	if (is_fixed_pmc(pmc)) {
		msr = MSR_CORE_PERF_FIXED_CTR_CTRL;
		val = FIXED_PMC_CTRL(pmc - PMU_FIXED_PMC_BASE,
				     FIXED_PMC_KERNEL | FIXED_PMC_ENABLE_PMI);
	} else {
		msr = guest_eventsel_msr(pmc);
		val = ARCH_PERFMON_EVENTSEL_ENABLE |
		      ARCH_PERFMON_EVENTSEL_OS |
		      ARCH_PERFMON_EVENTSEL_INT |
		      pmu_info.INSTRUCTIONS_RETIRED;
	}

	guest_wrmsr_enable_pmc(msr, val);
}

static void guest_disable_pmc(u32 pmc)
{
	if (is_fixed_pmc(pmc))
		wrmsr(MSR_CORE_PERF_FIXED_CTR_CTRL, 0);
	else
		wrmsr(guest_eventsel_msr(pmc), 0);
}

static void guest_wait_for_pmi(void)
{
	unsigned int i;

	for (i = 0; i < PMI_WAIT_USEC; i++) {
		if (READ_ONCE(nr_pmis) >= 1)
			break;
		udelay(1);
	}
}

static void guest_pmi_handler(struct ex_regs *regs)
{
	u64 global_ctrl, status;

	/* Stop counting before clearing status. */
	global_ctrl = rdmsr(pmu_global_ctrl_msr());
	wrmsr(pmu_global_ctrl_msr(), 0);

	/*
	 * KVM injects EMUL_PMI on the next VM-Entry after emulating the
	 * enabling WRMSR, before any subsequent guest instruction runs.  Verify
	 * RIP so the test fails if KVM did not inject the PMI on emulation and
	 * the counter instead overflowed on a following instruction in hardware.
	 */
	if (READ_ONCE(active_pmi_type) == EMUL_PMI)
		GUEST_ASSERT_EQ(regs->rip,
				(unsigned long)&enable_pmc_wrmsr_end);

	/* Intel auto-masks LVTPC on PMI delivery; AMD leaves it unmasked. */
	GUEST_ASSERT_EQ(!!(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED),
			pmu_info.lvtpc_masked_on_pmi);

	status = rdmsr(pmu_global_status_msr());
	wrmsr(pmu_global_status_clr_msr(), status);
	GUEST_ASSERT_EQ(status, global_ctrl);

	WRITE_ONCE(nr_pmis, READ_ONCE(nr_pmis) + 1);
	x2apic_write_reg(APIC_EOI, 0);
}

static void __guest_trigger_hw_pmi(u32 pmc)
{
	u32 pmc_msr = guest_pmc_msr(pmc);

	/*
	 * Preload -PRELOAD_INSNS with NUM_LOOPS > PRELOAD_INSNS so the counter
	 * overflows inside the loop whether or not the GLOBAL_CTRL-enabling
	 * WRMSR is counted.
	 */
	wrmsr(pmc_msr, -(u64)PRELOAD_INSNS & pmu_counter_mask(pmc));
	wrmsr(pmu_global_ctrl_msr(), BIT_ULL(pmc));
	__asm__ __volatile__("loop ." : "+c"((int){NUM_LOOPS}));
}

static void __guest_trigger_emul_pmi(u32 pmc)
{
	u32 pmc_msr = guest_pmc_msr(pmc);

	/*
	 * Disable the counter's control MSR before enabling GLOBAL_CTRL so
	 * hardware cannot count while preloaded to -1, then re-enable it via
	 * an always-intercepted WRMSR so KVM's emulated retirement of that
	 * WRMSR wraps the counter from -1 to 0 and triggers a PMI.
	 */
	wrmsr(pmc_msr, -1ULL & pmu_counter_mask(pmc));
	guest_disable_pmc(pmc);
	wrmsr(pmu_global_ctrl_msr(), BIT_ULL(pmc));
	guest_enable_pmc(pmc);
}

static void guest_trigger_pmi(u32 pmc, enum pmi_type type)
{
	WRITE_ONCE(nr_pmis, 0);
	WRITE_ONCE(active_pmi_type, type);
	wrmsr(pmu_global_ctrl_msr(), 0);
	wrmsr(pmu_global_status_clr_msr(), rdmsr(pmu_global_status_msr()));

	if (type == EMUL_PMI)
		__guest_trigger_emul_pmi(pmc);
	else
		__guest_trigger_hw_pmi(pmc);

	guest_wait_for_pmi();
	wrmsr(pmu_global_ctrl_msr(), 0);
}

static void guest_test_pmis(u32 pmc, enum pmi_type type)
{
	unsigned int i;

	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);

	for (i = 0; i < NR_PMIS; i++) {
		guest_trigger_pmi(pmc, type);
		GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 1);
		GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);
		if (pmu_info.lvtpc_masked_on_pmi)
			x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);
	}
}

/*
 * Trigger two overflows without touching LVTPC between them: on Intel, PMI
 * delivery auto-masks LVTPC so the second PMI is suppressed while GLOBAL_STATUS
 * still records the overflow (guest_pmi_handler() clears GLOBAL_STATUS on
 * delivery, so the overflow bit stays set when the PMI is suppressed); on AMD,
 * LVTPC stays unmasked and both PMIs fire.
 */
static void guest_test_lvtpc_auto_mask(u32 pmc, enum pmi_type type)
{
	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);

	guest_trigger_pmi(pmc, type);
	GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 1);
	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);
	GUEST_ASSERT_EQ(!!(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED),
			pmu_info.lvtpc_masked_on_pmi);

	guest_trigger_pmi(pmc, type);
	if (pmu_info.lvtpc_masked_on_pmi) {
		GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 0);
		GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), BIT_ULL(pmc));
	} else {
		GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 1);
		GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);
	}
}

/*
 * An explicitly masked LVTPC suppresses PMIs while overflows still set
 * GLOBAL_STATUS.
 */
static void guest_test_masked_lvtpc(u32 pmc, enum pmi_type type)
{
	/* Explicitly unmask first so the unmasked->masked transition is tested. */
	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);
	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR | APIC_LVT_MASKED);

	guest_trigger_pmi(pmc, type);
	GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 0);
	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), BIT_ULL(pmc));
}

/*
 * Software-disabling the local APIC masks LVTPC and ignores attempts to unmask
 * it until APIC_SPIV_APIC_ENABLED is set again; overflows still set
 * GLOBAL_STATUS without delivering PMIs while disabled.
 */
static void guest_test_spiv_masks_lvtpc(u32 pmc, enum pmi_type type)
{
	u64 spiv = x2apic_read_reg(APIC_SPIV);

	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);
	GUEST_ASSERT(!(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED));

	x2apic_write_reg(APIC_SPIV, spiv & ~APIC_SPIV_APIC_ENABLED);
	GUEST_ASSERT(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED);

	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);
	GUEST_ASSERT(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED);
	guest_trigger_pmi(pmc, type);
	GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 0);
	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), BIT_ULL(pmc));

	x2apic_write_reg(APIC_SPIV, spiv);
	GUEST_ASSERT(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED);

	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);
	guest_trigger_pmi(pmc, type);
	GUEST_ASSERT_EQ(READ_ONCE(nr_pmis), 1);
	GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);
}

static void guest_test_pmis_for_counter(u32 pmc)
{
	unsigned int i;

	for (i = 0; i < NR_PMI_TYPES; i++) {
		guest_test_lvtpc_auto_mask(pmc, i);
		guest_test_masked_lvtpc(pmc, i);
		guest_test_pmis(pmc, i);
		guest_test_spiv_masks_lvtpc(pmc, i);
	}
}

static void guest_code(void)
{
	wrmsr(pmu_global_ctrl_msr(), 0);
	guest_enable_pmc(GP_PMI_PMC);
	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))
		guest_enable_pmc(PMU_FIXED_PMC(FIXED_PMI_PMC));

	x2apic_enable();
	sti();

	guest_test_pmis_for_counter(GP_PMI_PMC);
	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))
		guest_test_pmis_for_counter(PMU_FIXED_PMC(FIXED_PMI_PMC));

	GUEST_DONE();
}

static void test_pmis(u8 nr_gp_counters)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vcpu_set_pmu_nr_gp_counters(vcpu, nr_gp_counters);
	vm_install_exception_handler(vm, PMI_VECTOR, guest_pmi_handler);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	case UCALL_DONE:
		break;
	default:
		TEST_FAIL("Unexpected ucall: %lu", uc.cmd);
	}

	kvm_vm_free(vm);
}

int main(int argc, char *argv[])
{
	u8 nr_host_gp_counters;

	TEST_REQUIRE(kvm_is_pmu_enabled());
	TEST_REQUIRE(kvm_pmu_has_global_ctrl());
	TEST_REQUIRE(kvm_pmu_nr_gp_counters() >= 1);
	TEST_REQUIRE(kvm_pmu_has_insns_retired());

	nr_host_gp_counters = kvm_pmu_nr_gp_counters();
	test_pmis(nr_host_gp_counters);

	/*
	 * Rerun with a single GP counter so KVM intercepts GLOBAL_CTRL and
	 * GLOBAL_STATUS MSRs.
	 */
	if (nr_host_gp_counters > 1)
		test_pmis(1);

	return 0;
}
