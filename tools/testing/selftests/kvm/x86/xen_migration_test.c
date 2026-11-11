// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test Xen runstate (steal time) preservation across simulated migration.
 *
 * Verifies that the kernel correctly accounts the migration gap as
 * steal time (runnable) when runstate data is saved and restored
 * precisely, but real time elapses during the migration.
 *
 * The key insight: userspace saves the runstate with state=RUNSTATE_runnable
 * (the vCPU is not running during migration). On restore, the kernel sees
 * that kvmclock has advanced past state_entry_time, and accounts the
 * difference as time spent in the runnable state.
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"

#include <asm/pvclock-abi.h>

#define SHINFO_GPA	0xc0000000ULL
#define RUNSTATE_GPA	(SHINFO_GPA + 0x1000)

#define RUNSTATE_running  0
#define RUNSTATE_runnable 1
#define RUNSTATE_blocked  2
#define RUNSTATE_offline  3

/*
 * The 64-bit (long mode) layout: 'state' is followed by 4 bytes of
 * padding so state_entry_time is naturally aligned. The VM is placed
 * in long mode explicitly below; without that, KVM would latch 32-bit
 * mode (no hypercall-page write ever happens here to latch it from
 * EFER) and write the packed compat layout instead.
 */
struct vcpu_runstate_info {
	u32 state;
	u64 state_entry_time;
	u64 time[4];
};

static void guest_code(void)
{
	volatile struct vcpu_runstate_info *rs =
		(void *)(unsigned long)RUNSTATE_GPA;

	/*
	 * Report runstate times — no need to enable the kvmclock MSR,
	 * the kernel writes runstate using its internal kvmclock.
	 */
	GUEST_SYNC_ARGS(0, rs->time[RUNSTATE_runnable],
			rs->time[RUNSTATE_running], 0, 0);
}

static struct kvm_vm *create_xen_vm(struct kvm_vcpu **vcpu)
{
	struct kvm_vm *vm;
	int xen_caps;

	vm = vm_create_with_one_vcpu(vcpu, guest_code);

	xen_caps = kvm_check_cap(KVM_CAP_XEN_HVM);
	TEST_REQUIRE(xen_caps & KVM_XEN_HVM_CONFIG_SHARED_INFO);
	TEST_REQUIRE(xen_caps & KVM_XEN_HVM_CONFIG_RUNSTATE);

	/* Map pages */
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS,
				    SHINFO_GPA, 1, 2, 0);
	virt_map(vm, SHINFO_GPA, SHINFO_GPA, 2);

	/* Enable Xen HVM with MSR interception (enables runstate tracking) */
	struct kvm_xen_hvm_config cfg = {
		.flags = KVM_XEN_HVM_CONFIG_INTERCEPT_HCALL,
		.msr = 0x40000000,
	};
	vm_ioctl(vm, KVM_XEN_HVM_CONFIG, &cfg);

	/* The guest runs in long mode; make the runstate layout match. */
	struct kvm_xen_hvm_attr lm = {
		.type = KVM_XEN_ATTR_TYPE_LONG_MODE,
		.u.long_mode = 1,
	};
	vm_ioctl(vm, KVM_XEN_HVM_SET_ATTR, &lm);

	/* Set shared_info */
	struct kvm_xen_hvm_attr ha = {
		.type = KVM_XEN_ATTR_TYPE_SHARED_INFO,
		.u.shared_info.gfn = SHINFO_GPA >> 12,
	};
	vm_ioctl(vm, KVM_XEN_HVM_SET_ATTR, &ha);

	/* Set runstate address */
	struct kvm_xen_vcpu_attr rs_addr = {
		.type = KVM_XEN_VCPU_ATTR_TYPE_RUNSTATE_ADDR,
		.u.gpa = RUNSTATE_GPA,
	};
	vcpu_ioctl(*vcpu, KVM_XEN_VCPU_SET_ATTR, &rs_addr);

	return vm;
}

int main(void)
{
	struct pvclock_vcpu_time_info pvti;
	struct kvm_xen_vcpu_attr runstate_save;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	u64 tsc_offset;
	int ret;

	TEST_REQUIRE(sys_clocksource_is_based_on_tsc());
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_CLOCK_GUEST));

	ksft_print_header();
	ksft_set_plan(1);

	/* === SOURCE SIDE === */
	pr_info("=== Source: create VM and run guest ===\n");
	vm = create_xen_vm(&vcpu);

	/* Run guest once to accumulate some runstate time */
	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);

	pr_info("  Guest sees: runnable=%" PRIu64 " running=%" PRIu64 "\n",
		uc.args[2], uc.args[3]);

	/* Save clock state */
	vcpu_get_clock_guest(vcpu, &pvti);

	/*
	 * Save the guest TSC offset. This test migrates to a new VM on
	 * the same host, so restoring the same offset makes the guest
	 * TSC continue uninterrupted across the migration gap, and the
	 * restored pvclock (KVM_SET_CLOCK_GUEST) then yields a kvmclock
	 * which has also kept running across the gap. (A real migration
	 * to a different host would compute the destination offset from
	 * KVM_GET_CLOCK's {host_tsc, realtime} pair as described in
	 * Documentation/virt/kvm/devices/vcpu.rst.)
	 */
	tsc_offset = vcpu_get_tsc_offset(vcpu);

	/* Save runstate — the vCPU is now "runnable" (not running) */
	runstate_save.type = KVM_XEN_VCPU_ATTR_TYPE_RUNSTATE_DATA;
	vcpu_ioctl(vcpu, KVM_XEN_VCPU_GET_ATTR, &runstate_save);

	/*
	 * Transition to runnable state before saving — the vCPU is
	 * not running during migration.
	 */
	runstate_save.u.runstate.state = RUNSTATE_runnable;

	pr_info("  Saved runstate: running=%" PRIu64 " runnable=%" PRIu64
		" entry=%" PRIu64 "\n",
		(u64)runstate_save.u.runstate.time_running,
		(u64)runstate_save.u.runstate.time_runnable,
		(u64)runstate_save.u.runstate.state_entry_time);

	u64 saved_runnable = runstate_save.u.runstate.time_runnable;

	kvm_vm_free(vm);

	/* === MIGRATION GAP === */
	pr_info("=== Simulating migration (sleeping 10ms) ===\n");
	usleep(10000);

	/* === DESTINATION SIDE === */
	pr_info("=== Destination: create new VM and restore ===\n");
	vm = create_xen_vm(&vcpu);

	/* Restore the guest TSC offset (same host: TSC continues) */
	vcpu_set_tsc_offset(vcpu, tsc_offset);

	/* Restore clock — kvmclock will now be ~10ms ahead of the snapshot */
	vcpu_set_clock_guest(vcpu, &pvti);

	/* Restore runstate exactly as saved (state=runnable) */
	runstate_save.type = KVM_XEN_VCPU_ATTR_TYPE_RUNSTATE_DATA;
	ret = __vcpu_ioctl(vcpu, KVM_XEN_VCPU_SET_ATTR, &runstate_save);
	TEST_ASSERT(!ret, "Restore runstate failed: errno %d", errno);

	/*
	 * Run the guest. When the vCPU enters vcpu_run, the kernel
	 * transitions from RUNSTATE_runnable to RUNSTATE_running.
	 * It computes: delta = kvmclock_now - state_entry_time
	 * This delta (which includes the migration gap) is added to
	 * time_runnable (steal time).
	 */
	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);

	u64 guest_runnable = uc.args[2];
	u64 guest_running = uc.args[3];

	pr_info("  Guest sees: runnable=%" PRIu64 " running=%" PRIu64 "\n",
		guest_runnable, guest_running);

	u64 steal_increase = guest_runnable - saved_runnable;
	pr_info("  Steal time increase: %" PRIu64 " ns (migration gap)\n",
		steal_increase);

	/*
	 * The steal time increase should be at least 10ms (the sleep).
	 * The actual gap runs from the source's state_entry_time to the
	 * destination's kvmclock "now" at vcpu_load time, which includes
	 * everything from the source guest's last runstate transition
	 * through VM teardown and re-creation — so the upper bound exists
	 * only to catch wild miscalculation (e.g. an unscaled TSC delta),
	 * and is deliberately generous for slow or loaded hosts.
	 */
	TEST_ASSERT(steal_increase >= 10000000ULL &&
		    steal_increase < 60000000000ULL,
		    "Steal time increase %" PRIu64 " ns not in expected range "
		    "[10ms, 60s]", steal_increase);

	kvm_vm_free(vm);
	ksft_test_result_pass("migration gap accounted as steal time\n");
	ksft_finished();
}
