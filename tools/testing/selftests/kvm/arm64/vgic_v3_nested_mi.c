// SPDX-License-Identifier: GPL-2.0-only
/* Check nested GICv3 list register and maintenance interrupt status. */
#include "kvm_util.h"
#include "gic.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"
#include "vgic.h"

#include <asm/sysreg.h>
#include <linux/bitfield.h>
#include <linux/bits.h>

#define MAX_LRS			16
#define HCR_IE_MASK		GENMASK_ULL(7, 1)
#define VMCR_GROUPS		(ICH_VMCR_EL2_VENG0 | ICH_VMCR_EL2_VENG1)

#define LOW_PINTID_BASE		MIN_SPI
#define HIGH_PINTID_BASE	(MIN_SPI + BIT(9))
#define NR_IRQS			576
#define NR_ENCODINGS		14

static u64 make_lr(unsigned int slot, u8 state, bool eoi)
{
	u64 lr = FIELD_PREP(ICH_LR_STATE, state) | (MIN_SPI + slot);

	return eoi ? (lr | ICH_LR_EOI) : lr;
}

static u64 make_hw_lr(unsigned int slot, u8 state, u32 pintid_base)
{
	u32 pintid = pintid_base + slot;

	return FIELD_PREP(ICH_LR_STATE, state) | ICH_LR_HW |
	       FIELD_PREP(ICH_LR_PHYS_ID_MASK, pintid) | (MIN_SPI + slot);
}

static void program_lrs(const u64 *lrs, unsigned int nr_lr)
{
#define WRITE_LR(n)							\
	do {								\
		if (nr_lr > (n))					\
			write_sysreg_s(lrs[n], SYS_ICH_LR##n##_EL2);	\
	} while (0)

	WRITE_LR(0);
	WRITE_LR(1);
	WRITE_LR(2);
	WRITE_LR(3);
	WRITE_LR(4);
	WRITE_LR(5);
	WRITE_LR(6);
	WRITE_LR(7);
	WRITE_LR(8);
	WRITE_LR(9);
	WRITE_LR(10);
	WRITE_LR(11);
	WRITE_LR(12);
	WRITE_LR(13);
	WRITE_LR(14);
	WRITE_LR(15);
#undef WRITE_LR
	isb();
}

static void check_state(const u64 *lrs, unsigned int nr_lr, u64 hcr, u64 vmcr)
{
	u64 eisr = 0, elrsr = 0, misr = 0;
	u64 actual_eisr, actual_elrsr, actual_misr;
	unsigned int valid = 0;
	bool pending = false;

	write_sysreg_s(vmcr, SYS_ICH_VMCR_EL2);
	write_sysreg_s(hcr, SYS_ICH_HCR_EL2);
	isb();

	for (unsigned int i = 0; i < nr_lr; i++) {
		u64 lr = lrs[i];

		if (lr & ICH_LR_STATE) {
			valid++;
			pending |= (lr & ICH_LR_STATE) == ICH_LR_PENDING_BIT;
			continue;
		}
		if (!(lr & ICH_LR_HW) && (lr & ICH_LR_EOI))
			eisr |= BIT_ULL(i);
		if ((lr & ICH_LR_HW) || !(lr & ICH_LR_EOI))
			elrsr |= BIT_ULL(i);
	}

	if (eisr)
		misr |= ICH_MISR_EL2_EOI;
	if ((hcr & ICH_HCR_EL2_UIE) && valid <= 1)
		misr |= ICH_MISR_EL2_U;
	if ((hcr & ICH_HCR_EL2_LRENPIE) &&
	    FIELD_GET(ICH_HCR_EL2_EOIcount_MASK, hcr))
		misr |= ICH_MISR_EL2_LRENP;
	if ((hcr & ICH_HCR_EL2_NPIE) && !pending)
		misr |= ICH_MISR_EL2_NP;
	if ((hcr & ICH_HCR_EL2_VGrp0EIE) && (vmcr & ICH_VMCR_EL2_VENG0))
		misr |= ICH_MISR_EL2_VGrp0E;
	if ((hcr & ICH_HCR_EL2_VGrp0DIE) && !(vmcr & ICH_VMCR_EL2_VENG0))
		misr |= ICH_MISR_EL2_VGrp0D;
	if ((hcr & ICH_HCR_EL2_VGrp1EIE) && (vmcr & ICH_VMCR_EL2_VENG1))
		misr |= ICH_MISR_EL2_VGrp1E;
	if ((hcr & ICH_HCR_EL2_VGrp1DIE) && !(vmcr & ICH_VMCR_EL2_VENG1))
		misr |= ICH_MISR_EL2_VGrp1D;

	actual_eisr = read_sysreg_s(SYS_ICH_EISR_EL2);
	actual_elrsr = read_sysreg_s(SYS_ICH_ELRSR_EL2);
	actual_misr = read_sysreg_s(SYS_ICH_MISR_EL2);

	GUEST_ASSERT_EQ(actual_eisr, eisr);
	GUEST_ASSERT_EQ(actual_elrsr, elrsr);
	GUEST_ASSERT_EQ(actual_misr, misr);
}

static void check_single_lr(u64 *lrs, unsigned int nr_lr,
			    unsigned int slot, u64 lr)
{
	lrs[slot] = lr;
	program_lrs(lrs, nr_lr);
	check_state(lrs, nr_lr, 0, 0);
	check_state(lrs, nr_lr, HCR_IE_MASK | ICH_HCR_EL2_En, VMCR_GROUPS);
}

static void test_matrix(const u64 *lrs, unsigned int nr_lr)
{
	program_lrs(lrs, nr_lr);
	for (unsigned int vmcr = 0; vmcr <= VMCR_GROUPS; vmcr++) {
		for (unsigned int count = 0; count < 2; count++) {
			for (unsigned int en = 0; en < 2; en++) {
				u64 base = FIELD_PREP(ICH_HCR_EL2_EOIcount_MASK, count) |
					   (en ? ICH_HCR_EL2_En : 0);

				for (unsigned int ie = 0; ie <= FIELD_MAX(HCR_IE_MASK); ie++)
					check_state(lrs, nr_lr,
						    base | FIELD_PREP(HCR_IE_MASK, ie),
						    vmcr);
			}
		}
	}
}

static void guest_code(void)
{
	static u64 encodings[MAX_LRS][NR_ENCODINGS];
	u64 lrs[MAX_LRS] = {};
	unsigned int nr_lr;

	GUEST_ASSERT_EQ(get_current_el(), 2);
	local_irq_disable();
	nr_lr = FIELD_GET(ICH_VTR_EL2_ListRegs_MASK, read_sysreg_s(SYS_ICH_VTR_EL2)) + 1;
	GUEST_ASSERT(nr_lr <= MAX_LRS);

	for (unsigned int i = 0; i < nr_lr; i++) {
		unsigned int n = 0;

		for (u8 state = 0b00; state <= 0b11; state++) {
			encodings[i][n++] = make_lr(i, state, false);
			encodings[i][n++] = make_lr(i, state, true);
		}

		/* HW=1, State=0b11 is architecturally invalid. */
		for (u8 state = 0b00; state <= 0b10; state++) {
			encodings[i][n++] = make_hw_lr(i, state, LOW_PINTID_BASE);
			encodings[i][n++] = make_hw_lr(i, state, HIGH_PINTID_BASE);
		}

		GUEST_ASSERT_EQ(n, NR_ENCODINGS);
		for (unsigned int j = 0; j < n; j++)
			check_single_lr(lrs, nr_lr, i, encodings[i][j]);
		lrs[i] = 0;
	}

	/* All LRs clear, then no empty LR with zero, one and two valid LRs. */
	test_matrix(lrs, nr_lr);
	for (unsigned int i = 0; i < nr_lr; i++)
		lrs[i] = make_lr(i, 0b00, true);
	test_matrix(lrs, nr_lr);
	for (u8 state = 0b01; state <= 0b11; state++) {
		lrs[0] = make_lr(0, state, false);
		test_matrix(lrs, nr_lr);
	}
	if (nr_lr >= 2) {
		lrs[0] = make_lr(0, 0b10, false);
		lrs[nr_lr - 1] = make_hw_lr(nr_lr - 1, 0b01, LOW_PINTID_BASE);
		test_matrix(lrs, nr_lr);
		check_single_lr(lrs, nr_lr, 0, make_lr(0, 0b11, false));
		check_single_lr(lrs, nr_lr, nr_lr - 1,
				make_hw_lr(nr_lr - 1, 0b00, HIGH_PINTID_BASE));
		lrs[0] = make_lr(0, 0b10, false);
	}

	/* With three or more LRs, split invalid entries between EISR and ELRSR. */
	lrs[nr_lr - 1] = 0;
	program_lrs(lrs, nr_lr);
	for (unsigned int count = 0; count <= FIELD_MAX(ICH_HCR_EL2_EOIcount_MASK); count++)
		check_state(lrs, nr_lr, ICH_HCR_EL2_UIE | ICH_HCR_EL2_LRENPIE |
			    FIELD_PREP(ICH_HCR_EL2_EOIcount_MASK, count), 0);

	/* Rotate the encodings across the LRs. */
	for (unsigned int base = 0; base < NR_ENCODINGS; base++) {
		u64 count = FIELD_PREP(ICH_HCR_EL2_EOIcount_MASK, base & 1);
		u64 vmcr = (base >> 1) & VMCR_GROUPS;

		for (unsigned int i = 0; i < nr_lr; i++)
			lrs[i] = encodings[i][(base + i) % NR_ENCODINGS];
		program_lrs(lrs, nr_lr);
		for (unsigned int ie = 0; ie <= FIELD_MAX(HCR_IE_MASK); ie++)
			check_state(lrs, nr_lr, count | FIELD_PREP(HCR_IE_MASK, ie), vmcr);
	}

	write_sysreg_s(0, SYS_ICH_HCR_EL2);
	isb();
	GUEST_DONE();
}

int main(void)
{
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	int gic_fd;
	u64 cmd;

	ksft_print_header();
	TEST_REQUIRE(test_supports_el2());
	test_disable_default_vgic();

	vm = vm_create(1);
	kvm_get_default_vcpu_target(vm, &init);
	init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	vcpu = aarch64_vcpu_add(vm, 0, &init, guest_code);
	gic_fd = vgic_v3_setup(vm, 1, NR_IRQS);
	TEST_ASSERT(gic_fd >= 0, "Failed to create VGICv3");
	vm_init_descriptor_tables(vm);
	vcpu_init_descriptor_tables(vcpu);
	ksft_set_plan(1);

	vcpu_run(vcpu);
	cmd = get_ucall(vcpu, &uc);
	if (cmd == UCALL_ABORT)
		REPORT_GUEST_ASSERT(uc);
	TEST_ASSERT_EQ(cmd, UCALL_DONE);
	close(gic_fd);
	kvm_vm_free(vm);
	ksft_test_result_pass("Nested GICv3 ELRSR, EISR and MISR\n");
	ksft_finished();
}
