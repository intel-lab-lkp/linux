// SPDX-License-Identifier: GPL-2.0-only
/*
 * hello_el2 - Basic KVM selftest for VM running at EL2 with E2H=RES1
 *
 * Copyright 2025 Google LLC
 */
#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"
#include "arch_timer.h"
#include "gic.h"
#include "gic_v3.h"

#include <asm/sysreg.h>

static bool has_vgic;
static u32 l2_vtimer_irq;
static u32 l2_timer_irqs;
static u64 l2_irq_time;

static void l2_irq_handler(struct ex_regs *regs)
{
	u32 intid = gic_get_and_ack_irq();

	GUEST_ASSERT_EQ(intid, l2_vtimer_irq);
	WRITE_ONCE(l2_irq_time, timer_get_cntct(VIRTUAL));
	timer_set_ctl(VIRTUAL, CTL_IMASK);
	WRITE_ONCE(l2_timer_irqs, READ_ONCE(l2_timer_irqs) + 1);
	gic_set_eoi(intid);
}

static void guest_l2_code(void)
{
	u64 margin = msec_to_cycles(1000);
	u64 before, counter, after, deadline;

	GUEST_ASSERT_EQ(get_current_el(), 1);
	gic_init(GIC_V3, 1);
	gic_irq_enable(l2_vtimer_irq);
	local_irq_enable();

	before = timer_get_cntct(PHYSICAL);
	counter = timer_get_cntct(VIRTUAL);
	after = timer_get_cntct(PHYSICAL);
	GUEST_ASSERT(before <= UINT64_MAX - margin);
	GUEST_ASSERT(after <= UINT64_MAX - margin);
	GUEST_ASSERT(counter >= before + margin);
	GUEST_ASSERT(counter <= after + margin);
	GUEST_ASSERT(counter < UINT64_MAX - msec_to_cycles(3000));

	timer_set_cval(VIRTUAL, UINT64_MAX);
	timer_set_ctl(VIRTUAL, CTL_ENABLE);
	GUEST_ASSERT_EQ(timer_get_cval(VIRTUAL), UINT64_MAX);
	GUEST_ASSERT_EQ(timer_get_ctl(VIRTUAL) & CTL_ISTATUS, 0);
	deadline = timer_get_cntct(VIRTUAL) + msec_to_cycles(100);
	while (timer_get_cntct(VIRTUAL) < deadline)
		cpu_relax();
	GUEST_ASSERT_EQ(READ_ONCE(l2_timer_irqs), 0);
	GUEST_ASSERT_EQ(timer_get_ctl(VIRTUAL) & CTL_ISTATUS, 0);

	deadline = timer_get_cntct(VIRTUAL) + msec_to_cycles(50);
	timer_set_cval(VIRTUAL, deadline);
	while (!READ_ONCE(l2_timer_irqs) &&
	       timer_get_cntct(VIRTUAL) < deadline + msec_to_cycles(1000))
		cpu_relax();
	GUEST_ASSERT_EQ(READ_ONCE(l2_timer_irqs), 1);
	GUEST_ASSERT(READ_ONCE(l2_irq_time) >= deadline);

	GUEST_DONE();
}

static void enter_l2(void)
{
	u64 hcr = read_sysreg(hcr_el2);

	write_sysreg(-msec_to_cycles(1000), cntvoff_el2);
	write_sysreg(BIT(10) | BIT(11), cnthctl_el2);
	write_sysreg_s(ICC_SRE_EL2_ENABLE | ICC_SRE_EL2_SRE, SYS_ICC_SRE_EL2);
	write_sysreg(hcr & ~(HCR_EL2_TGE | HCR_EL2_IMO | HCR_EL2_FMO), hcr_el2);
	write_sysreg((u64)guest_l2_code, elr_el2);
	write_sysreg(PSR_MODE_EL1h | PSR_I_BIT | PSR_F_BIT, spsr_el2);
	isb();
	asm volatile("eret");
	__builtin_unreachable();
}

/*
 * The virtual timer of a guest hypervisor's guest is emulated by KVM while
 * the guest hypervisor runs, and the guest hypervisor changes the counter of
 * its guest through CNTVOFF_EL2, which NV2 turns into a memory access that
 * KVM does not see. Check what the guest hypervisor reads back: a deadline
 * far away stays unmet, and moving the counter past the deadline and back is
 * seen by the next read, without CVAL and CTL being touched.
 */
static void test_timer_offset(void)
{
	u64 offset = read_sysreg(cntvoff_el2);
	u64 margin = msec_to_cycles(60000);
	u64 now = timer_get_cntct(PHYSICAL);
	u64 cval = now + margin;

	GUEST_ASSERT(now < INT64_MAX - margin);

	/* An all-ones deadline is not met, and reads back */
	write_sysreg_s(CTL_IMASK, SYS_CNTV_CTL_EL02);
	write_sysreg(0, cntvoff_el2);
	write_sysreg_s(UINT64_MAX, SYS_CNTV_CVAL_EL02);
	write_sysreg_s(CTL_ENABLE | CTL_IMASK, SYS_CNTV_CTL_EL02);
	isb();
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CVAL_EL02), UINT64_MAX);
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CTL_EL02) & CTL_ISTATUS, 0);

	/* So is a deadline a minute ahead */
	write_sysreg_s(cval, SYS_CNTV_CVAL_EL02);
	isb();
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CVAL_EL02), cval);
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CTL_EL02) & CTL_ISTATUS, 0);

	/* Move the counter past the deadline, and back: CVAL and CTL are untouched */
	write_sysreg(-2 * margin, cntvoff_el2);
	isb();
	GUEST_ASSERT(read_sysreg_s(SYS_CNTV_CTL_EL02) & CTL_ISTATUS);
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CVAL_EL02), cval);
	write_sysreg(0, cntvoff_el2);
	isb();
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CTL_EL02) & CTL_ISTATUS, 0);
	GUEST_ASSERT_EQ(read_sysreg_s(SYS_CNTV_CVAL_EL02), cval);

	write_sysreg_s(0, SYS_CNTV_CTL_EL02);
	write_sysreg(offset, cntvoff_el2);
	isb();
}

static void guest_code(void)
{
	u64 mmfr0 = read_sysreg_s(SYS_ID_AA64MMFR0_EL1);
	u64 mmfr1 = read_sysreg_s(SYS_ID_AA64MMFR1_EL1);
	u64 mmfr4 = read_sysreg_s(SYS_ID_AA64MMFR4_EL1);
	u8 e2h0 = SYS_FIELD_GET(ID_AA64MMFR4_EL1, E2H0, mmfr4);

	GUEST_ASSERT_EQ(get_current_el(), 2);
	GUEST_ASSERT(read_sysreg(hcr_el2) & HCR_EL2_E2H);
	GUEST_ASSERT_EQ(SYS_FIELD_GET(ID_AA64MMFR1_EL1, VH, mmfr1),
			ID_AA64MMFR1_EL1_VH_IMP);

	/*
	 * Traps of the complete ID register space are IMPDEF without FEAT_FGT,
	 * which is really annoying to deal with in KVM describing E2H as RES1.
	 *
	 * If the implementation doesn't honor the trap then expect the register
	 * to return all zeros.
	 */
	if (e2h0 == ID_AA64MMFR4_EL1_E2H0_IMP)
		GUEST_ASSERT_EQ(SYS_FIELD_GET(ID_AA64MMFR0_EL1, FGT, mmfr0),
				ID_AA64MMFR0_EL1_FGT_NI);
	else
		GUEST_ASSERT_EQ(e2h0, ID_AA64MMFR4_EL1_E2H0_NI_NV1);

	/* Trapping the EL02 timer registers, so that reads are exact, needs ECV */
	if (SYS_FIELD_GET(ID_AA64MMFR0_EL1, ECV, mmfr0))
		test_timer_offset();

	if (has_vgic)
		enter_l2();

	GUEST_DONE();
}

int main(void)
{
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	u64 hcr, stack, tcr, tcr_mask;

	TEST_REQUIRE(kvm_check_cap(KVM_CAP_ARM_EL2));

	vm = vm_create(1);

	kvm_get_default_vcpu_target(vm, &init);
	init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	vcpu = aarch64_vcpu_add(vm, 0, &init, guest_code);

	has_vgic = vm->arch.has_gic;
	if (has_vgic) {
		vcpu_device_attr_get(vcpu, KVM_ARM_VCPU_TIMER_CTRL,
				     KVM_ARM_VCPU_TIMER_IRQ_VTIMER, &l2_vtimer_irq);
		vm_init_descriptor_tables(vm);
		vm_install_exception_handler(vm, VECTOR_IRQ_CURRENT, l2_irq_handler);
		vcpu_init_descriptor_tables(vcpu);
		stack = vm_alloc(vm, 4 * vm->page_size, KVM_UTIL_MIN_VADDR);
		vcpu_set_reg(vcpu, ARM64_CORE_REG(sp_el1), stack + 4 * vm->page_size);
		vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_VBAR_EL1),
			     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_VBAR_EL2)));
		vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TTBR0_EL1),
			     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TTBR0_EL2)));
		tcr_mask = GENMASK_ULL(5, 0) | TCR_IRGN0_MASK | TCR_ORGN0_MASK |
			   TCR_SH0_MASK | TCR_TG0_MASK | TCR_IPS_MASK | TCR_DS;
		tcr = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TCR_EL1)) & ~tcr_mask;
		tcr |= vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TCR_EL2)) & tcr_mask;
		vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_TCR_EL1), tcr);
		vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_MAIR_EL1),
			     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_MAIR_EL2)));
		vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_SCTLR_EL1),
			     vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_SCTLR_EL1)) |
			     SCTLR_ELx_M | SCTLR_ELx_C | SCTLR_ELx_I);
		vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_CPACR_EL1), 3 << 20);
	} else {
		printf("SKIP: L2 timer test requires a vGICv3\n");
	}
	sync_global_to_guest(vm, has_vgic);
	sync_global_to_guest(vm, l2_vtimer_irq);
	kvm_arch_vm_finalize_vcpus(vm);

	vcpu_run(vcpu);
	switch (get_ucall(vcpu, &uc)) {
	case UCALL_DONE:
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("Unhandled ucall: %ld\n", uc.cmd);
	}

	/*
	 * Verify RES0/RES1 enforcement from userspace rather than inside
	 * the guest. From the guest's perspective RESx bits may be
	 * stateful (reading back as written) even though their value is
	 * ignored, whereas KVM_SET_ONE_REG applies the effective masks
	 * directly.
	 */
	hcr = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2));
	vcpu_set_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2),
		     (hcr & ~HCR_EL2_E2H) | HCR_EL2_NV1);
	hcr = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_HCR_EL2));
	TEST_ASSERT(hcr & HCR_EL2_E2H, "HCR_EL2.E2H should be RES1");
	TEST_ASSERT(!(hcr & HCR_EL2_NV1), "HCR_EL2.NV1 should be RES0");

	kvm_vm_free(vm);
	return 0;
}
