// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © Amazon.com, Inc. or its affiliates.
 *
 * Tests for pvclock API
 * KVM_SET_CLOCK_GUEST/KVM_GET_CLOCK_GUEST
 */
#include <getopt.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"

#include <asm/pvclock.h>
#include <asm/pvclock-abi.h>

static inline void pvti_snapshot(struct pvclock_vcpu_time_info *dst,
				 volatile struct pvclock_vcpu_time_info *src)
{
	const struct pvclock_vcpu_time_info *p = (void *)src;
	u32 version;

	do {
		version = pvclock_read_begin(p);
		*dst = *p;
	} while (pvclock_read_retry(p, version));
}

enum {
	STAGE_FIRST_BOOT,
	STAGE_UNCORRECTED,
	STAGE_CORRECTED
};

#define KVMCLOCK_GPA	0xc0000000ull
#define KVMCLOCK_SIZE	sizeof(struct pvclock_vcpu_time_info)

static void trigger_pvti_update(void)
{
	/*
	 * Toggle between KVM's old and new system time methods to coerce KVM
	 * into updating the fields in the PV time info struct.
	 */
	wrmsr(MSR_KVM_SYSTEM_TIME, KVMCLOCK_GPA | KVM_MSR_ENABLED);
	wrmsr(MSR_KVM_SYSTEM_TIME_NEW, KVMCLOCK_GPA | KVM_MSR_ENABLED);
}

static void guest_code(void)
{
	struct pvclock_vcpu_time_info *pvti =
		(void *)(unsigned long)KVMCLOCK_GPA;
	struct pvclock_vcpu_time_info pvti_boot;
	struct pvclock_vcpu_time_info pvti_uncorrected;
	struct pvclock_vcpu_time_info pvti_corrected;
	u64 tsc_guest;
	u64 clk_boot, clk_uncorrected, clk_corrected;
	s64 delta_corrected;

	/* Set up kvmclock and snapshot the initial pvclock parameters. */
	wrmsr(MSR_KVM_SYSTEM_TIME_NEW, KVMCLOCK_GPA | KVM_MSR_ENABLED);
	pvti_snapshot(&pvti_boot, pvti);
	GUEST_SYNC(STAGE_FIRST_BOOT);

	/*
	 * Trigger an update of the PVTI. Calculating the KVM clock using this
	 * updated structure will show a delta from the original.
	 */
	trigger_pvti_update();
	pvti_snapshot(&pvti_uncorrected, pvti);
	GUEST_SYNC(STAGE_UNCORRECTED);

	/*
	 * Snapshot the corrected time (the host does KVM_SET_CLOCK_GUEST when
	 * handling STAGE_UNCORRECTED).
	 */
	pvti_snapshot(&pvti_corrected, pvti);

	/*
	 * Sample the TSC at a single point in time, then calculate the
	 * effective KVM clock using the PVTI from each stage. Verify that the
	 * corrected clock matches the boot clock to within ±2ns.
	 */
	tsc_guest = rdtsc();

	clk_boot = __pvclock_read_cycles(&pvti_boot, tsc_guest);
	clk_uncorrected = __pvclock_read_cycles(&pvti_uncorrected, tsc_guest);
	clk_corrected = __pvclock_read_cycles(&pvti_corrected, tsc_guest);

	/*
	 * The host stepped the KVM clock forward by 10 seconds at
	 * STAGE_FIRST_BOOT, so the uncorrected clock must diverge; without
	 * this, a no-op KVM_SET_CLOCK_GUEST would pass the test below.
	 */
	__GUEST_ASSERT((s64)(clk_uncorrected - clk_boot) > NSEC_PER_SEC,
		       "uncorrected clock did not diverge (boot=%lu uncorrected=%lu)",
		       clk_boot, clk_uncorrected);

	delta_corrected = clk_boot - clk_corrected;

	__GUEST_ASSERT(delta_corrected >= -2 && delta_corrected <= 2,
		       "corrected delta %ld out of range (boot=%lu uncorrected=%lu corrected=%lu)",
		       delta_corrected, clk_boot, clk_uncorrected, clk_corrected);

	GUEST_SYNC(STAGE_CORRECTED);
}

static void run_test(struct kvm_vm *vm, struct kvm_vcpu *vcpu,
		     unsigned int sleep_sec)
{
	struct pvclock_vcpu_time_info pvti_before;
	struct kvm_clock_data clock_step;
	struct ucall uc;

	for (;;) {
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

		switch (uc.args[1]) {
		case STAGE_FIRST_BOOT:
			/* Save the pvclock parameters before the update. */
			vcpu_get_clock_guest(vcpu, &pvti_before);

			/* Sleep to let the clocks diverge. */
			sleep(sleep_sec);

			/*
			 * Step the KVM clock forward 10 seconds so that the
			 * divergence the correction must eliminate is
			 * deterministic, not at the mercy of accumulated
			 * drift during the sleep.
			 */
			vm_get_clock(vm, &clock_step);
			clock_step.clock += 10ull * NSEC_PER_SEC;
			clock_step.flags = 0;
			vm_set_clock(vm, &clock_step);
			break;

		case STAGE_UNCORRECTED:
			/* Restore the original pvclock parameters. */
			vcpu_set_clock_guest(vcpu, &pvti_before);
			break;

		case STAGE_CORRECTED:
			/* Guest verified the delta in-guest. */
			return;

		default:
			TEST_FAIL("Unknown stage %lu", uc.args[1]);
		}
	}
}

static void configure_pvclock(struct kvm_vm *vm)
{
	unsigned int nr_pages;

	nr_pages = vm_calc_num_guest_pages(VM_MODE_DEFAULT, getpagesize());
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS,
				    KVMCLOCK_GPA, 1, nr_pages, 0);
	virt_map(vm, KVMCLOCK_GPA, KVMCLOCK_GPA, nr_pages);
}

static void run_at_frequency(u64 tsc_khz, unsigned int sleep_sec)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	pr_info("Testing at TSC frequency %lu kHz\n", tsc_khz);
	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	configure_pvclock(vm);
	vcpu_ioctl(vcpu, KVM_SET_TSC_KHZ, (void *)tsc_khz);
	run_test(vm, vcpu, sleep_sec);
	kvm_vm_free(vm);
}

static void test_tsc_stable_bit(void);
static void test_clock_guest_with_offsets(void);
static void test_legacy_msr(void);
static void run_vcpu_once(struct kvm_vcpu *vcpu);

static void usage(const char *name)
{
	printf("Usage: %s [options]\n"
	       "  -s, --sleep SEC     sleep duration between snapshots (default: 2)\n"
	       "  -h, --help          show this help\n", name);
}

int main(int argc, char *argv[])
{
	static const struct option long_opts[] = {
		{ "sleep", required_argument, NULL, 's' },
		{ "help",  no_argument,       NULL, 'h' },
		{ NULL,    0,                  NULL,  0  },
	};
	unsigned int sleep_sec = 2;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 host_khz;
	u64 freq;
	int opt;

	while ((opt = getopt_long(argc, argv, "s:h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			sleep_sec = atoi_non_negative("sleep", optarg);
			break;
		case 'h':
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	TEST_REQUIRE(sys_clocksource_is_based_on_tsc());
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_CLOCK_GUEST));

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	configure_pvclock(vm);

	/* First run at native frequency (no scaling). */
	run_test(vm, vcpu, sleep_sec);

	/*
	 * Then enumerate a range of TSC frequencies crossing the 32-bit
	 * boundary, to exercise the scaling path at various ratios.
	 */
	host_khz = __vcpu_ioctl(vcpu, KVM_GET_TSC_KHZ, NULL);
	kvm_vm_free(vm);

	if (kvm_has_cap(KVM_CAP_TSC_CONTROL)) {
		for (freq = 1000000; freq <= 5000000; freq += 500000) {
			if (freq == host_khz)
				continue;
			run_at_frequency(freq, sleep_sec);
		}
	} else {
		pr_info("Skipping scaled frequencies (no KVM_CAP_TSC_CONTROL)\n");
	}

	test_tsc_stable_bit();
	test_clock_guest_with_offsets();
	test_legacy_msr();

	return 0;
}

static void guest_code_legacy_msr(void)
{
	wrmsr(MSR_KVM_SYSTEM_TIME, KVMCLOCK_GPA | KVM_MSR_ENABLED);
	GUEST_SYNC(0);
	/* Re-request the time, as SUSE's 2.6.16 kernel would. */
	wrmsr(MSR_KVM_SYSTEM_TIME, KVMCLOCK_GPA | KVM_MSR_ENABLED);
	GUEST_SYNC(1);
}

/*
 * A guest using the legacy MSR_KVM_SYSTEM_TIME must no longer lose the
 * master clock, and rewriting the MSR must slide the reference point
 * forward so the pvclock's tsc_timestamp is recent — that freshness is
 * what SUSE's 2.6.16 kernel demands instead of tolerating a fixed
 * reference point.
 */
static void test_legacy_msr(void)
{
	struct pvclock_vcpu_time_info *pvti;
	struct kvm_clock_data clock;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 tsc_now, age_limit;

	pr_info("Testing the legacy MSR_KVM_SYSTEM_TIME\n");

	vm = vm_create_with_one_vcpu(&vcpu, guest_code_legacy_msr);
	configure_pvclock(vm);

	run_vcpu_once(vcpu);
	vm_ioctl(vm, KVM_GET_CLOCK, &clock);
	TEST_ASSERT(clock.flags & KVM_CLOCK_TSC_STABLE,
		    "Legacy MSR_KVM_SYSTEM_TIME should not disable the master clock");

	/* Age the master clock reference point, then re-request. */
	usleep(300 * 1000);
	run_vcpu_once(vcpu);

	pvti = addr_gpa2hva(vm, KVMCLOCK_GPA);
	tsc_now = vcpu_get_msr(vcpu, MSR_IA32_TSC);

	/*
	 * The rewrite slid the reference point, so the pvclock must be
	 * anchored after the 300ms sleep: allow 250ms of slack for the
	 * ioctls around it. SUSE's real threshold was 1/5 jiffie, but
	 * asserting that tightly would flake on a loaded host.
	 */
	age_limit = (u64)__vcpu_ioctl(vcpu, KVM_GET_TSC_KHZ, NULL) * 250;
	TEST_ASSERT(tsc_now - pvti->tsc_timestamp < age_limit,
		    "pvclock tsc_timestamp should be fresh after legacy MSR rewrite (age %llu cycles, limit %llu)",
		    (unsigned long long)(tsc_now - pvti->tsc_timestamp),
		    (unsigned long long)age_limit);

	vm_ioctl(vm, KVM_GET_CLOCK, &clock);
	TEST_ASSERT(clock.flags & KVM_CLOCK_TSC_STABLE,
		    "Master clock should survive a legacy MSR rewrite");

	kvm_vm_free(vm);
}

static volatile u32 vcpu_counter;
static void guest_code_stable_bit(void)
{
	u32 idx = __atomic_fetch_add(&vcpu_counter, 1, __ATOMIC_SEQ_CST);
	u64 gpa = KVMCLOCK_GPA + idx * KVMCLOCK_SIZE;

	wrmsr(MSR_KVM_SYSTEM_TIME_NEW, gpa | KVM_MSR_ENABLED);
	GUEST_SYNC(0);
	GUEST_SYNC(0);
	GUEST_SYNC(0);
}

static void run_vcpu_once(struct kvm_vcpu *vcpu)
{
	struct ucall uc;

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
}

static void test_tsc_stable_bit(void)
{
	struct pvclock_vcpu_time_info pvti;
	struct kvm_vcpu *vcpus[2];
	struct kvm_vm *vm;
	int ret;

	pr_info("Testing PVCLOCK_TSC_STABLE_BIT with matched/unmatched TSCs\n");

	vm = vm_create_with_vcpus(2, guest_code_stable_bit, vcpus);
	configure_pvclock(vm);

	/*
	 * Case 1: All TSCs matched (same frequency and offset).
	 * Master clock should be active, PVCLOCK_TSC_STABLE_BIT set.
	 */
	run_vcpu_once(vcpus[0]);

	vcpu_get_clock_guest(vcpus[0], &pvti);
	TEST_ASSERT(pvti.flags & PVCLOCK_TSC_STABLE_BIT,
		    "PVCLOCK_TSC_STABLE_BIT should be set with matched TSCs");

	/*
	 * Case 2: Different TSC offset, same frequency.
	 * Master clock should still be active (frequency matches), but
	 * PVCLOCK_TSC_STABLE_BIT should be cleared (offsets differ).
	 */
	vcpu_set_tsc_offset(vcpus[1], 12345678);
	run_vcpu_once(vcpus[1]);
	run_vcpu_once(vcpus[0]);

	ret = __vcpu_get_clock_guest(vcpus[0], &pvti);
	if (ret) {
		/*
		 * Master clock disabled by offset mismatch — old kernel.
		 * -ENODATA is the only legitimate reason to skip; anything
		 * else is a regression, not an old kernel.
		 */
		TEST_ASSERT(errno == ENODATA,
			    "GET_CLOCK_GUEST failed with unexpected errno %d", errno);
		pr_info("  Skipping offset test (master clock requires matched offsets)\n");
		goto case_freq;
	}
	TEST_ASSERT(!(pvti.flags & PVCLOCK_TSC_STABLE_BIT),
		    "PVCLOCK_TSC_STABLE_BIT should be clear with offset-mismatched TSCs");

case_freq:
	/*
	 * Case 3: Different TSC frequency.
	 * Master clock should be disabled entirely.
	 */
	if (!kvm_has_cap(KVM_CAP_TSC_CONTROL)) {
		pr_info("  Skipping frequency-mismatch case (no KVM_CAP_TSC_CONTROL)\n");
		kvm_vm_free(vm);
		return;
	}
	vcpu_ioctl(vcpus[1], KVM_SET_TSC_KHZ,
		   (void *)(unsigned long)(__vcpu_ioctl(vcpus[1], KVM_GET_TSC_KHZ, NULL) / 2));
	/* Write TSC to trigger kvm_synchronize_tsc / kvm_track_tsc_matching */
	vcpu_set_msr(vcpus[1], MSR_IA32_TSC, 0);
	run_vcpu_once(vcpus[1]);

	ret = __vcpu_get_clock_guest(vcpus[0], &pvti);
	TEST_ASSERT(ret && errno == ENODATA,
		    "GET_CLOCK_GUEST should fail with frequency-mismatched TSCs, got %d (errno %d)",
		    ret, errno);

	kvm_vm_free(vm);
}

static void test_clock_guest_with_offsets(void)
{
	struct pvclock_vcpu_time_info pvti0, pvti1, pvti1_after;
	struct kvm_vcpu *vcpus[2];
	struct kvm_vm *vm;
	s64 delta;
	int ret;

	pr_info("Testing KVM_[GS]ET_CLOCK_GUEST with different TSC offsets\n");

	vm = vm_create_with_vcpus(2, guest_code_stable_bit, vcpus);
	configure_pvclock(vm);

	/* Set different TSC offsets on the two vCPUs */
	vcpu_set_tsc_offset(vcpus[0], 0);
	vcpu_set_tsc_offset(vcpus[1], 1000000000ull);

	/* Run both to establish kvmclock */
	run_vcpu_once(vcpus[0]);
	run_vcpu_once(vcpus[1]);

	/* GET_CLOCK_GUEST on both — should succeed (master clock active) */
	ret = __vcpu_get_clock_guest(vcpus[0], &pvti0);
	if (ret) {
		TEST_ASSERT(errno == ENODATA,
			    "GET_CLOCK_GUEST failed with unexpected errno %d", errno);
		pr_info("  Skipping (master clock requires matched offsets on this kernel)\n");
		kvm_vm_free(vm);
		return;
	}
	vcpu_get_clock_guest(vcpus[1], &pvti1);

	/* The tsc_timestamps should differ (different offsets) */
	TEST_ASSERT(pvti0.tsc_timestamp != pvti1.tsc_timestamp,
		    "tsc_timestamps should differ with different offsets");

	/*
	 * Step the VM clock forward so that a silently ignored
	 * KVM_SET_CLOCK_GUEST cannot pass the delta check below: after
	 * the step, the uncorrected clock computed from pvti0 must
	 * diverge from the stepped clock, and only an applied SET
	 * restores the original timeline.
	 */
	{
		struct kvm_clock_data clock_step;

		vm_get_clock(vm, &clock_step);
		clock_step.clock += 10ull * NSEC_PER_SEC;
		clock_step.flags = 0;
		vm_set_clock(vm, &clock_step);
	}

	{
		struct pvclock_vcpu_time_info pvti_stepped;
		s64 diverged;

		vcpu_get_clock_guest(vcpus[0], &pvti_stepped);
		diverged = (s64)(__pvclock_read_cycles(&pvti_stepped,
						     pvti_stepped.tsc_timestamp) -
				 __pvclock_read_cycles(&pvti0,
						     pvti_stepped.tsc_timestamp));
		TEST_ASSERT(diverged > (s64)NSEC_PER_SEC,
			    "clock did not diverge after step, got %ld ns",
			    diverged);
	}

	/* Restore vcpu0's original clock */
	vcpu_set_clock_guest(vcpus[0], &pvti0);

	/* Run vcpu0 to process the clock update */
	run_vcpu_once(vcpus[0]);

	/*
	 * After SET on vcpu0, verify the correction worked by getting
	 * the clock on vcpu0 again. The mul/shift should be the same,
	 * and computing kvmclock at the same TSC should give the same
	 * result as the original (within ±2ns).
	 */
	{
		struct pvclock_vcpu_time_info pvti0_after;
		u64 tsc_now, clk_from_old, clk_from_new;

		vcpu_get_clock_guest(vcpus[0], &pvti0_after);

		TEST_ASSERT(pvti0_after.tsc_to_system_mul == pvti0.tsc_to_system_mul &&
			    pvti0_after.tsc_shift == pvti0.tsc_shift,
			    "mul/shift changed across KVM_SET_CLOCK_GUEST");

		tsc_now = pvti0_after.tsc_timestamp;
		clk_from_old = __pvclock_read_cycles(&pvti0, tsc_now);
		clk_from_new = __pvclock_read_cycles(&pvti0_after, tsc_now);

		delta = (s64)clk_from_new - (s64)clk_from_old;
		TEST_ASSERT(delta >= -2 && delta <= 2,
			    "clock correction delta should be <=2ns, got %ld ns",
			    delta);
	}

	/*
	 * Also verify that vcpu1's clock is still accessible (master
	 * clock still active with different offsets).
	 */
	vcpu_get_clock_guest(vcpus[1], &pvti1_after);

	kvm_vm_free(vm);
}
