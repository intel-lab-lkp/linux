// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026, Google LLC.
 *
 * Verify that a failed kvm_gfn_to_hva_cache_init() leaves the previously
 * initialized cache intact.
 */
#include <errno.h>
#include <linux/kvm.h>

#include "apic.h"
#include "kvm_test_harness.h"
#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "vmx.h"

#define VAPIC_TPR_INITIAL	0x50
#define VAPIC_TPR_UPDATED	0x60
#define VAPIC_TPR_FROM_GUEST	0x80

static void vapic_guest_code(u32 *vapic_gva)
{
	cli();
	xapic_enable();
	GUEST_SYNC(1);

	/* Verify initial sync_to_vapic() populated the guest VAPIC word. */
	GUEST_ASSERT_EQ(READ_ONCE(*vapic_gva), VAPIC_TPR_INITIAL);
	GUEST_SYNC(2);

	/*
	 * After a failed KVM_SET_VAPIC_ADDR, the old vapic_cache must still
	 * work in both directions (sync_to_vapic and sync_from_vapic).
	 */
	GUEST_ASSERT_EQ(READ_ONCE(*vapic_gva), VAPIC_TPR_UPDATED);
	WRITE_ONCE(*vapic_gva, VAPIC_TPR_FROM_GUEST);
	GUEST_DONE();
}

static void vcpu_set_lapic_tpr(struct kvm_vcpu *vcpu, u32 tpr)
{
	struct kvm_lapic_state lapic;

	vcpu_ioctl(vcpu, KVM_GET_LAPIC, &lapic);
	*((u32 *)&lapic.regs[APIC_TASKPRI]) = tpr;
	vcpu_ioctl(vcpu, KVM_SET_LAPIC, &lapic);
}

static u32 vcpu_get_lapic_tpr(struct kvm_vcpu *vcpu)
{
	struct kvm_lapic_state lapic;

	vcpu_ioctl(vcpu, KVM_GET_LAPIC, &lapic);
	return *((u32 *)&lapic.regs[APIC_TASKPRI]);
}

static void run_until_sync(struct kvm_vcpu *vcpu, uint64_t expected_stage)
{
	struct ucall uc;

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
	case UCALL_SYNC:
		TEST_ASSERT_EQ(uc.args[1], expected_stage);
		return;
	default:
		TEST_FAIL("Unexpected ucall %lu (expected UCALL_SYNC %lu)",
			  uc.cmd, expected_stage);
	}
}

static void run_until_done(struct kvm_vcpu *vcpu)
{
	struct ucall uc;

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
	case UCALL_DONE:
		return;
	default:
		TEST_FAIL("Unexpected ucall %lu (expected UCALL_DONE)", uc.cmd);
	}
}

static void l2_vmx_guest_code(void)
{
	vmcall();
	vmcall();
}

static void l1_vmx_guest_code(struct vmx_pages *vmx_pages, gpa_t unbacked_gpa)
{
	prepare_for_vmx_operation(vmx_pages);
	load_vmcs(vmx_pages);
	prepare_vmcs(vmx_pages, l2_vmx_guest_code);

	/*
	 * load_vmcs() marks shadow_vmcs as a shadow VMCS (bit 31), which is
	 * only accepted when SECONDARY_EXEC_SHADOW_VMCS is enabled. Clear
	 * bit 31 so shadow_vmcs_gpa is a valid VMCS link pointer on any VMX
	 * host regardless of shadow VMCS support.
	 */
	*(u32 *)vmx_pages->shadow_vmcs = vmcs_revision();
	vmwrite(VMCS_LINK_POINTER, vmx_pages->shadow_vmcs_gpa);

	/* Populate shadow_vmcs12_cache with the valid VMCS link pointer. */
	vmlaunch();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_VMCALL);
	vmwrite(GUEST_RIP, vmread(GUEST_RIP) + vmread(VM_EXIT_INSTRUCTION_LEN));

	/*
	 * Try to resume L2 with an unbacked VMCS link pointer. This fails
	 * kvm_gfn_to_hva_cache_init() in nested_vmx_check_vmcs_link_ptr().
	 */
	vmwrite(VMCS_LINK_POINTER, unbacked_gpa);
	vmresume();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON),
			EXIT_REASON_FAILED_VMENTRY | EXIT_REASON_INVALID_STATE);
	GUEST_ASSERT_EQ(vmread(EXIT_QUALIFICATION), ENTRY_FAIL_VMCS_LINK_PTR);

	/*
	 * Restore the original valid VMCS link pointer. Because ghc->gpa
	 * still equals shadow_vmcs_gpa, nested_vmx_check_vmcs_link_ptr() will
	 * skip re-init and fail if the failed init corrupted the cache.
	 */
	vmwrite(VMCS_LINK_POINTER, vmx_pages->shadow_vmcs_gpa);
	vmresume();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_VMCALL);

	GUEST_DONE();
}

KVM_ONE_VCPU_TEST_SUITE(gfn_to_hva_cache);

TEST_F(gfn_to_hva_cache, vapic)
{
	struct kvm_vcpu *vcpu = self->vcpu;
	struct kvm_vm *vm = vcpu->vm;
	struct kvm_vapic_addr va = {};
	gva_t vapic_gva;
	gpa_t unbacked_gpa;
	u32 *vapic_hva;
	int ret;

	if (!kvm_has_cap(KVM_CAP_VAPIC))
		SKIP(return, "KVM_CAP_VAPIC not supported");

	vcpu_arch_set_entry_point(vcpu, vapic_guest_code);
	virt_pg_map(vm, APIC_DEFAULT_GPA, APIC_DEFAULT_GPA);

	vapic_gva = vm_alloc_page(vm);
	vapic_hva = addr_gva2hva(vm, vapic_gva);
	*vapic_hva = 0;

	unbacked_gpa = (vm->max_gfn - 1) << vm->page_shift;
	vcpu_args_set(vcpu, 1, vapic_gva);

	/* Let the guest enable xAPIC so kvm_lapic_enabled() is true. */
	run_until_sync(vcpu, 1);

	va.vapic_addr = addr_gva2gpa(vm, vapic_gva);
	vcpu_ioctl(vcpu, KVM_SET_VAPIC_ADDR, &va);
	vcpu_set_lapic_tpr(vcpu, VAPIC_TPR_INITIAL);

	/* Baseline: verify VAPIC sync works before the failed re-init. */
	run_until_sync(vcpu, 2);

	/* Attempt to re-init vapic_cache with an unbacked GPA; must fail. */
	va.vapic_addr = unbacked_gpa;
	ret = __vcpu_ioctl(vcpu, KVM_SET_VAPIC_ADDR, &va);
	TEST_ASSERT(ret == -1 && errno == EINVAL,
		    "KVM_SET_VAPIC_ADDR with unbacked GPA returned %d (errno %d)",
		    ret, errno);

	/*
	 * Clear the guest word, change TPR, and re-enter the guest. If the
	 * failed re-init corrupted vapic_cache, sync_to_vapic() will fail and
	 * the guest will still observe 0 instead of VAPIC_TPR_UPDATED.
	 */
	*vapic_hva = 0;
	vcpu_set_lapic_tpr(vcpu, VAPIC_TPR_UPDATED);
	run_until_done(vcpu);

	TEST_ASSERT_EQ(vcpu_get_lapic_tpr(vcpu), VAPIC_TPR_FROM_GUEST);
}

TEST_F(gfn_to_hva_cache, vmx_link_ptr)
{
	struct kvm_vcpu *vcpu = self->vcpu;
	struct kvm_vm *vm = vcpu->vm;
	gva_t vmx_pages_gva;
	gpa_t unbacked_gpa;

	if (!kvm_cpu_has(X86_FEATURE_VMX))
		SKIP(return, "VMX not supported");

	vcpu_arch_set_entry_point(vcpu, l1_vmx_guest_code);
	vcpu_alloc_vmx(vm, &vmx_pages_gva);
	unbacked_gpa = (vm->max_gfn - 1) << vm->page_shift;
	vcpu_args_set(vcpu, 2, vmx_pages_gva, unbacked_gpa);

	run_until_done(vcpu);
}

int main(int argc, char *argv[])
{
	return test_harness_run(argc, argv);
}
