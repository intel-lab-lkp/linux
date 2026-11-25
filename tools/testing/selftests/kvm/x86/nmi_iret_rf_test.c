// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify that KVM doesn't clobber RFLAGS.RF loaded by the guest's IRET when
 * KVM single-steps the IRET of an NMI handler to open the NMI window.
 *
 * Without vNMI, SVM detects the end of NMI blocking by intercepting IRET and
 * then single-stepping it.  If that IRET returns to an instruction that has
 * an enabled instruction breakpoint with RF set in the popped RFLAGS (which is
 * what an OS does when it resumes after handling the breakpoint), the guest
 * must not see a second #DB on that instruction.
 */
#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "apic.h"

#define DR7_L0		BIT(0)
#define DR7_GE		BIT(9)
#define DR7_FIXED_1	BIT(10)

extern char bp_target[];

static int nmi_count;
static int db_count;

static u64 self_nmi_icr(void)
{
	return ((u64)x2apic_read_reg(APIC_ID) << 32) | APIC_DEST_PHYSICAL | APIC_DM_NMI;
}

static void send_self_nmi(void)
{
	x2apic_write_reg(APIC_ICR, self_nmi_icr());
}

static void guest_nmi_handler(struct ex_regs *regs)
{
	if (nmi_count++)
		return;

	GUEST_ASSERT_EQ(regs->rip, (u64)bp_target);

	/*
	 * NMIs are blocked, so this one stays pending until KVM sees the IRET
	 * below complete.  Return to bp_target with RF set, as if resuming
	 * after the instruction breakpoint was handled.
	 */
	send_self_nmi();
	regs->rflags |= X86_EFLAGS_RF;
}

static void guest_db_handler(struct ex_regs *regs)
{
	db_count++;
	regs->rflags |= X86_EFLAGS_RF;
}

static void guest_code(void)
{
	u64 icr;

	x2apic_enable();

	asm volatile("mov %0, %%dr0" : : "r"(bp_target));
	asm volatile("mov %0, %%dr7" : : "r"((u64)(DR7_FIXED_1 | DR7_GE | DR7_L0)));

	/*
	 * Send the NMI with a bare WRMSR so that it is delivered with RIP
	 * pointing at bp_target, i.e. before the breakpoint is checked.
	 */
	icr = self_nmi_icr();
	asm volatile("wrmsr\n\t"
		     "bp_target: nop"
		     : : "c"(APIC_BASE_MSR + (APIC_ICR >> 4)),
			 "a"((u32)icr), "d"((u32)(icr >> 32)) : "memory");

	asm volatile("mov %0, %%dr7" : : "r"((u64)DR7_FIXED_1));

	GUEST_ASSERT_EQ(READ_ONCE(nmi_count), 2);
	GUEST_ASSERT_EQ(READ_ONCE(db_count), 0);
	GUEST_DONE();
}

int main(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_install_exception_handler(vm, NMI_VECTOR, guest_nmi_handler);
	vm_install_exception_handler(vm, DB_VECTOR, guest_db_handler);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	case UCALL_DONE:
		break;
	default:
		TEST_FAIL("Unexpected ucall %lu", uc.cmd);
	}

	kvm_vm_free(vm);
	return 0;
}
