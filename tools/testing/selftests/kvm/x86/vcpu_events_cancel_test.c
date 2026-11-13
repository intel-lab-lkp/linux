// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test KVM_VCPUEVENT_CANCEL_HCALL without a cancellable completion: the
 * cancel must fail with EBUSY and disturb nothing, whether nothing at
 * all is pending or the pending completion belongs to KVM (a PIO
 * emulation continuation), and an undefined flags bit must still fail
 * with EINVAL, as must the flag in the events KVM_RUN syncs from
 * kvm_run.  The positive paths need a hypercall exit and live in the
 * Hyper-V forwarding test (hyperv_forward_hcall) later in this series.
 */
#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"

#define TEST_PORT	0xd00d

static void guest_code(void)
{
	asm volatile("outb %%al, %%dx" :: "a"(0xaa), "d"(TEST_PORT));
	GUEST_DONE();
}

/*
 * The cancel must fail with EBUSY and leave the vCPU's event state as
 * KVM_GET_VCPU_EVENTS reported it.
 */
static void check_cancel_refused(struct kvm_vcpu *vcpu)
{
	struct kvm_vcpu_events events, after;
	int r;

	vcpu_events_get(vcpu, &events);
	events.flags |= KVM_VCPUEVENT_CANCEL_HCALL;
	r = __vcpu_ioctl(vcpu, KVM_SET_VCPU_EVENTS, &events);
	TEST_ASSERT(r == -1 && errno == EBUSY,
		    "Cancel with nothing to cancel: r = %d, errno = %d",
		    r, errno);

	events.flags &= ~KVM_VCPUEVENT_CANCEL_HCALL;
	vcpu_events_get(vcpu, &after);
	TEST_ASSERT(!memcmp(&events, &after, sizeof(events)),
		    "Failed cancel changed the vCPU's events");
}

int main(int argc, char *argv[])
{
	struct kvm_vcpu_events events;
	struct kvm_vcpu *vcpu;
	struct kvm_regs regs, after;
	struct kvm_vm *vm;
	struct ucall uc;
	long cap;
	int r;

	cap = kvm_check_cap(KVM_CAP_VCPU_EVENTS);
	TEST_REQUIRE(cap & KVM_VCPU_EVENTS_CANCEL_HCALL);
	TEST_ASSERT(cap & KVM_VCPU_EVENTS_BASE,
		    "KVM_CAP_VCPU_EVENTS lost its base bit: %#lx", cap);

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);

	/* Nothing pending at all. */
	check_cancel_refused(vcpu);

	/*
	 * An undefined flags bit is still unknown.  Flags are allocated from
	 * the bottom, so probe the top bit rather than the next free one.
	 */
	vcpu_events_get(vcpu, &events);
	events.flags |= 1U << 31;
	r = __vcpu_ioctl(vcpu, KVM_SET_VCPU_EVENTS, &events);
	TEST_ASSERT(r == -1 && errno == EINVAL,
		    "Undefined events flag: r = %d, errno = %d", r, errno);

	/* Only the ioctl cancels: in the synced events the flag is invalid. */
	if (kvm_check_cap(KVM_CAP_SYNC_REGS) & KVM_SYNC_X86_EVENTS) {
		vcpu_events_get(vcpu, &vcpu->run->s.regs.events);
		vcpu->run->s.regs.events.flags |= KVM_VCPUEVENT_CANCEL_HCALL;
		vcpu->run->kvm_dirty_regs = KVM_SYNC_X86_EVENTS;
		r = __vcpu_run(vcpu);
		TEST_ASSERT(r == -1 && errno == EINVAL,
			    "Cancel through sync_regs: r = %d, errno = %d",
			    r, errno);
		vcpu->run->kvm_dirty_regs = 0;
	} else {
		print_skip("KVM_CAP_SYNC_REGS lacks KVM_SYNC_X86_EVENTS, sync_regs cancel case");
	}

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT(vcpu->run->io.port == TEST_PORT &&
		    vcpu->run->io.direction == KVM_EXIT_IO_OUT,
		    "Expected OUT to port %#x, got %s port %#x", TEST_PORT,
		    vcpu->run->io.direction == KVM_EXIT_IO_OUT ? "OUT" : "IN",
		    vcpu->run->io.port);

	/*
	 * The OUT's completion is KVM's, not userspace's to revoke, and
	 * the refusal must not move the vCPU.
	 */
	vcpu_regs_get(vcpu, &regs);
	check_cancel_refused(vcpu);
	vcpu_regs_get(vcpu, &after);
	TEST_ASSERT_EQ(regs.rip, after.rip);
	TEST_ASSERT_EQ(regs.rax, after.rax);

	/*
	 * The pending completion must still retire the OUT: the next exit
	 * is the GUEST_DONE ucall, not the OUT re-executing.
	 */
	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT(vcpu->run->io.port != TEST_PORT,
		    "The OUT re-executed: its completion was lost");
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);

	kvm_vm_free(vm);
	return 0;
}
