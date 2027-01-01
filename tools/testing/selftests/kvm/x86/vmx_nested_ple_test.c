// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test nested VMX Pause-Loop Exiting (PLE):
 * - PLE_GAP / PLE_WINDOW VMWRITE/VMREAD and hardware PLE VM-exits with
 *   CPU_BASED_PAUSE_EXITING cleared.
 * - Preservation across KVM_GET_NESTED_STATE / KVM_SET_NESTED_STATE both
 *   in L1 root mode and while L2 is active in non-root mode.
 * - Clean completion of an L2 PAUSE loop to VMCALL when L1 disables PLE.
 */
#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "vmx.h"

/*
 * Use a gap well above the latency of a single PAUSE (which is ~140 cycles
 * on some CPUs, e.g. Skylake) so that back-to-back PAUSEs are always
 * considered part of the same loop, and a tiny window so that PLE triggers
 * almost immediately whenever L1 enables it.
 */
#define TEST_PLE_GAP		4096u
#define TEST_PLE_WINDOW		16u
#define PAUSE_LOOP_ITERS	100000

static void l2_guest_code(void)
{
	int i;

	/* Stages 1-3: PLE enabled, L1 save/restore, then PLE disabled. */
	for (i = 0; i < PAUSE_LOOP_ITERS; i++)
		cpu_relax();
	vmcall();

	/* Stage 4: save/restore while L2 is active, then trigger PLE. */
	GUEST_SYNC(2);
	for (i = 0; i < PAUSE_LOOP_ITERS; i++)
		cpu_relax();
	vmcall();
}

static void l1_guest_code(struct vmx_pages *vmx_pages)
{
	u32 cpu_ctrl, sec_ctrl;

	prepare_for_vmx_operation(vmx_pages);
	load_vmcs(vmx_pages);
	prepare_vmcs(vmx_pages, l2_guest_code);

	/* Ensure unconditional PAUSE exiting is off so PLE must fire. */
	cpu_ctrl = vmread(CPU_BASED_VM_EXEC_CONTROL) & ~CPU_BASED_PAUSE_EXITING;
	cpu_ctrl |= CPU_BASED_ACTIVATE_SECONDARY_CONTROLS;
	sec_ctrl = vmread(SECONDARY_VM_EXEC_CONTROL) |
		   SECONDARY_EXEC_PAUSE_LOOP_EXITING;

	vmwrite(CPU_BASED_VM_EXEC_CONTROL, cpu_ctrl);
	vmwrite(SECONDARY_VM_EXEC_CONTROL, sec_ctrl);

	/* Verify full 32-bit round-trip (including bit 31) without sign extension. */
	vmwrite(PLE_GAP, 0x87654321u);
	vmwrite(PLE_WINDOW, 0x12345678u);
	GUEST_ASSERT_EQ(vmread(PLE_GAP), 0x87654321u);
	GUEST_ASSERT_EQ(vmread(PLE_WINDOW), 0x12345678u);

	vmwrite(PLE_GAP, TEST_PLE_GAP);
	vmwrite(PLE_WINDOW, TEST_PLE_WINDOW);

	GUEST_ASSERT_EQ(vmread(PLE_GAP), TEST_PLE_GAP);
	GUEST_ASSERT_EQ(vmread(PLE_WINDOW), TEST_PLE_WINDOW);

	/* Stage 1: L1 enables PLE -> L2 PAUSE loop traps to L1. */
	vmlaunch();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_PAUSE_INSTRUCTION);
	vmwrite(GUEST_RIP, vmread(GUEST_RIP) + vmread(VM_EXIT_INSTRUCTION_LEN));

	/* Stage 2: L1 root-mode save/restore, verify PLE fields & PLE exit. */
	GUEST_SYNC(1);
	GUEST_ASSERT_EQ(vmread(PLE_GAP), TEST_PLE_GAP);
	GUEST_ASSERT_EQ(vmread(PLE_WINDOW), TEST_PLE_WINDOW);

	vmresume();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_PAUSE_INSTRUCTION);
	vmwrite(GUEST_RIP, vmread(GUEST_RIP) + vmread(VM_EXIT_INSTRUCTION_LEN));

	/* Stage 3: L1 disables PLE -> L2 finishes loop and hits VMCALL. */
	vmwrite(SECONDARY_VM_EXEC_CONTROL,
		sec_ctrl & ~SECONDARY_EXEC_PAUSE_LOOP_EXITING);
	vmresume();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_VMCALL);
	vmwrite(GUEST_RIP, vmread(GUEST_RIP) + vmread(VM_EXIT_INSTRUCTION_LEN));

	/* Stage 4: Re-enable PLE; L2 triggers save/restore in non-root mode. */
	vmwrite(SECONDARY_VM_EXEC_CONTROL, sec_ctrl);
	vmresume();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_PAUSE_INSTRUCTION);
	GUEST_ASSERT_EQ(vmread(PLE_GAP), TEST_PLE_GAP);
	GUEST_ASSERT_EQ(vmread(PLE_WINDOW), TEST_PLE_WINDOW);
	GUEST_DONE();
}

int main(int argc, char *argv[])
{
	struct kvm_x86_state *state;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	gva_t vmx_pages_gva;
	struct ucall uc;
	int expected_stage = 1;

	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_VMX));
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_NESTED_STATE));
	TEST_REQUIRE(kvm_cpu_has_secondary_exec_control(SECONDARY_EXEC_PAUSE_LOOP_EXITING));

	vm = vm_create_with_one_vcpu(&vcpu, l1_guest_code);
	vcpu_alloc_vmx(vm, &vmx_pages_gva);
	vcpu_args_set(vcpu, 1, vmx_pages_gva);

	for (;;) {
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			/* NOT REACHED */
		case UCALL_SYNC:
			TEST_ASSERT_EQ(uc.args[1], expected_stage++);
			state = vcpu_save_state(vcpu);
			kvm_vm_release(vm);
			vcpu = vm_recreate_with_one_vcpu(vm);
			vcpu_load_state(vcpu, state);
			kvm_x86_state_cleanup(state);
			break;
		case UCALL_DONE:
			TEST_ASSERT_EQ(expected_stage, 3);
			goto done;
		default:
			TEST_FAIL("Unexpected ucall %lu", uc.cmd);
		}
	}

done:
	kvm_vm_free(vm);
	return 0;
}
