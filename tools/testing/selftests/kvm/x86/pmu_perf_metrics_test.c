// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test for KVM Topdown Microarchitecture Analysis (TMA) and PERF_METRICS.
 *
 * Copyright (C) 2026, Intel Corporation
 */

#include <linux/bitfield.h>

#include "processor.h"
#include "pmu.h"

/* Number of iterations of the loop for the guest measurement payload. */
#define NUM_LOOPS			10
#define PERF_METRICS_TEST_VAL		0x12345678ULL
#define SLOTS_TEST_VAL			0x12345ULL

static void guest_test_rdpmc(u32 rdpmc_idx, bool expect_success, u64 expected_val)
{
	u8 vector;
	u64 val;

	vector = rdpmc_safe(rdpmc_idx, &val);
	__GUEST_ASSERT(expect_success ? !vector : vector == GP_VECTOR,
		       "Expected %s on RDPMC(0x%x), got %s",
		       expect_success ? "no fault" : "#GP", rdpmc_idx, ex_str(vector));
	if (expect_success)
		GUEST_ASSERT_EQ(val, expected_val);

	if (!is_forced_emulation_enabled)
		return;

	vector = rdpmc_safe_fep(rdpmc_idx, &val);
	__GUEST_ASSERT(expect_success ? !vector : vector == GP_VECTOR,
		       "Expected %s on FEP RDPMC(0x%x), got %s",
		       expect_success ? "no fault" : "#GP", rdpmc_idx, ex_str(vector));
	if (expect_success)
		GUEST_ASSERT_EQ(val, expected_val);
}

static void assert_rdpmc_metrics_cleared(u8 vector, u64 val)
{
	__GUEST_ASSERT(!vector, "Expected no fault on RDPMC(0x%llx), got %s",
		       INTEL_RDPMC_METRICS, ex_str(vector));
	GUEST_ASSERT_EQ(val, PERF_METRICS_TEST_VAL);
	GUEST_ASSERT_EQ(rdmsr(MSR_PERF_METRICS), 0);
	GUEST_ASSERT_EQ(rdmsr(MSR_CORE_PERF_FIXED_CTR3), 0);
}

static void guest_test_no_perf_metrics(void)
{
	u64 metrics;
	u8 vector;

	/*
	 * When PERF_METRICS is not exposed to the guest, all accesses
	 * must fault (#GP): MSR_PERF_METRICS, GLOBAL_CTRL bit 48,
	 * and RDPMC of metrics type.
	 */
	vector = rdmsr_safe(MSR_PERF_METRICS, &metrics);
	GUEST_ASSERT_EQ(vector, GP_VECTOR);

	vector = wrmsr_safe(MSR_PERF_METRICS, 0);
	GUEST_ASSERT_EQ(vector, GP_VECTOR);

	vector = wrmsr_safe(MSR_CORE_PERF_GLOBAL_CTRL,
			    GLOBAL_CTRL_EN_PERF_METRICS);
	GUEST_ASSERT_EQ(vector, GP_VECTOR);

	guest_test_rdpmc(INTEL_RDPMC_METRICS, false, 0);

	/*
	 * If RDPMC Metrics Clear capability is set without PERF_METRICS,
	 * setting METRICS_CLEAR_EN in FIXED_CTR_CTRL must still #GP.
	 */
	if (this_cpu_property(X86_PROPERTY_PMU_NR_FIXED_COUNTERS) > FIXED_PMC_SLOTS_IDX) {
		vector = wrmsr_safe(MSR_CORE_PERF_FIXED_CTR_CTRL,
				    FIXED_PMC_CTRL(FIXED_PMC_SLOTS_IDX,
						   FIXED_PMC_KERNEL | FIXED_PMC_METRICS_CLEAR));
		GUEST_ASSERT_EQ(vector, GP_VECTOR);
	}
}

static void guest_test_no_slots_counter(void)
{
	u8 vector;

	/*
	 * Without fixed counter 3, all metric fields are reserved: reads
	 * return 0, writing 0 succeeds, and non-zero writes #GP.
	 */
	GUEST_ASSERT_EQ(rdmsr(MSR_PERF_METRICS), 0);

	vector = wrmsr_safe(MSR_PERF_METRICS, 0);
	GUEST_ASSERT_EQ(vector, 0);

	vector = wrmsr_safe(MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);
	GUEST_ASSERT_EQ(vector, GP_VECTOR);

	vector = wrmsr_safe(MSR_CORE_PERF_GLOBAL_CTRL,
			    GLOBAL_CTRL_EN_PERF_METRICS);
	GUEST_ASSERT_EQ(vector, 0);

	vector = wrmsr_safe(MSR_CORE_PERF_FIXED_CTR3, 0);
	GUEST_ASSERT_EQ(vector, GP_VECTOR);

	vector = wrmsr_safe(MSR_CORE_PERF_FIXED_CTR_CTRL,
			    FIXED_PMC_CTRL(FIXED_PMC_SLOTS_IDX, FIXED_PMC_METRICS_CLEAR));
	GUEST_ASSERT_EQ(vector, GP_VECTOR);

	guest_test_rdpmc(INTEL_RDPMC_METRICS, true, 0);
}

static void guest_test_full_perf_metrics(void)
{
	int retiring, bad_spec, fe_bound, be_bound, sum, loops;
	u64 global_ctrl, metrics, val;
	u8 vector;

	wrmsr(MSR_CORE_PERF_GLOBAL_CTRL, 0);
	wrmsr(MSR_CORE_PERF_FIXED_CTR3, 0);
	wrmsr(MSR_PERF_METRICS, 0);

	/* Enable fixed counter 3 (TOPDOWN.SLOTS) and PERF_METRICS. */
	wrmsr(MSR_CORE_PERF_FIXED_CTR_CTRL,
	      FIXED_PMC_CTRL(FIXED_PMC_SLOTS_IDX, FIXED_PMC_KERNEL));
	global_ctrl = FIXED_PMC_GLOBAL_CTRL_ENABLE(FIXED_PMC_SLOTS_IDX) |
		      GLOBAL_CTRL_EN_PERF_METRICS;

	GUEST_RUN_PAYLOAD(MSR_CORE_PERF_GLOBAL_CTRL, global_ctrl, "", NUM_LOOPS);

	/* Check test results. */
	metrics = rdmsr(MSR_PERF_METRICS);
	vector = rdpmc_safe(INTEL_RDPMC_METRICS, &val);
	GUEST_ASSERT_EQ(vector, 0);
	GUEST_ASSERT_EQ(val, metrics);

	retiring = FIELD_GET(GENMASK_ULL(7, 0), metrics);
	bad_spec = FIELD_GET(GENMASK_ULL(15, 8), metrics);
	fe_bound = FIELD_GET(GENMASK_ULL(23, 16), metrics);
	be_bound = FIELD_GET(GENMASK_ULL(31, 24), metrics);

	/*
	 * Be conservative: the measured payload definitely retires work, so
	 * Retiring should be non-zero.
	 */
	GUEST_ASSERT_NE(retiring, 0);

	/*
	 * Each level-1 Topdown metric is an integer fraction of 0xff.
	 * A +/-3 error margin is chosen for a loose sanity check.
	 */
	sum = retiring + bad_spec + fe_bound + be_bound;
	GUEST_ASSERT(sum >= 0xfc && sum <= 0x102);

	/*
	 * Burn some cycles; MSR_CORE_PERF_GLOBAL_CTRL is left zeroed after
	 * GUEST_RUN_PAYLOAD() returns, so PERF_METRICS is not counting.
	 */
	loops = NUM_LOOPS;

	__asm__ __volatile__("loop ." : "+c"(loops));

	/* Confirm PERF_METRICS did not advance while counting was disabled. */
	GUEST_ASSERT_EQ(rdmsr(MSR_PERF_METRICS), metrics);

	/*
	 * Only use the 4 level-1 metric fields (bits [31:0]), which are present
	 * whether the CPU supports 4 or 8 Topdown events.
	 */
	wrmsr(MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);

	/* Force a VM-exit to verify KVM restores MSR_PERF_METRICS on VM-entry. */
	GUEST_SYNC(0);
	GUEST_ASSERT_EQ(rdmsr(MSR_PERF_METRICS), PERF_METRICS_TEST_VAL);

	guest_test_rdpmc(INTEL_RDPMC_METRICS, true, PERF_METRICS_TEST_VAL);

	/*
	 * Test RDPMC Metrics Clear Mode if supported, or verify that setting
	 * METRICS_CLEAR_EN injects #GP if the capability is absent.
	 */
	if (rdmsr(MSR_IA32_PERF_CAPABILITIES) & PERF_CAP_RDPMC_METRICS_CLEAR) {
		wrmsr(MSR_CORE_PERF_FIXED_CTR3, SLOTS_TEST_VAL);
		wrmsr(MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);

		/* Enable Metrics Clear Mode for fixed counter 3. */
		wrmsr(MSR_CORE_PERF_FIXED_CTR_CTRL,
		      FIXED_PMC_CTRL(FIXED_PMC_SLOTS_IDX,
				     FIXED_PMC_KERNEL | FIXED_PMC_METRICS_CLEAR));

		/* Confirm RDMSR does not clear either register. */
		GUEST_ASSERT_EQ(rdmsr(MSR_PERF_METRICS), PERF_METRICS_TEST_VAL);
		GUEST_ASSERT_EQ(rdmsr(MSR_CORE_PERF_FIXED_CTR3), SLOTS_TEST_VAL);

		/* RDPMC of PERF_METRICS must return the value and clear both. */
		vector = rdpmc_safe(INTEL_RDPMC_METRICS, &val);
		assert_rdpmc_metrics_cleared(vector, val);

		if (is_forced_emulation_enabled) {
			wrmsr(MSR_CORE_PERF_FIXED_CTR3, SLOTS_TEST_VAL);
			wrmsr(MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);
			vector = rdpmc_safe_fep(INTEL_RDPMC_METRICS, &val);
			assert_rdpmc_metrics_cleared(vector, val);
		}

		/* Restore FIXED_CTR_CTRL to normal counting. */
		wrmsr(MSR_CORE_PERF_FIXED_CTR_CTRL,
		      FIXED_PMC_CTRL(FIXED_PMC_SLOTS_IDX, FIXED_PMC_KERNEL));
	} else {
		vector = wrmsr_safe(MSR_CORE_PERF_FIXED_CTR_CTRL,
				    FIXED_PMC_CTRL(FIXED_PMC_SLOTS_IDX,
						   FIXED_PMC_KERNEL | FIXED_PMC_METRICS_CLEAR));
		GUEST_ASSERT_EQ(vector, GP_VECTOR);
	}
}

static void guest_test_perf_metrics(void)
{
	if (!(rdmsr(MSR_IA32_PERF_CAPABILITIES) & PERF_CAP_PERF_METRICS))
		guest_test_no_perf_metrics();
	else if (this_cpu_property(X86_PROPERTY_PMU_NR_FIXED_COUNTERS) <= FIXED_PMC_SLOTS_IDX)
		guest_test_no_slots_counter();
	else
		guest_test_full_perf_metrics();

	GUEST_DONE();
}

static void run_vcpu(struct kvm_vcpu *vcpu)
{
	struct ucall uc;

	do {
		vcpu_run(vcpu);
		switch (get_ucall(vcpu, &uc)) {
		case UCALL_SYNC:
			break;
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			break;
		case UCALL_PRINTF:
			pr_info("%s", uc.buffer);
			break;
		case UCALL_DONE:
			break;
		default:
			TEST_FAIL("Unexpected ucall: %lu", uc.cmd);
		}
	} while (uc.cmd != UCALL_DONE);
}

static void test_one_perf_metrics(u8 pmu_version, u64 perf_capabilities,
				  u8 nr_fixed_counters)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = vm_create_with_one_vcpu(&vcpu, guest_test_perf_metrics);

	vcpu_set_msr(vcpu, MSR_IA32_PERF_CAPABILITIES, perf_capabilities);

	vcpu_set_cpuid_property(vcpu, X86_PROPERTY_PMU_VERSION, pmu_version);
	vcpu_set_cpuid_property(vcpu, X86_PROPERTY_PMU_NR_FIXED_COUNTERS, nr_fixed_counters);

	run_vcpu(vcpu);

	kvm_vm_free(vm);
}

static void test_perf_metrics(u8 pmu_version, u64 perf_capabilities)
{
	u8 nr_fixed_counters = kvm_cpu_property(X86_PROPERTY_PMU_NR_FIXED_COUNTERS);

	pr_info("Testing Perf Metrics, PMU version %u, perf_caps = 0x%lx\n",
		pmu_version, perf_capabilities);

	/* Test with full/supported fixed counters (fixed counter 3 present if supported). */
	test_one_perf_metrics(pmu_version, perf_capabilities, nr_fixed_counters);

	/* Test with fixed counter 3 absent. */
	if (nr_fixed_counters > FIXED_PMC_SLOTS_IDX)
		test_one_perf_metrics(pmu_version, perf_capabilities, FIXED_PMC_SLOTS_IDX);
}

static void test_guest_perf_metrics(void)
{
	u8 pmu_version = kvm_cpu_property(X86_PROPERTY_PMU_VERSION);
	const u64 perf_caps[] = {
		0,
		PERF_CAP_PERF_METRICS,
		PERF_CAP_PERF_METRICS | PERF_CAP_RDPMC_METRICS_CLEAR,
		PERF_CAP_RDPMC_METRICS_CLEAR,
	};
	u64 advertised_perf_caps;
	u8 max_pmu_version;
	unsigned int i;
	u8 v;

	max_pmu_version = max_t(typeof(pmu_version), pmu_version, 5);
	advertised_perf_caps = kvm_get_feature_msr(MSR_IA32_PERF_CAPABILITIES);

	for (v = 2; v <= max_pmu_version; v++) {
		for (i = 0; i < ARRAY_SIZE(perf_caps); i++) {
			/* Ignore unsupported features. */
			if (perf_caps[i] & ~advertised_perf_caps)
				continue;

			test_perf_metrics(v, perf_caps[i]);
		}
	}
}

static void test_host_perf_metrics(void)
{
	u64 advertised_perf_caps;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 val;
	int ret;

	advertised_perf_caps = kvm_get_feature_msr(MSR_IA32_PERF_CAPABILITIES);
	if (!(advertised_perf_caps & PERF_CAP_PERF_METRICS))
		return;

	vm = vm_create_with_one_vcpu(&vcpu, NULL);
	vcpu_set_msr(vcpu, MSR_IA32_PERF_CAPABILITIES, advertised_perf_caps);
	vcpu_set_cpuid_property(vcpu, X86_PROPERTY_PMU_VERSION, 2);

	/*
	 * Case 1: Fixed counter 3 present and PERF_METRICS exposed.
	 * Host can write 0 and valid non-zero values to MSR_PERF_METRICS.
	 */
	vcpu_set_cpuid_property(vcpu, X86_PROPERTY_PMU_NR_FIXED_COUNTERS,
				FIXED_PMC_SLOTS_IDX + 1);

	ret = _vcpu_set_msr(vcpu, MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);
	TEST_ASSERT_EQ(ret, 1);
	val = vcpu_get_msr(vcpu, MSR_PERF_METRICS);
	TEST_ASSERT_EQ(val, PERF_METRICS_TEST_VAL);

	ret = _vcpu_set_msr(vcpu, MSR_PERF_METRICS, 0);
	TEST_ASSERT_EQ(ret, 1);
	val = vcpu_get_msr(vcpu, MSR_PERF_METRICS);
	TEST_ASSERT_EQ(val, 0);

	/*
	 * Case 2: Fixed counter 3 absent.
	 * Host writing 0 succeeds (for migration/probe), non-zero fails.
	 */
	vcpu_set_cpuid_property(vcpu, X86_PROPERTY_PMU_NR_FIXED_COUNTERS,
				FIXED_PMC_SLOTS_IDX);

	ret = _vcpu_set_msr(vcpu, MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);
	TEST_ASSERT_EQ(ret, 0);

	ret = _vcpu_set_msr(vcpu, MSR_PERF_METRICS, 0);
	TEST_ASSERT_EQ(ret, 1);

	/*
	 * Case 3: PERF_CAP_PERF_METRICS not exposed (even with fixed counter 3 present).
	 * Non-zero writes must fail. Writing 0 succeeds as KVM allows
	 * writing 0 to advertised feature MSRs for compatibility.
	 */
	vcpu_set_cpuid_property(vcpu, X86_PROPERTY_PMU_NR_FIXED_COUNTERS,
				FIXED_PMC_SLOTS_IDX + 1);
	vcpu_set_msr(vcpu, MSR_IA32_PERF_CAPABILITIES, 0);

	ret = _vcpu_set_msr(vcpu, MSR_PERF_METRICS, PERF_METRICS_TEST_VAL);
	TEST_ASSERT_EQ(ret, 0);

	ret = _vcpu_set_msr(vcpu, MSR_PERF_METRICS, 0);
	TEST_ASSERT_EQ(ret, 1);

	kvm_vm_free(vm);
}

int main(int argc, char *argv[])
{
	TEST_REQUIRE(kvm_is_pmu_enabled());

	TEST_REQUIRE(host_cpu_is_intel);
	TEST_REQUIRE(kvm_cpu_has_p(X86_PROPERTY_PMU_VERSION));
	TEST_REQUIRE(kvm_cpu_property(X86_PROPERTY_PMU_VERSION) >= 2);
	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_PDCM));

	test_host_perf_metrics();
	test_guest_perf_metrics();

	return 0;
}
