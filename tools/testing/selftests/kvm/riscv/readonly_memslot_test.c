// SPDX-License-Identifier: GPL-2.0-only
#include "kvm_util.h"
#include "ucall_common.h"

#define TEST_GPA	0xc0000000UL
#define TEST_SLOT	10
#define CODE_OFFSET	8
#define INITIAL_VALUE	0x12345678U
#define STORE_VALUE	0x87654321U
#define CODE_RESULT	42

static void guest_code(gva_t gva)
{
	u32 *data = (u32 *)gva;
	int (*func)(void);

	func = (void *)(gva + CODE_OFFSET);

	GUEST_ASSERT_EQ(READ_ONCE(*data), INITIAL_VALUE);
	asm volatile("fence.i" ::: "memory");
	GUEST_ASSERT_EQ(func(), CODE_RESULT);

	/*
	 * The VS-stage mapping permits writes. KVM must exit to userspace
	 * for this store because the G-stage memslot is read-only.
	 */
	WRITE_ONCE(*data, STORE_VALUE);

	/* Userspace completes the MMIO without modifying the backing memory. */
	GUEST_ASSERT_EQ(READ_ONCE(*data), INITIAL_VALUE);
	GUEST_DONE();
}

int main(void)
{
	/* addi a0, zero, 42; jalr zero, 0(ra) */
	const u32 insns[] = { 0x02a00513, 0x00008067 };
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct kvm_run *run;
	struct ucall uc;
	gva_t gva;
	u32 *data, value;

	TEST_REQUIRE(kvm_has_cap(KVM_CAP_READONLY_MEM));

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, TEST_GPA,
				    TEST_SLOT, 1, KVM_MEM_READONLY);
	gva = vm_unused_gva_gap(vm, vm->page_size, KVM_UTIL_MIN_VADDR);
	virt_pg_map(vm, gva, TEST_GPA);
	vcpu_args_set(vcpu, 1, gva);

	/* Keep the host mapping writable to test the memslot protection. */
	data = addr_gpa2hva(vm, TEST_GPA);
	*data = INITIAL_VALUE;
	memcpy((u8 *)data + CODE_OFFSET, insns, sizeof(insns));

	run = vcpu->run;
	vcpu_run(vcpu);
	if (get_ucall(vcpu, &uc) == UCALL_ABORT)
		REPORT_GUEST_ASSERT(uc);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_MMIO);
	TEST_ASSERT_EQ(run->mmio.is_write, 1);
	TEST_ASSERT_EQ(run->mmio.phys_addr, TEST_GPA);
	TEST_ASSERT_EQ(run->mmio.len, sizeof(value));
	memcpy(&value, run->mmio.data, sizeof(value));
	TEST_ASSERT_EQ(value, STORE_VALUE);
	TEST_ASSERT_EQ(*data, INITIAL_VALUE);

	/* Complete the MMIO write and verify that the guest resumes. */
	vcpu_run(vcpu);
	switch (get_ucall(vcpu, &uc)) {
	case UCALL_DONE:
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("Unexpected guest exit: %u", run->exit_reason);
	}
	TEST_ASSERT_EQ(*data, INITIAL_VALUE);

	kvm_vm_free(vm);
	return 0;
}
