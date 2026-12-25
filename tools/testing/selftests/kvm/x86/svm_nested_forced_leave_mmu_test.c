// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify that forcefully leaving nested SVM, i.e. via svm_leave_nested()
 * instead of a nested VM-Exit, leaves L1 with a usable MMU.
 *
 * L1 runs L2 without nested NPT, so while L2 is active root_mmu has L2's role
 * and root.  The vCPU is then forced out of L2 from userspace, and L1 resumes
 * at code that writes pages it has never touched, i.e. that take nested page
 * faults in L1's context.  If the forced leave doesn't reload the MMU, vmcb01
 * keeps pointing at the root L1 used before VMRUN while KVM fixes faults in
 * L2's root, and L1 never makes forward progress.  If every root was
 * invalidated while L2 ran, the root vmcb01 points at has been freed.
 */
#include <signal.h>
#include <unistd.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "svm_util.h"

#define NR_FRESH_PAGES	16
#define L1_STACK_SIZE	4096
#define EXTRA_SLOT	10
#define EXTRA_GPA	0xc0000000ul

enum leave_method {
	LEAVE_SET_NESTED_STATE,
	LEAVE_SET_NESTED_STATE_AFTER_ZAP,
	LEAVE_CLEAR_EFER_SVME,
	NR_LEAVE_METHODS,
};

static const char * const leave_method_names[] = {
	[LEAVE_SET_NESTED_STATE]		= "KVM_SET_NESTED_STATE",
	[LEAVE_SET_NESTED_STATE_AFTER_ZAP]	= "KVM_SET_NESTED_STATE after a memslot deletion",
	[LEAVE_CLEAR_EFER_SVME]			= "KVM_SET_MSRS clearing EFER.SVME",
};

/* Pages L1 doesn't touch until after the forced leave. */
static u8 fresh[NR_FRESH_PAGES * PAGE_SIZE] __aligned(PAGE_SIZE);
static u8 l1_stack[L1_STACK_SIZE] __aligned(16);

static void l2_guest_code(void)
{
	GUEST_SYNC(1);
	GUEST_SYNC(2);
	GUEST_FAIL("L2 resumed after the forced leave");
}

static void l1_guest_code(struct svm_test_data *svm)
{
	generic_svm_setup(svm, l2_guest_code);
	run_guest(svm->vmcb, svm->vmcb_gpa);
	GUEST_FAIL("Unexpected exit to L1");
}

/* Where L1 resumes after the forced leave. */
static void l1_after_leave(void)
{
	int i;

	for (i = 0; i < NR_FRESH_PAGES; i++)
		WRITE_ONCE(fresh[i * PAGE_SIZE], i + 1);
	GUEST_DONE();
}

static void sigalrm_handler(int sig)
{
}

static bool force_leave(struct kvm_vcpu *vcpu, enum leave_method method)
{
	struct kvm_nested_state state = {
		.flags = KVM_STATE_NESTED_GIF_SET,
		.format = KVM_STATE_NESTED_FORMAT_SVM,
		.size = sizeof(state),
	};

	if (method == LEAVE_CLEAR_EFER_SVME) {
		u64 efer = vcpu_get_msr(vcpu, MSR_EFER);

		/* Newer KVM refuses to clear EFER.SVME while L2 is active. */
		return _vcpu_set_msr(vcpu, MSR_EFER, efer & ~EFER_SVME) == 1;
	}

	vcpu_nested_state_set(vcpu, &state);
	return true;
}

static void test_forced_leave(enum leave_method method)
{
	struct sigaction sa = { .sa_handler = sigalrm_handler };
	bool zap = method == LEAVE_SET_NESTED_STATE_AFTER_ZAP;
	struct kvm_regs regs;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	gva_t svm_gva;
	struct ucall uc;
	int r;

	pr_info("Forced leave via %s\n", leave_method_names[method]);

	vm = vm_create_with_one_vcpu(&vcpu, l1_guest_code);
	if (zap)
		vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, EXTRA_GPA,
					    EXTRA_SLOT, 16, 0);
	vcpu_alloc_svm(vm, &svm_gva);
	vcpu_args_set(vcpu, 1, svm_gva);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);
	TEST_ASSERT_EQ(uc.args[1], 1);

	if (zap) {
		/*
		 * Invalidate every root while L2 is active, and let L2 run so
		 * that the vCPU drops its references to them, including to the
		 * root L1 used before VMRUN.
		 */
		vm_mem_region_delete(vm, EXTRA_SLOT);
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
		TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);
		TEST_ASSERT_EQ(uc.args[1], 2);
		/* Give RCU time to free the dropped roots. */
		usleep(100 * 1000);
	}

	if (!force_leave(vcpu, method)) {
		pr_info("    KVM refused the forced leave, skipping\n");
		kvm_vm_free(vm);
		return;
	}

	vcpu_regs_get(vcpu, &regs);
	regs.rip = (u64)l1_after_leave;
	regs.rsp = (u64)&l1_stack[L1_STACK_SIZE - 8];
	regs.rflags = X86_EFLAGS_FIXED;
	vcpu_regs_set(vcpu, &regs);

	sigaction(SIGALRM, &sa, NULL);
	alarm(5);
	r = __vcpu_run(vcpu);
	alarm(0);
	TEST_ASSERT(!r || errno != EINTR,
		    "L1 made no forward progress after a forced leave via %s",
		    leave_method_names[method]);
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
}

int main(int argc, char *argv[])
{
	enum leave_method method;

	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_SVM));
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_NESTED_STATE));

	for (method = 0; method < NR_LEAVE_METHODS; method++)
		test_forced_leave(method);

	return 0;
}
