// SPDX-License-Identifier: GPL-2.0-only
/*
 * svm_vmcall_test
 *
 * Copyright (C) 2020, Red Hat, Inc.
 *
 * Nested SVM testing: VMCALL
 */

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "svm_util.h"

static void l2_guest_code(struct svm_test_data *svm)
{
	__asm__ __volatile__("vmcall");
}

static void l1_guest_code(struct svm_test_data *svm, bool disable_quirk)
{
	struct vmcb *vmcb = svm->vmcb;

	/* Prepare for L2 execution. */
	generic_svm_setup(svm, l2_guest_code);

	if (disable_quirk)
		vmcb->control.intercept_exceptions |= 1U << UD_VECTOR;

	run_guest(vmcb, svm->vmcb_gpa);

	if (disable_quirk)
		GUEST_ASSERT_EQ(vmcb->control.exit_code,
				SVM_EXIT_EXCP_BASE + UD_VECTOR);
	else
		GUEST_ASSERT_EQ(vmcb->control.exit_code, SVM_EXIT_VMMCALL);

	GUEST_DONE();
}

static void test_vmcall(bool disable_quirk)
{
	struct kvm_vcpu *vcpu;
	gva_t svm_gva;
	struct kvm_vm *vm;

	pr_info("Testing nested VMCALL with hypercall fixup %s\n",
		disable_quirk ? "disabled" : "enabled");

	vm = vm_create_with_one_vcpu(&vcpu, l1_guest_code);

	if (disable_quirk)
		vm_enable_cap(vm, KVM_CAP_DISABLE_QUIRKS2,
			      KVM_X86_QUIRK_FIX_HYPERCALL_INSN);

	vcpu_alloc_svm(vm, &svm_gva);
	vcpu_args_set(vcpu, 2, svm_gva, (u64)disable_quirk);

	for (;;) {
		struct ucall uc;

		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			/* NOT REACHED */
		case UCALL_SYNC:
			break;
		case UCALL_DONE:
			goto done;
		default:
			TEST_FAIL("Unknown ucall 0x%lx.", uc.cmd);
		}
	}
done:
	kvm_vm_free(vm);
}

int main(int argc, char *argv[])
{
	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_SVM));

	test_vmcall(false);

	/*
	 * When running nested, L0 may patch VMCALL into VMMCALL
	 * regardless of the quirk setting in the KVM under test.
	 */
	if (this_cpu_has(X86_FEATURE_HYPERVISOR)) {
		pr_info("Skipping disabled quirk test when running nested\n");
		return 0;
	}

	if (kvm_check_cap(KVM_CAP_DISABLE_QUIRKS2) &
	    KVM_X86_QUIRK_FIX_HYPERCALL_INSN)
		test_vmcall(true);
	else
		pr_info("Skipping hypercall fixup disablement test\n");

	return 0;
}
