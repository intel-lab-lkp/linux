// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify that a nested VM-Exit that occurs while L2 is vectoring a software
 * exception (INT3) or a software interrupt (INTn) reports the length of the
 * instruction in the VM-Exit instruction length field, and doesn't modify the
 * VM-Entry instruction length field, a VM-Entry control that only L1 writes.
 */
#include "kvm_util.h"
#include "processor.h"
#include "vmx.h"
#include "kselftest.h"

#define INTR_INFO_VALID_MASK		BIT(31)
#define INTR_TYPE_SOFT_INTR		(4 << 8)
#define INTR_TYPE_SOFT_EXCEPTION	(6 << 8)

#define SOFT_INT_VECTOR			0x40

/*
 * Arbitrary, but a legal instruction length that differs from the lengths of
 * INT3 and INTn, i.e. a value no VM-Exit in this test can legitimately produce.
 */
#define ENTRY_INSN_LEN			7

static void l2_guest_code(void)
{
	asm volatile("int3");
	asm volatile("int $" __stringify(SOFT_INT_VECTOR));
	vmcall();
}

static void l1_assert_vectoring_exit(const char *insn, u32 vectoring_info,
				     u32 insn_len)
{
	u64 entry_insn_len;

	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_EXCEPTION_NMI);
	GUEST_ASSERT_EQ(vmread(VM_EXIT_INTR_INFO) & 0xff, GP_VECTOR);
	GUEST_ASSERT_EQ(vmread(IDT_VECTORING_INFO_FIELD),
			INTR_INFO_VALID_MASK | vectoring_info);
	GUEST_ASSERT_EQ(vmread(VM_EXIT_INSTRUCTION_LEN), insn_len);

	entry_insn_len = vmread(VM_ENTRY_INSTRUCTION_LEN);
	__GUEST_ASSERT(entry_insn_len == ENTRY_INSN_LEN,
		       "VM-Exit while vectoring %s changed the VM-Entry instruction length from %u to %lu",
		       insn, ENTRY_INSN_LEN, entry_insn_len);

	/* RIP points at the INT3/INTn, skip it. */
	vmwrite(GUEST_RIP, vmread(GUEST_RIP) + insn_len);
}

static void l1_guest_code(struct vmx_pages *vmx_pages)
{
	prepare_for_vmx_operation(vmx_pages);
	load_vmcs(vmx_pages);
	prepare_vmcs(vmx_pages, l2_guest_code);

	/*
	 * Put every IDT entry beyond the limit so that vectoring any event in
	 * L2 generates #GP, and intercept #GP so that the VM-Exit occurs while
	 * the original event is being vectored.
	 */
	vmwrite(GUEST_IDTR_LIMIT, 0);
	vmwrite(EXCEPTION_BITMAP, BIT(GP_VECTOR));
	vmwrite(VM_ENTRY_INSTRUCTION_LEN, ENTRY_INSN_LEN);

	vmlaunch();
	l1_assert_vectoring_exit("INT3", INTR_TYPE_SOFT_EXCEPTION | BP_VECTOR, 1);

	vmresume();
	l1_assert_vectoring_exit("INTn", INTR_TYPE_SOFT_INTR | SOFT_INT_VECTOR, 2);

	vmresume();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_VMCALL);
	GUEST_DONE();
}

int main(int argc, char *argv[])
{
	gva_t vmx_pages_gva;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;

	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_VMX));

	vm = vm_create_with_one_vcpu(&vcpu, l1_guest_code);
	vcpu_alloc_vmx(vm, &vmx_pages_gva);
	vcpu_args_set(vcpu, 1, vmx_pages_gva);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
	case UCALL_DONE:
		break;
	default:
		TEST_FAIL("Unexpected ucall %lu", uc.cmd);
	}

	kvm_vm_free(vm);
	return 0;
}
