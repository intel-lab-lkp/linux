// SPDX-License-Identifier: GPL-2.0-only
/*
 * nv_pre_fault_memory_test - Test KVM_PRE_FAULT_MEMORY on arm64 before the
 * first KVM_RUN, across vCPU thread changes, and, with nested virtualisation,
 * from a live nested context.
 */
#include <pthread.h>
#include <sched.h>

#include "kvm_syscalls.h"
#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"

#include <asm/sysreg.h>
#include <linux/sizes.h>

#define TEST_MEM_SLOT		10
#define TEST_MEM_SIZE		SZ_2M
#define TEST_MEM_GPA		SZ_1G

static void guest_el1_touch_and_done(void)
{
	u64 offset;

	GUEST_ASSERT_EQ(get_current_el(), 1);

	for (offset = 0; offset < TEST_MEM_SIZE; offset += SZ_4K)
		READ_ONCE(*(u64 *)(TEST_MEM_GPA + offset));

	GUEST_DONE();
}

static void guest_el1_code(void)
{
	u64 offset;

	GUEST_ASSERT_EQ(get_current_el(), 1);

	/* Exit to userspace with the vEL1 (nested) context live. */
	GUEST_SYNC(1);

	/*
	 * Touch the prefaulted range. vstage-2 is disabled, so the shadow
	 * stage-2 is a 1:1 view of the canonical IPA space.
	 */
	for (offset = 0; offset < TEST_MEM_SIZE; offset += SZ_4K)
		READ_ONCE(*(u64 *)(TEST_MEM_GPA + offset));

	GUEST_DONE();
}

static void guest_code(void)
{
	u64 sp;

	GUEST_ASSERT_EQ(get_current_el(), 2);

	/*
	 * Mirror the EL2 translation regime into the real EL1 registers so
	 * that vEL1 runs on the test's stage-1 page tables. With E2H=1, the
	 * _EL1 accessors read the EL2 registers, and the _EL12 accessors
	 * write the real EL1 registers.
	 */
	write_sysreg_s(read_sysreg(sctlr_el1), SYS_SCTLR_EL12);
	write_sysreg_s(read_sysreg(tcr_el1), SYS_TCR_EL12);
	write_sysreg_s(read_sysreg(ttbr0_el1), SYS_TTBR0_EL12);
	write_sysreg_s(read_sysreg(mair_el1), SYS_MAIR_EL12);
	write_sysreg_s(read_sysreg(cpacr_el1), SYS_CPACR_EL12);

	/* Run vEL1 on the same stack. */
	asm volatile("mov %0, sp" : "=r"(sp));
	write_sysreg(sp, sp_el1);

	/*
	 * Drop TGE so that vEL1 is a nested context rather than host EL0.
	 * KVM backs it with a shadow stage-2 MMU even though vstage-2 is
	 * disabled (HCR_EL2.VM=0).
	 */
	write_sysreg(read_sysreg(hcr_el2) & ~HCR_EL2_TGE, hcr_el2);
	isb();

	write_sysreg(PSR_MODE_EL1h | PSR_F_BIT | PSR_I_BIT | PSR_A_BIT |
		     PSR_D_BIT, spsr_el2);
	write_sysreg((u64)guest_el1_code, elr_el2);
	asm volatile("eret");

	GUEST_ASSERT(false);
}

static void pre_fault(struct kvm_vcpu *vcpu, u64 gpa, u64 size)
{
	struct kvm_pre_fault_memory range = {
		.gpa = gpa,
		.size = size,
	};
	int ret;

	do {
		ret = __vcpu_ioctl(vcpu, KVM_PRE_FAULT_MEMORY, &range);
	} while ((!ret && range.size) ||
		 (ret < 0 && (errno == EINTR || errno == EAGAIN)));

	TEST_ASSERT(!ret, "KVM_PRE_FAULT_MEMORY failed, ret: %d errno: %d",
		    ret, errno);
	TEST_ASSERT_EQ(range.size, 0);
}

static void expect_ucall_sync(struct kvm_vcpu *vcpu, u64 expected)
{
	struct ucall uc;

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_SYNC:
		TEST_ASSERT_EQ(uc.args[1], expected);
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("Unhandled ucall: %ld", uc.cmd);
	}
}

static void expect_ucall_done(struct kvm_vcpu *vcpu)
{
	struct ucall uc;

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_DONE:
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("Unhandled ucall: %ld", uc.cmd);
	}
}

static struct kvm_vm *setup_test_vm(bool has_el2, bool has_sve,
				    void *guest_fn, struct kvm_vcpu **vcpu_out)
{
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 npages;

	vm = vm_create(1);

	kvm_get_default_vcpu_target(vm, &init);
	if (has_el2)
		init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	else
		init.features[0] &= ~BIT(KVM_ARM_VCPU_HAS_EL2);
	if (has_sve)
		init.features[0] |= BIT(KVM_ARM_VCPU_SVE);

	vcpu = aarch64_vcpu_add(vm, 0, &init, guest_fn);
	kvm_arch_vm_finalize_vcpus(vm);

	npages = TEST_MEM_SIZE / vm->page_size;
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, TEST_MEM_GPA,
				    TEST_MEM_SLOT, npages, 0);
	virt_map(vm, TEST_MEM_GPA, TEST_MEM_GPA, npages);

	*vcpu_out = vcpu;
	return vm;
}

static void test_nested_post_run_pre_fault(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	pr_info("Testing post-run pre-fault from nested vEL1 context\n");
	vm = setup_test_vm(true, false, guest_code, &vcpu);

	/* Run the guest until it has ERET'd from vEL2 to vEL1. */
	vcpu_run(vcpu);
	expect_ucall_sync(vcpu, 1);

	/*
	 * The vCPU's last-run context is vEL1, so its hw_mmu is a shadow
	 * stage-2 MMU. Pre-faulting must ignore that and populate the
	 * canonical stage-2.
	 */
	pre_fault(vcpu, TEST_MEM_GPA, TEST_MEM_SIZE);

	/* Resume at vEL1 and touch the prefaulted range. */
	vcpu_run(vcpu);
	expect_ucall_done(vcpu);

	kvm_vm_free(vm);
}

/*
 * Pre-fault before the first KVM_RUN with ID_AA64MMFR4_EL1.NV_frac == 0
 * (no vncr_tlb) and HCR_EL2.NV=1 at EL1h. Loading the vCPU state for the
 * pre-fault used to queue an L1 VNCR mapping request, and the first
 * KVM_RUN then dereferenced the NULL vncr_tlb.
 */
static void test_pre_first_run_no_nv2(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 val;

	pr_info("Testing pre-first-run pre-fault with NV_frac=0 and HCR_EL2.NV=1\n");
	vm = setup_test_vm(true, false, guest_el1_touch_and_done, &vcpu);

	/* Copy the EL2 S1 configuration into the EL1 sysregs for vEL1. */
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_SCTLR_EL1),
		     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_SCTLR_EL2)));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TCR_EL1),
		     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TCR_EL2)));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TTBR0_EL1),
		     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TTBR0_EL2)));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_MAIR_EL1),
		     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_MAIR_EL2)));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_CPACR_EL1), 3ULL << 20);
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_VBAR_EL1),
		     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_VBAR_EL2)));
	vcpu_set_reg(vcpu, ARM64_CORE_REG(sp_el1),
		     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_SP_EL2)));

	val = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_ID_AA64MMFR4_EL1));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_ID_AA64MMFR4_EL1),
		     val & ~ID_AA64MMFR4_EL1_NV_frac);

	val = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2),
		     (val & ~HCR_EL2_TGE) | HCR_EL2_NV | HCR_EL2_RW);
	vcpu_set_reg(vcpu, ARM64_CORE_REG(regs.pstate),
		     PSR_MODE_EL1h | PSR_F_BIT | PSR_I_BIT | PSR_A_BIT | PSR_D_BIT);

	pre_fault(vcpu, TEST_MEM_GPA, TEST_MEM_SIZE);

	vcpu_run(vcpu);
	expect_ucall_done(vcpu);

	val = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2));
	TEST_ASSERT(!(val & HCR_EL2_NV),
		    "Expected HCR_EL2.NV to be masked RES0, got 0x%lx", val);

	kvm_vm_free(vm);
}

/*
 * Stage a vEL1 context with asymmetric HCR_EL2.IMO/FMO before the first
 * KVM_RUN. If pre-faulting loads this context onto the CPU, the nested vGIC
 * code hits a WARN in the kernel log. The test itself still passes, so this
 * case needs a kernel log check.
 */
static void test_pre_first_run_nested_ctxt(void)
{
	u64 orig_hcr, orig_pstate;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	pr_info("Testing pre-first-run pre-fault with staged vEL1 context\n");
	vm = setup_test_vm(true, false, guest_code, &vcpu);

	orig_hcr = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2));
	orig_pstate = vcpu_get_reg(vcpu, ARM64_CORE_REG(regs.pstate));

	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2),
		     HCR_EL2_E2H | HCR_EL2_RW | HCR_EL2_VM | HCR_EL2_IMO);
	vcpu_set_reg(vcpu, ARM64_CORE_REG(regs.pstate),
		     PSR_MODE_EL1h | PSR_F_BIT | PSR_I_BIT | PSR_A_BIT | PSR_D_BIT);

	pre_fault(vcpu, TEST_MEM_GPA, TEST_MEM_SIZE);

	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2), orig_hcr);
	vcpu_set_reg(vcpu, ARM64_CORE_REG(regs.pstate), orig_pstate);

	vcpu_run(vcpu);
	expect_ucall_sync(vcpu, 1);
	vcpu_run(vcpu);
	expect_ucall_done(vcpu);

	kvm_vm_free(vm);
}

struct handoff_args {
	struct kvm_vcpu *vcpu;
	int cpu;
};

static void maybe_pin_self_to_cpu(int cpu)
{
	if (cpu >= 0)
		pin_self_to_cpu(cpu);
}

static void *first_run_worker(void *arg)
{
	struct handoff_args *h = arg;

	maybe_pin_self_to_cpu(h->cpu);
	pre_fault(h->vcpu, TEST_MEM_GPA + SZ_1M, TEST_MEM_SIZE - SZ_1M);

	vcpu_run(h->vcpu);
	expect_ucall_sync(h->vcpu, 1);
	return NULL;
}

/*
 * Pre-fault in the main thread, then pre-fault and run the vCPU for the
 * first time in a worker thread, then pre-fault and run it again in the
 * main thread. vcpu->pid changes on both KVM_RUN calls: from NULL to the
 * worker, then from the worker to the main thread. If at least two CPUs
 * are available, the two threads are pinned to different CPUs.
 */
static void test_thread_handoff(bool has_el2)
{
	struct handoff_args h = { .cpu = -1 };
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	cpu_set_t allowed;
	int cpu, cpu0 = -1;
	pthread_t thr;

	pr_info("Testing pre-fault across a thread handoff (%s vCPU)\n",
		has_el2 ? "EL2" : "EL1");

	CPU_ZERO(&allowed);
	kvm_pthread_getaffinity(pthread_self(), &allowed);
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (!CPU_ISSET(cpu, &allowed))
			continue;
		if (cpu0 < 0) {
			cpu0 = cpu;
		} else {
			h.cpu = cpu;
			break;
		}
	}
	if (h.cpu < 0)
		pr_info("Only one CPU available, not testing CPU migration\n");

	maybe_pin_self_to_cpu(cpu0);
	vm = setup_test_vm(has_el2, false,
			   has_el2 ? guest_code : guest_el1_code, &vcpu);
	pre_fault(vcpu, TEST_MEM_GPA, SZ_1M);

	h.vcpu = vcpu;
	kvm_pthread_create(&thr, NULL, first_run_worker, &h);
	kvm_pthread_join(thr, NULL);

	pre_fault(vcpu, TEST_MEM_GPA, TEST_MEM_SIZE);
	vcpu_run(vcpu);
	expect_ucall_done(vcpu);

	kvm_pthread_setaffinity(pthread_self(), &allowed);

	kvm_vm_free(vm);
}

static void test_pre_first_run_el1(void)
{
	int feature = KVM_ARM_VCPU_SVE;
	size_t page_size = getpagesize();
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	int ret;

	pr_info("Testing pre-fault, then immediate_exit on the first KVM_RUN\n");
	vm = setup_test_vm(false, false, guest_el1_touch_and_done, &vcpu);
	pre_fault(vcpu, TEST_MEM_GPA, page_size);

	vcpu->run->immediate_exit = 1;
	ret = __vcpu_run(vcpu);
	TEST_ASSERT(ret == -1 && errno == EINTR,
		    "Expected -EINTR on immediate_exit, got ret=%d errno=%d",
		    ret, errno);
	vcpu->run->immediate_exit = 0;

	pre_fault(vcpu, TEST_MEM_GPA, TEST_MEM_SIZE);
	vcpu_run(vcpu);
	expect_ucall_done(vcpu);
	kvm_vm_free(vm);

	if (!kvm_check_cap(KVM_CAP_ARM_SVE)) {
		pr_info("SVE not supported, skipping failed first KVM_RUN test\n");
		return;
	}

	pr_info("Testing pre-fault after a failed first KVM_RUN\n");
	vm = setup_test_vm(false, true, guest_el1_touch_and_done, &vcpu);
	pre_fault(vcpu, TEST_MEM_GPA, page_size);

	ret = __vcpu_run(vcpu);
	TEST_ASSERT(ret == -1 && errno == EPERM,
		    "Expected -EPERM before SVE finalisation, got ret=%d errno=%d",
		    ret, errno);

	pre_fault(vcpu, TEST_MEM_GPA + page_size, page_size);
	vcpu_ioctl(vcpu, KVM_ARM_VCPU_FINALIZE, &feature);
	vcpu_run(vcpu);
	expect_ucall_done(vcpu);
	kvm_vm_free(vm);
}

int main(void)
{
	TEST_REQUIRE(kvm_check_cap(KVM_CAP_PRE_FAULT_MEMORY));

	test_pre_first_run_el1();
	test_thread_handoff(false);

	if (!test_supports_el2()) {
		pr_info("EL2 not supported, skipping nested tests\n");
		return 0;
	}

	test_nested_post_run_pre_fault();
	test_pre_first_run_no_nv2();
	test_pre_first_run_nested_ctxt();
	test_thread_handoff(true);

	return 0;
}
