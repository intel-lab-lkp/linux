// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test that userspace can correctly populate Xen and generic CPUID
 * timing leaves using KVM_GET_TSC_KHZ and KVM_VCPU_TSC_SCALE.
 *
 * This validates that the removal of KVM's runtime Xen CPUID modification
 * doesn't break guests, because userspace has all the information needed.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"


#define XEN_CPUID_BASE		0x40000100
#define XEN_CPUID_LEAF(n)	(XEN_CPUID_BASE + (n))
#define GENERIC_TIMING_LEAF	0x40000010

/*
 * Sentinel in Xen leaf 3 sub-leaf 2 EAX (where the removed runtime
 * update used to write the vCPU's tsc_khz): it must survive untouched.
 */
#define XEN_SENTINEL		0xdeadbeef

/* Values set by host, verified by guest */
static u32 expected_tsc_khz;
static u32 expected_bus_khz;
static u32 expected_tsc_mul;
static s8   expected_tsc_shift;
static u64 host_khz;
static bool xen_enabled;

static void guest_code(void)
{
	u32 eax, ebx, ecx, edx;

	/* Check generic timing leaf 0x40000010 */
	__cpuid(GENERIC_TIMING_LEAF, 0, &eax, &ebx, &ecx, &edx);
	GUEST_ASSERT_EQ(eax, expected_tsc_khz);
	GUEST_ASSERT_EQ(ebx, expected_bus_khz);

	/* Check Xen leaf 3, sub-leaf 0: ECX = guest TSC frequency */
	__cpuid(XEN_CPUID_LEAF(3), 0, &eax, &ebx, &ecx, &edx);
	GUEST_ASSERT_EQ(ecx, expected_tsc_khz);

	/* Check Xen leaf 3, sub-leaf 1: ECX = mul, EDX = shift */
	__cpuid(XEN_CPUID_LEAF(3), 1, &eax, &ebx, &ecx, &edx);
	GUEST_ASSERT_EQ(ecx, expected_tsc_mul);
	GUEST_ASSERT_EQ((s8)edx, expected_tsc_shift);

	if (xen_enabled) {
		/*
		 * With the Xen signature present and Xen enabled, verify the
		 * sentinel survives: KVM's removed runtime CPUID update used
		 * to clobber this sub-leaf for exactly this configuration.
		 */
		__cpuid(XEN_CPUID_LEAF(3), 2, &eax, &ebx, &ecx, &edx);
		GUEST_ASSERT_EQ(eax, XEN_SENTINEL);
	}

	GUEST_SYNC(0);
}

static void add_cpuid_entry(struct kvm_vcpu *vcpu, u32 function,
			    u32 index, u32 eax, u32 ebx,
			    u32 ecx, u32 edx)
{
	struct kvm_cpuid2 *cpuid = vcpu->cpuid;
	struct kvm_cpuid_entry2 *entry;
	int n = cpuid->nent;

	cpuid = realloc(vcpu->cpuid,
			sizeof(*cpuid) + (n + 1) * sizeof(*entry));
	TEST_ASSERT(cpuid, "Failed to grow vCPU CPUID array");
	vcpu->cpuid = cpuid;
	cpuid->nent = n + 1;

	entry = &cpuid->entries[n];
	memset(entry, 0, sizeof(*entry));
	entry->function = function;
	entry->index = index;
	entry->flags = KVM_CPUID_FLAG_SIGNIFCANT_INDEX;
	entry->eax = eax;
	entry->ebx = ebx;
	entry->ecx = ecx;
	entry->edx = edx;
}

/*
 * Compute pvclock mul/shift from frequency, matching kvm_get_time_scale().
 */
static void compute_tsc_mul_shift(u64 tsc_hz, u32 *mul, s8 *shift)
{
	u64 scaled = 1000000000ULL;
	u64 base = tsc_hz;
	s32 s = 0;
	u32 base32;

	while (base > scaled * 2 || base >> 32) {
		base >>= 1;
		s--;
	}
	base32 = (u32)base;
	while (base32 <= scaled || scaled >> 32) {
		if (scaled >> 32 || base32 & (1U << 31))
			scaled >>= 1;
		else
			base32 <<= 1;
		s++;
	}
	*mul = (u32)((scaled << 32) / base32);
	*shift = (s8)s;
}

static void run_test(u64 tsc_khz)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	u32 effective_tsc_khz, effective_bus_khz;
	int bus_cycle_ns, ret;

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);

	if (tsc_khz) {
		pr_info("Testing at TSC frequency %lu kHz\n", tsc_khz);
		vcpu_ioctl(vcpu, KVM_SET_TSC_KHZ, (void *)(unsigned long)tsc_khz);
	} else {
		pr_info("Testing at native TSC frequency\n");
	}

	ret = __vcpu_ioctl(vcpu, KVM_GET_TSC_KHZ, NULL);
	TEST_ASSERT(ret > 0, "KVM_GET_TSC_KHZ failed: %d", ret);
	effective_tsc_khz = ret;
	bus_cycle_ns = vm_check_cap(vm, KVM_CAP_X86_APIC_BUS_CYCLES_NS);
	effective_bus_khz = bus_cycle_ns > 0 ? 1000000 / bus_cycle_ns : 1000000;

	pr_info("  Effective TSC: %u kHz, Bus: %u kHz\n", effective_tsc_khz, effective_bus_khz);

	/* Also exercise KVM_VCPU_TSC_SCALE if available */
	if (!__vcpu_has_device_attr(vcpu, KVM_VCPU_TSC_CTRL,
				    KVM_VCPU_TSC_SCALE)) {
		struct kvm_vcpu_tsc_scale scale;

		vcpu_device_attr_get(vcpu, KVM_VCPU_TSC_CTRL,
				     KVM_VCPU_TSC_SCALE, &scale);
		pr_info("  TSC scale: ratio=%llu frac_bits=%llu\n",
			scale.tsc_ratio, scale.tsc_frac_bits);

		/*
		 * A requested frequency within tsc_tolerance_ppm of the
		 * host's does not engage hardware scaling: the effective
		 * frequency is the requested one but the ratio stays 1.0,
		 * so the ratio cross-check cannot hold. Skip only that
		 * check — the CPUID leaf population and guest verification
		 * below are about the effective frequency and remain valid.
		 *
		 * Judge "within tolerance" from the frequencies, not from
		 * the reported ratio: an identity ratio for a frequency
		 * far outside tolerance is exactly the regression the
		 * cross-check exists to catch, and must not take the skip
		 * path. Read the kernel's actual tsc_tolerance_ppm, and
		 * compute the bounds exactly as kvm_set_tsc_khz() does
		 * (multiply then truncate), so the window matches even at
		 * its edges and when the parameter has been tuned.
		 */
		u64 tol_ppm = get_kvm_param_integer("tsc_tolerance_ppm");
		u64 thresh_lo = host_khz * (1000000 - tol_ppm) / 1000000;
		u64 thresh_hi = host_khz * (1000000 + tol_ppm) / 1000000;
		bool within_tol = tsc_khz >= thresh_lo &&
				  tsc_khz <= thresh_hi;

		if (tsc_khz && within_tol &&
		    scale.tsc_ratio == (1ULL << scale.tsc_frac_bits)) {
			pr_info("  Requested frequency within host tolerance; scaling not engaged, skipping ratio cross-check\n");
		} else if (tsc_khz) {
			/*
			 * Verify: applying the ratio to the host TSC frequency
			 * should give approximately the effective frequency.
			 */
			u64 computed = ((__uint128_t)host_khz * scale.tsc_ratio) >> scale.tsc_frac_bits;
			s64 diff = (s64)computed - (s64)effective_tsc_khz;

			TEST_ASSERT(diff >= -1 && diff <= 1,
				    "TSC_SCALE ratio mismatch: computed %lu vs effective %u (diff %ld)",
				    computed, effective_tsc_khz, diff);
		}
	}

	compute_tsc_mul_shift((u64)effective_tsc_khz * 1000,
			      &expected_tsc_mul, &expected_tsc_shift);

	expected_tsc_khz = effective_tsc_khz;
	expected_bus_khz = effective_bus_khz;

	sync_global_to_guest(vm, expected_tsc_khz);
	sync_global_to_guest(vm, expected_bus_khz);
	sync_global_to_guest(vm, expected_tsc_mul);
	sync_global_to_guest(vm, expected_tsc_shift);

	/* Populate CPUID leaves as a VMM would */
	add_cpuid_entry(vcpu, GENERIC_TIMING_LEAF, 0,
			effective_tsc_khz, effective_bus_khz, 0, 0);
	add_cpuid_entry(vcpu, XEN_CPUID_LEAF(3), 0,
			0, 0, effective_tsc_khz, 0);
	add_cpuid_entry(vcpu, XEN_CPUID_LEAF(3), 1,
			0, 0, expected_tsc_mul,
			(u32)(s32)expected_tsc_shift);

	/*
	 * Where possible, make this a real Xen guest: install the Xen
	 * signature leaf and enable the Xen hypercall MSR, which is the
	 * configuration in which KVM's removed runtime CPUID update used
	 * to fire, and plant a sentinel where it used to write.
	 */
	xen_enabled = kvm_has_cap(KVM_CAP_XEN_HVM);
	if (xen_enabled) {
		struct kvm_xen_hvm_config cfg = {
			.msr = 0x40000200,
		};

		vm_ioctl(vm, KVM_XEN_HVM_CONFIG, &cfg);
		add_cpuid_entry(vcpu, XEN_CPUID_BASE, 0, XEN_CPUID_LEAF(4),
				0x566e6558 /* "XenV" */,
				0x65584d4d /* "MMXe" */,
				0x4d4d566e /* "nVMM" */);
		add_cpuid_entry(vcpu, XEN_CPUID_LEAF(3), 2,
				XEN_SENTINEL, 0, 0, 0);
	}
	sync_global_to_guest(vm, xen_enabled);

	vcpu_set_cpuid(vcpu);

	pr_info("  pvclock mul=%u shift=%d\n", expected_tsc_mul, expected_tsc_shift);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	case UCALL_SYNC:
		break;
	default:
		TEST_FAIL("Unexpected ucall");
	}

	kvm_vm_free(vm);
}

int main(void)
{
	u64 freq;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	bool have_tsc_scale;

	TEST_REQUIRE(sys_clocksource_is_based_on_tsc());

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	have_tsc_scale = !__vcpu_has_device_attr(vcpu, KVM_VCPU_TSC_CTRL,
						 KVM_VCPU_TSC_SCALE);
	host_khz = __vcpu_ioctl(vcpu, KVM_GET_TSC_KHZ, NULL);
	kvm_vm_free(vm);

	ksft_print_header();
	ksft_set_plan(5);

	/* Native frequency */
	run_test(0);
	ksft_test_result_pass("native frequency (%lu kHz)\n",
			      (unsigned long)host_khz);

	/* Scaled frequencies, when hardware TSC scaling is available */
	for (freq = 1000000; freq <= 4000000; freq += 1000000) {
		if (!have_tsc_scale) {
			ksft_test_result_skip("%lu kHz (no TSC scaling)\n",
					      (unsigned long)freq);
		} else if (freq == host_khz) {
			ksft_test_result_skip("%lu kHz is the host frequency\n",
					      (unsigned long)freq);
		} else {
			run_test(freq);
			ksft_test_result_pass("%lu kHz\n", (unsigned long)freq);
		}
	}

	ksft_finished();
}
