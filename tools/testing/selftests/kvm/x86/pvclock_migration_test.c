// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test KVM clock precision across simulated live migration.
 *
 * Verifies that the documented TSC migration procedure (using
 * KVM_VCPU_TSC_OFFSET, KVM_VCPU_TSC_SCALE, KVM_GET_CLOCK, and
 * KVM_SET_CLOCK_GUEST) preserves the kvmclock's relationship to
 * CLOCK_MONOTONIC_RAW — including for vCPUs whose TSCs are offset
 * from one another (same frequency), which no longer disables the
 * master clock.
 *
 * The test:
 * 1. Creates a VM with 3 vCPUs, runs each guest to enable kvmclock
 * 2. Applies divergent TSC offsets to vCPUs 1 and 2
 * 3. Verifies the master clock remains active (KVM_CLOCK_HOST_TSC),
 *    that the guests see PVCLOCK_TSC_STABLE_BIT clear, and that all
 *    vCPUs' pvclocks agree on "now" despite the divergent offsets
 * 4. Does a PTP-like ABA measurement of kvmclock vs CLOCK_MONOTONIC_RAW
 * 5. Follows the documented migration procedure (same host, 1s pause),
 *    migrating each vCPU's TSC individually but setting the KVM clock
 *    only once, via KVM_SET_CLOCK_GUEST on vCPU0
 * 6. Does the same ABA measurement on the destination VM
 * 7. Verifies the kvmclock-vs-monotonic delta is preserved, the
 *    cross-vCPU TSC deltas are preserved, and all destination vCPUs'
 *    pvclocks again agree on "now"
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"

#include <asm/pvclock-abi.h>

#define KVMCLOCK_GPA	0xc0000000ULL
#define NR_VCPUS	3

/*
 * Divergent TSC offsets applied to vCPUs 1 and 2, in guest cycles.
 * Roughly +1s and -0.5s at 1.5 GHz — large enough that any failure
 * to account for them is orders of magnitude outside the ABA bounds.
 */
static const s64 tsc_deltas[NR_VCPUS] = { 0, 1500000000LL, -750000000LL };

static void guest_code(int idx)
{
	wrmsr(MSR_KVM_SYSTEM_TIME_NEW, (KVMCLOCK_GPA + idx * PAGE_SIZE) | 1);

	for (;;)
		GUEST_SYNC(0);
}

static u64 read_kvmclock_ns(struct kvm_vm *vm)
{
	struct kvm_clock_data data = {};

	vm_get_clock(vm, &data);
	return data.clock;
}

static u64 pvclock_read_cycles(struct pvclock_vcpu_time_info *src,
				    u64 tsc)
{
	u64 delta = tsc - src->tsc_timestamp;
	u64 ns;

	if (src->tsc_shift >= 0)
		delta <<= src->tsc_shift;
	else
		delta >>= -(s32)src->tsc_shift;

	ns = (unsigned __int128)delta * src->tsc_to_system_mul >> 32;
	return src->system_time + ns;
}

/*
 * ABA measurement: read CLOCK_MONOTONIC_RAW, kvmclock, CLOCK_MONOTONIC_RAW.
 * Repeat 3 times, keep the reading with the smallest spread.
 */
static void aba_reading(struct kvm_vm *vm, u64 *lo, u64 *kvm_ns,
			u64 *hi)
{
	u64 best_spread = UINT64_MAX;
	int i;

	for (i = 0; i < 3; i++) {
		struct timespec ts1, ts2;
		u64 m1, m2, clk;

		clock_gettime(CLOCK_MONOTONIC_RAW, &ts1);
		clk = read_kvmclock_ns(vm);
		clock_gettime(CLOCK_MONOTONIC_RAW, &ts2);

		m1 = ts1.tv_sec * 1000000000ULL + ts1.tv_nsec;
		m2 = ts2.tv_sec * 1000000000ULL + ts2.tv_nsec;

		if (m2 - m1 < best_spread) {
			best_spread = m2 - m1;
			*lo = m1;
			*kvm_ns = clk;
			*hi = m2;
		}
	}
}

static struct kvm_vm *create_vm(struct kvm_vcpu **vcpus, u32 freq_khz)
{
	struct kvm_vm *vm;
	int i;

	vm = vm_create_with_vcpus(NR_VCPUS, guest_code, vcpus);

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS,
				    KVMCLOCK_GPA, 1, NR_VCPUS, 0);
	virt_map(vm, KVMCLOCK_GPA, KVMCLOCK_GPA, NR_VCPUS);

	for (i = 0; i < NR_VCPUS; i++) {
		vcpu_args_set(vcpus[i], 1, i);
		/* Set guest TSC frequency (may trigger scaling) */
		vcpu_ioctl(vcpus[i], KVM_SET_TSC_KHZ,
			   (void *)(unsigned long)freq_khz);
	}
	return vm;
}

static void run_to_sync(struct kvm_vcpu *vcpu)
{
	struct ucall uc;

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);
}

/*
 * Compute a vCPU's guest TSC for a given host TSC value, using the
 * vCPU's scale and offset as saved from KVM_VCPU_TSC_SCALE/OFFSET.
 */
static u64 host_to_guest_tsc(struct kvm_vcpu_tsc_scale *scale, u64 ofs,
			     u64 host_tsc)
{
	if (scale->tsc_frac_bits)
		return ((unsigned __int128)host_tsc * scale->tsc_ratio
			>> scale->tsc_frac_bits) + ofs;
	return host_tsc + ofs;
}

/*
 * Verify that all vCPUs agree on the KVM clock, despite having
 * different TSC offsets. Take one atomic {host_tsc, kvmclock} pair
 * for the whole VM, derive each vCPU's guest TSC at that instant,
 * and evaluate each vCPU's pvti at its own guest TSC. All must give
 * the same nanosecond value (same instant, same clock), and must
 * match what KVM_GET_CLOCK itself said.
 */
static void check_cross_vcpu_coherence(struct kvm_vm *vm,
				       struct kvm_vcpu **vcpus,
				       struct pvclock_vcpu_time_info *pvtis,
				       const char *what)
{
	struct kvm_clock_data now = {};
	u64 clk[NR_VCPUS];
	int i;

	vm_get_clock(vm, &now);
	TEST_ASSERT(now.flags & KVM_CLOCK_HOST_TSC,
		    "%s: master clock inactive with divergent TSC offsets",
		    what);

	for (i = 0; i < NR_VCPUS; i++) {
		struct kvm_vcpu_tsc_scale scale = {};
		u64 ofs = vcpu_get_tsc_offset(vcpus[i]);
		u64 guest_tsc;

		vcpu_device_attr_get(vcpus[i], KVM_VCPU_TSC_CTRL,
				     KVM_VCPU_TSC_SCALE, &scale);
		guest_tsc = host_to_guest_tsc(&scale, ofs, now.host_tsc);
		clk[i] = pvclock_read_cycles(&pvtis[i], guest_tsc);

		TEST_ASSERT(!(pvtis[i].flags & PVCLOCK_TSC_STABLE_BIT),
			    "%s: vCPU%d still advertises TSC_STABLE with divergent offsets",
			    what, i);
	}

	for (i = 1; i < NR_VCPUS; i++) {
		s64 d = (s64)(clk[i] - clk[0]);

		pr_info("  %s: vCPU%d vs vCPU0 kvmclock delta %" PRId64 " ns\n",
			what, i, d);
		TEST_ASSERT(d >= -2 && d <= 2,
			    "%s: vCPU%d kvmclock disagrees with vCPU0 by %" PRId64 " ns",
			    what, i, d);
	}

	/* And all of them must agree with KVM_GET_CLOCK itself */
	s64 d0 = (s64)(clk[0] - now.clock);
	pr_info("  %s: vCPU0 pvclock vs KVM_GET_CLOCK delta %" PRId64 " ns\n",
		what, d0);
	TEST_ASSERT(d0 >= -2 && d0 <= 2,
		    "%s: vCPU0 pvclock disagrees with KVM_GET_CLOCK by %" PRId64 " ns",
		    what, d0);
}

int main(void)
{
	struct pvclock_vcpu_time_info pvti_src[NR_VCPUS];
	struct pvclock_vcpu_time_info pvti_dst_ioctl[NR_VCPUS];
	struct kvm_clock_data clock_src, clock_dst;
	struct kvm_vcpu_tsc_scale scale_src[NR_VCPUS], scale_dst;
	struct kvm_vcpu *vcpus[NR_VCPUS];
	struct kvm_vm *vm;
	u64 mono_before, kvm_before, kvm_after;
	s64 delta_before;
	u64 ofs_src[NR_VCPUS], tsc_src[NR_VCPUS], tsc_dst, raw_dst;
	u64 ofs_dst[NR_VCPUS];
	u64 host_tsc_src, host_tsc_dst;
	u64 time_src, time_dst;
	s64 delta_t;
	u32 freq_khz = 1500000; /* 1.5 GHz — forces TSC scaling */
	int i, pass;

	TEST_REQUIRE(sys_clocksource_is_based_on_tsc());
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_TSC_CONTROL));
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_CLOCK_GUEST));

	/* === SOURCE SIDE === */
	pr_info("=== Source VM ===\n");
	vm = create_vm(vcpus, freq_khz);

	/* Run each guest to enable its kvmclock */
	for (i = 0; i < NR_VCPUS; i++)
		run_to_sync(vcpus[i]);

	/*
	 * Apply divergent TSC offsets. Same frequency, different offsets:
	 * this must no longer disable the master clock, but must clear
	 * PVCLOCK_TSC_STABLE_BIT.
	 */
	for (i = 1; i < NR_VCPUS; i++)
		vcpu_set_tsc_offset(vcpus[i],
				    vcpu_get_tsc_offset(vcpus[i]) + tsc_deltas[i]);

	/*
	 * Re-run each vCPU twice. The offset writes leave a masterclock
	 * update pending on vCPUs 1 and 2; the first pass processes it and
	 * broadcasts KVM_REQ_CLOCK_UPDATE to every vCPU, and the second
	 * pass has each vCPU rewrite its guest-visible pvclock page with
	 * PVCLOCK_TSC_STABLE_BIT now clear. A single pass would leave
	 * vCPU0's page stale: its rewrite happens before the broadcast.
	 */
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < NR_VCPUS; i++)
			run_to_sync(vcpus[i]);

	/* Fetch each vCPU's pvti and verify cross-vCPU coherence */
	for (i = 0; i < NR_VCPUS; i++)
		vcpu_get_clock_guest(vcpus[i], &pvti_src[i]);
	check_cross_vcpu_coherence(vm, vcpus, pvti_src, "source");

	/* The guest-visible pvti pages must also show TSC_STABLE clear */
	for (i = 0; i < NR_VCPUS; i++) {
		struct pvclock_vcpu_time_info *pvti =
			addr_gpa2hva(vm, KVMCLOCK_GPA + i * getpagesize());

		TEST_ASSERT(!(pvti->flags & PVCLOCK_TSC_STABLE_BIT),
			    "vCPU%d guest pvti advertises TSC_STABLE with divergent offsets", i);
	}

	/* ABA measurement: kvmclock vs CLOCK_MONOTONIC_RAW */
	u64 src_mono_lo, src_mono_hi;
	aba_reading(vm, &src_mono_lo, &kvm_before, &src_mono_hi);
	mono_before = (src_mono_lo + src_mono_hi) / 2;
	delta_before = (s64)(kvm_before - mono_before);
	pr_info("  kvmclock - MONOTONIC_RAW = %" PRId64 " ns (±%" PRIu64 " ns)\n",
		delta_before, (src_mono_hi - src_mono_lo) / 2);

	/* Step 1: KVM_GET_CLOCK for atomic {host_tsc, realtime} */
	memset(&clock_src, 0, sizeof(clock_src));
	clock_src.flags = KVM_CLOCK_REALTIME;
	vm_get_clock(vm, &clock_src);
	TEST_ASSERT(clock_src.flags & KVM_CLOCK_HOST_TSC,
		    "KVM_GET_CLOCK did not provide host_tsc (no master clock?)");
	host_tsc_src = clock_src.host_tsc;
	time_src = clock_src.realtime;

	/* Step 2: Save each vCPU's TSC offset and scale */
	for (i = 0; i < NR_VCPUS; i++) {
		ofs_src[i] = vcpu_get_tsc_offset(vcpus[i]);
		memset(&scale_src[i], 0, sizeof(scale_src[i]));
		vcpu_device_attr_get(vcpus[i], KVM_VCPU_TSC_CTRL,
				     KVM_VCPU_TSC_SCALE, &scale_src[i]);

		/* Compute this vCPU's guest TSC at Tsrc */
		tsc_src[i] = host_to_guest_tsc(&scale_src[i], ofs_src[i],
					       host_tsc_src);
		pr_info("  vCPU%d: TSC freq=%u kHz, offset=%" PRId64 "\n",
			i, freq_khz, (s64)ofs_src[i]);
	}

	/* Step 3: KVM_GET_CLOCK_GUEST (already fetched above as pvti_src[]) */

	kvm_vm_free(vm);

	/* === PAUSE (simulate migration) === */
	pr_info("=== Pausing 1 second ===\n");
	sleep(1);

	/* === DESTINATION SIDE === */
	pr_info("=== Destination VM ===\n");
	/* Step 4: create + KVM_SET_TSC_KHZ (in create_vm) */
	vm = create_vm(vcpus, freq_khz);

	/* Step 5: KVM_GET_CLOCK for atomic {host_tsc, realtime} pair.
	 * Master clock is active from VM creation.
	 */
	memset(&clock_dst, 0, sizeof(clock_dst));
	vm_get_clock(vm, &clock_dst);
	TEST_ASSERT(clock_dst.flags & KVM_CLOCK_HOST_TSC,
		    "KVM_GET_CLOCK did not provide host_tsc (no master clock?)");
	host_tsc_dst = clock_dst.host_tsc;
	time_dst = clock_dst.realtime;

	/* Step 6: ΔT */
	delta_t = (s64)(time_dst - time_src);

	/* Step 7: Compute and set each vCPU's destination offset */
	memset(&scale_dst, 0, sizeof(scale_dst));
	vcpu_device_attr_get(vcpus[0], KVM_VCPU_TSC_CTRL, KVM_VCPU_TSC_SCALE,
			     &scale_dst);

	if (scale_dst.tsc_frac_bits)
		raw_dst = (unsigned __int128)host_tsc_dst * scale_dst.tsc_ratio
			  >> scale_dst.tsc_frac_bits;
	else
		raw_dst = host_tsc_dst;

	for (i = 0; i < NR_VCPUS; i++) {
		tsc_dst = tsc_src[i] + (u64)((s64)freq_khz * delta_t / 1000000LL);
		ofs_dst[i] = tsc_dst - raw_dst;
		vcpu_set_tsc_offset(vcpus[i], ofs_dst[i]);
	}

	/*
	 * The cross-vCPU TSC relationships must be preserved exactly:
	 * every vCPU's offset moved by the same amount, so the deltas
	 * between them are untouched by the CLOCK_REALTIME imprecision.
	 */
	for (i = 1; i < NR_VCPUS; i++) {
		s64 src_delta = (s64)(ofs_src[i] - ofs_src[0]);
		s64 dst_delta = (s64)(ofs_dst[i] - ofs_dst[0]);

		pr_info("  vCPU%d-vCPU0 TSC delta: src %" PRId64
			", dst %" PRId64 " cycles\n", i, src_delta, dst_delta);
		TEST_ASSERT(src_delta == dst_delta,
			    "vCPU%d TSC delta not preserved: %" PRId64 " -> %" PRId64,
			    i, src_delta, dst_delta);
	}

	/*
	 * The TSC offset delta introduced by using CLOCK_REALTIME to
	 * estimate elapsed time. On same host, the correct offset is
	 * ofs_src; the difference is the CLOCK_REALTIME-vs-TSC error.
	 */
	s64 tsc_ofs_delta = (s64)(ofs_dst[0] - ofs_src[0]);
	s64 tsc_ofs_delta_ns = tsc_ofs_delta * 1000000LL / freq_khz;
	pr_info("  Destination TSC offset=%" PRId64
		", imprecision from CLOCK_REALTIME: %" PRId64 " cycles = %"
		PRId64 " ns\n", (s64)ofs_dst[0], tsc_ofs_delta, tsc_ofs_delta_ns);

	/*
	 * Step 8: KVM_SET_CLOCK_GUEST — once, via vCPU0. The other
	 * vCPUs' clocks must come out right too: the KVM clock is
	 * VM-wide, and each vCPU's pvti relates it to that vCPU's
	 * own TSC.
	 */
	vcpu_set_clock_guest(vcpus[0], &pvti_src[0]);

	/* Run each guest to write its pvclock page on the destination */
	for (i = 0; i < NR_VCPUS; i++)
		run_to_sync(vcpus[i]);

	/* Verify cross-vCPU coherence on the destination */
	for (i = 0; i < NR_VCPUS; i++)
		vcpu_get_clock_guest(vcpus[i], &pvti_dst_ioctl[i]);
	check_cross_vcpu_coherence(vm, vcpus, pvti_dst_ioctl, "dest");

	/* ABA measurement on destination */
	u64 mono_lo, mono_hi;
	aba_reading(vm, &mono_lo, &kvm_after, &mono_hi);

	/*
	 * The kvmclock is tied to the guest TSC via SET_CLOCK_GUEST.
	 * The guest TSC is offset from the correct value by tsc_ofs_delta_ns
	 * (due to CLOCK_REALTIME imprecision). So the kvmclock should be
	 * offset from CLOCK_MONOTONIC_RAW by exactly:
	 *   (original delta) + tsc_ofs_delta_ns
	 *
	 * The "original delta" has uncertainty from the source ABA spread,
	 * and the measurement has uncertainty from the destination ABA spread.
	 * Verify the expected value falls within the combined bounds.
	 */
	s64 delta_before_lo = (s64)(kvm_before - src_mono_hi);
	s64 delta_before_hi = (s64)(kvm_before - src_mono_lo);
	s64 expected_lo = delta_before_lo + tsc_ofs_delta_ns;
	s64 expected_hi = delta_before_hi + tsc_ofs_delta_ns;
	s64 actual_lo = (s64)(kvm_after - mono_hi);
	s64 actual_hi = (s64)(kvm_after - mono_lo);

	/* Show the shift relative to the source measurement */
	s64 expected_mid = tsc_ofs_delta_ns;
	s64 expected_err = (s64)(src_mono_hi - src_mono_lo) / 2;
	s64 actual_mid = ((actual_lo + actual_hi) / 2) - delta_before;
	s64 actual_err = (s64)(mono_hi - mono_lo) / 2;
	pr_info("  kvmclock-mono shift: expected %" PRId64 " ns (±%" PRId64
		"), measured %" PRId64 " ns (±%" PRId64 ")\n",
		expected_mid, expected_err, actual_mid, actual_err);

	/* The ranges must overlap */
	TEST_ASSERT(expected_hi >= actual_lo && expected_lo <= actual_hi,
		    "Ranges don't overlap: expected [%" PRId64 ", %" PRId64
		    "] measured [%" PRId64 ", %" PRId64 "]",
		    expected_lo, expected_hi, actual_lo, actual_hi);

	/*
	 * Direct pvclock verification: read each destination pvclock page
	 * (as written for the guest) and verify that computing kvmclock
	 * from the source pvti and the destination pvti at the same
	 * instant gives the same result, for every vCPU.
	 *
	 * Get one atomic {host_tsc, kvmclock} pair, derive each vCPU's
	 * guest TSC at that instant, then compute kvmclock from both
	 * pvclock structs. The source pvti evaluates at the *migrated*
	 * guest TSC, i.e. shifted by the CLOCK_REALTIME imprecision that
	 * was baked into the offsets — which is exactly what "the clock
	 * follows the TSC" means.
	 */
	struct kvm_clock_data clock_now = {};
	vm_get_clock(vm, &clock_now);
	pr_info("  KVM_GET_CLOCK:  %" PRIu64 " ns\n", (u64)clock_now.clock);

	u64 host_tsc_now = clock_now.host_tsc;

	for (i = 0; i < NR_VCPUS; i++) {
		struct pvclock_vcpu_time_info *pvti_page =
			addr_gpa2hva(vm, KVMCLOCK_GPA + i * getpagesize());
		u64 guest_tsc_now = host_to_guest_tsc(&scale_dst, ofs_dst[i],
						      host_tsc_now);
		u64 clk_from_src = pvclock_read_cycles(&pvti_src[i],
						       guest_tsc_now);
		u64 clk_from_dst = pvclock_read_cycles(pvti_page,
						       guest_tsc_now);
		s64 pvclock_delta = (s64)(clk_from_src - clk_from_dst);

		pr_info("  vCPU%d pvclock direct: src=%" PRIu64 " dst=%" PRIu64
			" delta=%" PRId64 " ns\n", i, clk_from_src,
			clk_from_dst, pvclock_delta);

		TEST_ASSERT(pvclock_delta >= -2 && pvclock_delta <= 2,
			    "vCPU%d pvclock src vs dst disagree by %" PRId64 " ns",
			    i, pvclock_delta);
	}

	/*
	 * Tight ABA: compare pvclock_read() directly (no ioctl) against
	 * CLOCK_MONOTONIC_RAW. The spread should be much smaller since
	 * there's no syscall between the two clock_gettime calls — just
	 * rdtsc + userspace mul/shift.
	 */
	struct pvclock_vcpu_time_info *pvti0 = addr_gpa2hva(vm, KVMCLOCK_GPA);
	u64 tight_mono_lo = 0, tight_mono_hi = 0, tight_kvm = 0;
	u64 tight_best_spread = UINT64_MAX;
	for (i = 0; i < 3; i++) {
		struct timespec ts1, ts2;
		u64 m1, m2, tsc, clk;

		clock_gettime(CLOCK_MONOTONIC_RAW, &ts1);
		tsc = rdtsc();
		clock_gettime(CLOCK_MONOTONIC_RAW, &ts2);

		m1 = ts1.tv_sec * 1000000000ULL + ts1.tv_nsec;
		m2 = ts2.tv_sec * 1000000000ULL + ts2.tv_nsec;

		/* Scale host TSC to vCPU0's guest TSC */
		tsc = host_to_guest_tsc(&scale_dst, ofs_dst[0], tsc);

		clk = pvclock_read_cycles(pvti0, tsc);

		if (m2 - m1 < tight_best_spread) {
			tight_best_spread = m2 - m1;
			tight_mono_lo = m1;
			tight_mono_hi = m2;
			tight_kvm = clk;
		}
	}
	pr_info("  Tight ABA spread: %" PRIu64 " ns (best of 3)\n", tight_best_spread);

	s64 tight_expected_lo = delta_before_lo + tsc_ofs_delta_ns;
	s64 tight_expected_hi = delta_before_hi + tsc_ofs_delta_ns;
	s64 tight_actual_lo = (s64)(tight_kvm - tight_mono_hi);
	s64 tight_actual_hi = (s64)(tight_kvm - tight_mono_lo);
	s64 tight_actual_mid = ((tight_actual_lo + tight_actual_hi) / 2) - delta_before;
	s64 tight_actual_err = (s64)(tight_mono_hi - tight_mono_lo) / 2;

	pr_info("  Tight kvmclock-mono shift: expected %" PRId64
		" ns (±%" PRId64 "), measured %" PRId64 " ns (±%" PRId64 ")\n",
		expected_mid, expected_err, tight_actual_mid, tight_actual_err);

	TEST_ASSERT(tight_expected_hi >= tight_actual_lo &&
		    tight_expected_lo <= tight_actual_hi,
		    "Tight ABA ranges don't overlap");

	kvm_vm_free(vm);
	pr_info("PASS: kvmclock offset matches TSC delta from CLOCK_REALTIME"
		" (%" PRId64 " ns) within ABA bounds\n", tsc_ofs_delta_ns);
	return 0;
}
