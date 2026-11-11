// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test that the first userspace write to MSR_IA32_TSC takes effect
 * precisely, and is not subjected to the 1-second "slop" heuristic
 * which is only supposed to apply between successive *userspace*
 * writes (kvm->arch.user_set_tsc).
 *
 * The kernel synchronizes the TSC internally when a vCPU is created
 * (and when its frequency is set). If any of those kernel-internal
 * paths incorrectly sets user_set_tsc, then the first genuine write
 * from userspace which happens to fall within 1 second of virtual
 * cycle time of the kernel's default generation is "corrected" to
 * match that generation instead of being honoured exactly. That
 * breaks the restore of a guest which has genuinely been running
 * for less than one second.
 *
 * Simulate exactly that: create a vCPU (kernel establishes a default
 * TSC generation starting near zero), then perform the first
 * host-initiated write with a value corresponding to ~500ms of guest
 * runtime. If the slop heuristic fires, the written value is snapped
 * back to the kernel's generation (near zero) and the TSC reads back
 * hundreds of milliseconds low. Repeat with an explicit
 * KVM_SET_TSC_KHZ on the never-run vCPU before the write: that is
 * another kernel-internal synchronization which must not arm the
 * heuristic (nor open a generation that swallows the first write).
 */
#include <time.h>

#include "kvm_util.h"
#include "processor.h"

/*
 * Returns false when the attempt was inconclusive: a snapped-back value
 * tracks time since vCPU creation, so if creation-to-write time gets
 * anywhere near the written 500ms, a buggy kernel's value could land
 * inside the assertions' tolerance and pass. The caller retries.
 */
static bool test_first_write(bool set_freq)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 freq_khz, t_write, t_read, slack_cycles, mono_ns, create_ns, read_ns;
	u64 freq_ns;
	struct timespec ts;
	int r;

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	create_ns = ts.tv_sec * 1000000000ULL + ts.tv_nsec;
	freq_ns = create_ns;

	vm = vm_create_with_one_vcpu(&vcpu, NULL);

	if (set_freq) {
		/*
		 * Halve the frequency so this is a real change, exercising
		 * the frequency resynchronization path rather than the
		 * unchanged-frequency no-op.
		 */
		r = __vcpu_ioctl(vcpu, KVM_GET_TSC_KHZ, NULL);
		TEST_ASSERT(r > 0, "KVM_GET_TSC_KHZ failed");
		vcpu_ioctl(vcpu, KVM_SET_TSC_KHZ,
			   (void *)(unsigned long)(r / 2));
		clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
		freq_ns = ts.tv_sec * 1000000000ULL + ts.tv_nsec;
	}

	r = __vcpu_ioctl(vcpu, KVM_GET_TSC_KHZ, NULL);
	TEST_ASSERT(r > 0, "KVM_GET_TSC_KHZ failed");
	freq_khz = r;

	/*
	 * The first user write: a guest TSC corresponding to 500ms of
	 * runtime. This is within 1s (of virtual cycle time) of the
	 * kernel's default generation, so it is exactly the case that
	 * the slop heuristic would destroy if it were (incorrectly)
	 * armed by the kernel's own internal TSC synchronization.
	 */
	t_write = freq_khz * 500ULL;		/* khz * ms = cycles */

	/*
	 * Measure only the write..read window (a window measured from
	 * before creation would also bound a snapped-back value), and
	 * insist the write lands well before 500ms of creation time so
	 * a snapped-back value cannot sit inside the tolerance.
	 */
	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	mono_ns = ts.tv_sec * 1000000000ULL + ts.tv_nsec;

	if (mono_ns - create_ns > 250000000ULL) {
		pr_info("  creation took %lu ms, retrying for a conclusive run\n",
			(mono_ns - create_ns) / 1000000);
		kvm_vm_free(vm);
		return false;
	}

	vcpu_set_msr(vcpu, MSR_IA32_TSC, t_write);

	t_read = vcpu_get_msr(vcpu, MSR_IA32_TSC);

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	read_ns = ts.tv_sec * 1000000000ULL + ts.tv_nsec;

	/*
	 * Bound the whole creation..read interval too: a snapped-back
	 * value tracks it, so letting it approach the written 500ms
	 * (via a stall between the two MSR ioctls, which the slack
	 * below would otherwise absorb) would let a buggy kernel pass.
	 */
	if (read_ns - create_ns > 400000000ULL) {
		pr_info("  creation..read took %lu ms, retrying for a conclusive run\n",
			(read_ns - create_ns) / 1000000);
		kvm_vm_free(vm);
		return false;
	}

	/*
	 * In the set_freq case a buggy kernel carries the creation-rate
	 * TSC across the frequency change, where it reads (expressed at
	 * the halved rate) as the creation..freq-change plus the
	 * creation..read time in milliseconds. Keep that sum comfortably
	 * below the written 500ms, or a snapped-back value could sit
	 * above t_write and pass the assertions.
	 */
	if ((freq_ns - create_ns) + (read_ns - create_ns) > 430000000ULL) {
		pr_info("  freq-change at %lu ms + read at %lu ms, retrying for a conclusive run\n",
			(freq_ns - create_ns) / 1000000,
			(read_ns - create_ns) / 1000000);
		kvm_vm_free(vm);
		return false;
	}

	mono_ns = read_ns - mono_ns;

	/*
	 * The TSC advances between the write and the read; bound the
	 * difference by the measured elapsed time around the two ioctls
	 * plus 10ms of slop, so a descheduled test cannot flake. If the
	 * write was snapped to the kernel's default generation, the
	 * value read back is ~500ms low (i.e. below t_write), which is
	 * unambiguous.
	 */
	slack_cycles = freq_khz * (mono_ns / 1000000ULL + 10);

	TEST_ASSERT(t_read >= t_write,
		    "TSC went backwards from explicit write: wrote %lu, read %lu"
		    " (first userspace write was subjected to 1-second slop?)",
		    t_write, t_read);
	TEST_ASSERT(t_read - t_write < slack_cycles,
		    "TSC read back too far from written value: wrote %lu, read %lu",
		    t_write, t_read);

	kvm_vm_free(vm);
	return true;
}

static void run_first_write(bool set_freq)
{
	const char *name = set_freq ? "first write after KVM_SET_TSC_KHZ"
				    : "first write";
	int i;

	for (i = 0; i < 5; i++) {
		if (test_first_write(set_freq)) {
			ksft_test_result_pass("%s\n", name);
			return;
		}
	}

	/*
	 * Inconclusive runs — either gate: slow vCPU creation, or a
	 * stall between the MSR write and read — reflect host
	 * scheduling load, not the behaviour under test; record a skip
	 * rather than report a kernel regression, without discarding a
	 * conclusive result the other case already established.
	 */
	ksft_test_result_skip("%s: host timing repeatedly too slow for a conclusive run\n",
			      name);
}

int main(void)
{
	ksft_print_header();
	ksft_set_plan(2);

	run_first_write(false);

	if (kvm_has_cap(KVM_CAP_TSC_CONTROL))
		run_first_write(true);
	else
		ksft_test_result_skip("first write after KVM_SET_TSC_KHZ: no KVM_CAP_TSC_CONTROL\n");

	ksft_finished();
}
