// SPDX-License-Identifier: GPL-2.0-only
/*
 * Queue two NMIs and an SMI while the vCPU is outside the guest, so that all
 * three are pending at the next VM-Enter.  The SMI has priority, and SMM entry
 * blocks NMIs until RSM, so at most one NMI may still be pending afterwards:
 * the guest must take exactly one NMI after the SMI handler's RSM.
 *
 * With vNMI, KVM used to keep one NMI in V_NMI_PENDING and one in software
 * across SMM entry, request an NMI window with NMIs blocked (a WARN in
 * svm_enable_nmi_window()), and deliver both NMIs after RSM.
 */
#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "smm.h"

#define SMRAM_GPA	0x1000000

static u8 smi_handler[] = {
	0x0f, 0xaa,	/* rsm */
};

static volatile u32 nr_nmis;

static void guest_nmi_handler(struct ex_regs *regs)
{
	nr_nmis++;
}

static void guest_code(void)
{
	GUEST_SYNC(0);
	/* The SMI and the NMIs are taken here, on re-entry. */
	asm volatile("nop; nop; nop");
	GUEST_ASSERT_EQ(nr_nmis, 1);
	GUEST_DONE();
}

int main(int argc, char *argv[])
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;

	TEST_REQUIRE(kvm_has_cap(KVM_CAP_X86_SMM));

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_install_exception_handler(vm, NMI_VECTOR, guest_nmi_handler);
	setup_smram(vm, vcpu, SMRAM_GPA, smi_handler, sizeof(smi_handler));

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);

	vcpu_ioctl(vcpu, KVM_NMI, NULL);
	vcpu_ioctl(vcpu, KVM_NMI, NULL);
	vcpu_ioctl(vcpu, KVM_SMI, NULL);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	switch (get_ucall(vcpu, &uc)) {
	case UCALL_DONE:
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
	default:
		TEST_FAIL("Unexpected ucall %lu", uc.cmd);
	}

	kvm_vm_free(vm);
	return 0;
}
