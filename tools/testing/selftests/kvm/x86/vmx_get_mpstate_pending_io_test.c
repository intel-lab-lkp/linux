// SPDX-License-Identifier: GPL-2.0-only
/*
 * KVM_GET_MP_STATE must not change which context completes an instruction
 * that is waiting for userspace.
 *
 * L2 executes REP INSL from a port that exits to userspace.  While the vCPU
 * is out of KVM_RUN, another vCPU sends it an INIT, and userspace calls
 * KVM_GET_MP_STATE (as QEMU does whenever it syncs register state).  When
 * userspace then completes the I/O, the INSL must finish in L2 and L1 must
 * then see the INIT VM-Exit.  KVM used to process the INIT inside
 * KVM_GET_MP_STATE, i.e. synthesize the nested VM-Exit before the
 * completion, so that the completion ran in L1's context: L1 resumed at
 * L2's next instruction.
 */
#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "apic.h"
#include "vmx.h"

#define PIO_PORT	0x5001
#define PIO_DATA	0x22222222u
#define L2_HIJACKED	0x4c32		/* L2's next instruction, reported from L1 */

static u32 ins_buf;

static void l2_guest_code(void)
{
	u64 cnt = 1;
	void *dst = (void *)&ins_buf;

	asm volatile("cld; rep insl" : "+c"(cnt), "+D"(dst) : "d"(PIO_PORT) : "memory");
	GUEST_SYNC(L2_HIJACKED);
	GUEST_FAIL("L2 resumed after the INIT");
}

static void l1_guest_code(struct vmx_pages *vmx_pages)
{
	prepare_for_vmx_operation(vmx_pages);
	load_vmcs(vmx_pages);
	prepare_vmcs(vmx_pages, l2_guest_code);
	vmlaunch();
	GUEST_SYNC(vmread(VM_EXIT_REASON));
	GUEST_DONE();
}

static void init_sender(void)
{
	x2apic_enable();
	x2apic_write_reg(APIC_ICR, APIC_DM_INIT | APIC_INT_ASSERT);	/* to APIC ID 0 */
	GUEST_DONE();
}

int main(int argc, char *argv[])
{
	struct kvm_mp_state mp_state;
	struct kvm_vcpu *vcpus[2];
	gva_t vmx_pages_gva;
	struct kvm_vm *vm;
	struct ucall uc;

	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_VMX));

	vm = vm_create_with_vcpus(2, l1_guest_code, vcpus);
	vcpu_arch_set_entry_point(vcpus[1], init_sender);
	vcpu_alloc_vmx(vm, &vmx_pages_gva);
	vcpu_args_set(vcpus[0], 1, vmx_pages_gva);

	/* L2's INSL exits to userspace and waits for completion. */
	vcpu_run(vcpus[0]);
	TEST_ASSERT_KVM_EXIT_REASON(vcpus[0], KVM_EXIT_IO);
	TEST_ASSERT(vcpus[0]->run->io.port == PIO_PORT &&
		    vcpus[0]->run->io.direction == KVM_EXIT_IO_IN,
		    "expected L2's INSL from port 0x%x", PIO_PORT);

	/* Latch an INIT for vCPU0 while it is outside KVM_RUN. */
	vcpu_run(vcpus[1]);
	TEST_ASSERT_EQ(get_ucall(vcpus[1], &uc), UCALL_DONE);

	/* What a VMM does on every register sync. */
	vcpu_mp_state_get(vcpus[0], &mp_state);

	/* Complete the INSL. */
	*(u32 *)((u8 *)vcpus[0]->run + vcpus[0]->run->io.data_offset) = PIO_DATA;
	vcpu_run(vcpus[0]);
	TEST_ASSERT_KVM_EXIT_REASON(vcpus[0], KVM_EXIT_IO);
	switch (get_ucall(vcpus[0], &uc)) {
	case UCALL_SYNC:
		TEST_ASSERT(uc.args[1] != L2_HIJACKED,
			    "L2's next instruction ran in L1's context after KVM_GET_MP_STATE");
		TEST_ASSERT_EQ(uc.args[1], EXIT_REASON_INIT_SIGNAL);
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
	default:
		TEST_FAIL("Unexpected ucall %lu", uc.cmd);
	}
	TEST_ASSERT_EQ(*(u32 *)addr_gva2hva(vm, (gva_t)&ins_buf), PIO_DATA);

	kvm_vm_free(vm);
	return 0;
}
