// SPDX-License-Identifier: GPL-2.0-only
#include <stdint.h>
#include <stdbool.h>

#include "sev.h"

/*
 * sparsebit_next_clear() can return 0 if [x, 2**64-1] are all set, and the
 * -1 would then cause an underflow back to 2**64 - 1. This is expected and
 * correct.
 *
 * If the last range in the sparsebit is [x, y] and we try to iterate,
 * sparsebit_next_set() will return 0, and sparsebit_next_clear() will try
 * and find the first range, but that's correct because the condition
 * expression would cause us to quit the loop.
 */
static void encrypt_region(struct kvm_vm *vm, struct userspace_mem_region *region,
			   u8 page_type, bool private)
{
	const struct sparsebit *protected_phy_pages = region->protected_phy_pages;
	const gpa_t gpa_base = region->region.guest_phys_addr;
	const sparsebit_idx_t lowest_page_in_region = gpa_base >> vm->page_shift;
	sparsebit_idx_t i, j;

	if (!sparsebit_any_set(protected_phy_pages))
		return;

	if (!is_sev_snp_vm(vm))
		sev_register_encrypted_memory(vm, region);

	sparsebit_for_each_set_range(protected_phy_pages, i, j) {
		const u64 size = (j - i + 1) * vm->page_size;
		const u64 offset = (i - lowest_page_in_region) * vm->page_size;

		if (private)
			vm_mem_set_private(vm, gpa_base + offset, size);

		if (is_sev_snp_vm(vm))
			snp_launch_update_data(vm, gpa_base + offset,
					       (u64)addr_gpa2hva(vm, gpa_base + offset),
					       size, page_type);
		else
			sev_launch_update_data(vm, gpa_base + offset, size);

	}
}

void sev_vm_init(struct kvm_vm *vm)
{
	if (vm->type == KVM_X86_DEFAULT_VM) {
		TEST_ASSERT_EQ(vm->arch.sev_fd, -1);
		vm->arch.sev_fd = open_sev_dev_path_or_exit();
		vm_sev_ioctl(vm, KVM_SEV_INIT, NULL);
	} else {
		struct kvm_sev_init init = { 0 };
		TEST_ASSERT_EQ(vm->type, KVM_X86_SEV_VM);
		vm_sev_ioctl(vm, KVM_SEV_INIT2, &init);
	}
}

void sev_es_vm_init(struct kvm_vm *vm)
{
	if (vm->type == KVM_X86_DEFAULT_VM) {
		TEST_ASSERT_EQ(vm->arch.sev_fd, -1);
		vm->arch.sev_fd = open_sev_dev_path_or_exit();
		vm_sev_ioctl(vm, KVM_SEV_ES_INIT, NULL);
	} else {
		struct kvm_sev_init init = { 0 };
		TEST_ASSERT_EQ(vm->type, KVM_X86_SEV_ES_VM);
		vm_sev_ioctl(vm, KVM_SEV_INIT2, &init);
	}
}

static void copy_segment(struct vmcb_seg *dst, const struct kvm_segment *src)
{
	dst->selector = src->selector;
	dst->base = src->base;
	dst->limit = src->limit;
	dst->attrib = src->type |
		(src->s << SVM_SELECTOR_S_SHIFT) |
		(src->dpl << SVM_SELECTOR_DPL_SHIFT) |
		((src->present && !src->unusable) << SVM_SELECTOR_P_SHIFT) |
		(src->avl << SVM_SELECTOR_AVL_SHIFT) |
		(src->l << SVM_SELECTOR_L_SHIFT) |
		(src->db << SVM_SELECTOR_DB_SHIFT) |
		(src->g << SVM_SELECTOR_G_SHIFT);
}

static void copy_dtable(struct vmcb_seg *dst, const struct kvm_dtable *src)
{
	dst->base = src->base;
	dst->limit = src->limit;
}

void snp_prepare_vmsa(struct kvm_vcpu *vcpu, struct snp_test_vmsa *vmsa,
		      void *entry)
{
	struct kvm_sregs sregs;
	struct kvm_regs regs;

	memset(vmsa, 0, PAGE_SIZE);
	vcpu_sregs_get(vcpu, &sregs);
	vcpu_regs_get(vcpu, &regs);

	copy_segment(&vmsa->es, &sregs.es);
	copy_segment(&vmsa->cs, &sregs.cs);
	copy_segment(&vmsa->ss, &sregs.ss);
	copy_segment(&vmsa->ds, &sregs.ds);
	copy_segment(&vmsa->fs, &sregs.fs);
	copy_segment(&vmsa->gs, &sregs.gs);
	copy_dtable(&vmsa->gdtr, &sregs.gdt);
	copy_segment(&vmsa->ldtr, &sregs.ldt);
	copy_dtable(&vmsa->idtr, &sregs.idt);
	copy_segment(&vmsa->tr, &sregs.tr);

	vmsa->cpl = sregs.cs.dpl;
	/*
	 * KVM_GET_SREGS exposes the guest-visible EFER and therefore omits
	 * SVME, which KVM normally adds to the hardware VMSA itself.
	 */
	vmsa->efer = sregs.efer | EFER_SVME;
	vmsa->cr4 = sregs.cr4;
	vmsa->cr3 = sregs.cr3;
	vmsa->cr0 = sregs.cr0;
	vmsa->dr7 = 0x400;
	vmsa->dr6 = 0xffff0ff0;
	vmsa->rflags = regs.rflags;
	vmsa->rip = (u64)entry;
	vmsa->rsp = regs.rsp;
	vmsa->rax = regs.rax;
	vmsa->rcx = regs.rcx;
	vmsa->rdx = regs.rdx;
	vmsa->rbx = regs.rbx;
	vmsa->rbp = regs.rbp;
	vmsa->rsi = regs.rsi;
	vmsa->rdi = regs.rdi;
	vmsa->r8 = regs.r8;
	vmsa->r9 = regs.r9;
	vmsa->r10 = regs.r10;
	vmsa->r11 = regs.r11;
	vmsa->r12 = regs.r12;
	vmsa->r13 = regs.r13;
	vmsa->r14 = regs.r14;
	vmsa->r15 = regs.r15;
	vmsa->g_pat = 0x0007040600070406ULL;
	vmsa->sev_features = SNP_ACTIVE_SEV_FEATURE;
	/* The selftest compiler and string helpers can use SSE instructions. */
	vmsa->xcr0 = XFEATURE_MASK_FP | XFEATURE_MASK_SSE;
	vmsa->mxcsr = 0x1f80;
	vmsa->x87_fcw = 0x37f;
}

void snp_vm_init(struct kvm_vm *vm)
{
	struct kvm_sev_init init = { 0 };

	TEST_ASSERT_EQ(vm->type, KVM_X86_SNP_VM);
	vm_sev_ioctl(vm, KVM_SEV_INIT2, &init);
}

void sev_vm_launch(struct kvm_vm *vm, u32 policy)
{
	struct kvm_sev_launch_start launch_start = {
		.policy = policy,
	};
	struct userspace_mem_region *region;
	struct kvm_sev_guest_status status;
	int ctr;

	vm_sev_ioctl(vm, KVM_SEV_LAUNCH_START, &launch_start);
	vm_sev_ioctl(vm, KVM_SEV_GUEST_STATUS, &status);

	TEST_ASSERT_EQ(status.policy, policy);
	TEST_ASSERT_EQ(status.state, SEV_GUEST_STATE_LAUNCH_UPDATE);

	hash_for_each(vm->regions.slot_hash, ctr, region, slot_node)
		encrypt_region(vm, region, KVM_SEV_PAGE_TYPE_INVALID, false);

	if (policy & SEV_POLICY_ES)
		vm_sev_ioctl(vm, KVM_SEV_LAUNCH_UPDATE_VMSA, NULL);

	vm->arch.is_pt_protected = true;
}

void sev_vm_launch_measure(struct kvm_vm *vm, u8 *measurement)
{
	struct kvm_sev_launch_measure launch_measure;
	struct kvm_sev_guest_status guest_status;

	launch_measure.len = 256;
	launch_measure.uaddr = (__u64)measurement;
	vm_sev_ioctl(vm, KVM_SEV_LAUNCH_MEASURE, &launch_measure);

	vm_sev_ioctl(vm, KVM_SEV_GUEST_STATUS, &guest_status);
	TEST_ASSERT_EQ(guest_status.state, SEV_GUEST_STATE_LAUNCH_SECRET);
}

void sev_vm_launch_finish(struct kvm_vm *vm)
{
	struct kvm_sev_guest_status status;

	vm_sev_ioctl(vm, KVM_SEV_GUEST_STATUS, &status);
	TEST_ASSERT(status.state == SEV_GUEST_STATE_LAUNCH_UPDATE ||
		    status.state == SEV_GUEST_STATE_LAUNCH_SECRET,
		    "Unexpected guest state: %d", status.state);

	vm_sev_ioctl(vm, KVM_SEV_LAUNCH_FINISH, NULL);

	vm_sev_ioctl(vm, KVM_SEV_GUEST_STATUS, &status);
	TEST_ASSERT_EQ(status.state, SEV_GUEST_STATE_RUNNING);
}

void snp_vm_launch_start(struct kvm_vm *vm, u64 policy)
{
	struct kvm_sev_snp_launch_start launch_start = {
		.policy = policy,
	};

	vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_START, &launch_start);
}

void snp_vm_launch_update(struct kvm_vm *vm)
{
	struct userspace_mem_region *region;
	int ctr;

	hash_for_each(vm->regions.slot_hash, ctr, region, slot_node)
		encrypt_region(vm, region, KVM_SEV_SNP_PAGE_TYPE_NORMAL, true);

	vm->arch.is_pt_protected = true;
}

void snp_vm_launch_finish(struct kvm_vm *vm)
{
	struct kvm_sev_snp_launch_finish launch_finish = { 0 };

	vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_FINISH, &launch_finish);
}

struct kvm_vm *vm_sev_create_with_one_vcpu(u32 type, void *guest_code,
					   struct kvm_vcpu **cpu)
{
	struct vm_shape shape = {
		.mode = VM_MODE_DEFAULT,
		.type = type,
	};
	struct kvm_vm *vm;
	struct kvm_vcpu *cpus[1];

	vm = __vm_create_with_vcpus(shape, 1, 0, guest_code, cpus);
	*cpu = cpus[0];

	return vm;
}

void vm_sev_launch(struct kvm_vm *vm, u64 policy, u8 *measurement)
{
	if (is_sev_snp_vm(vm)) {
		vm_enable_cap(vm, KVM_CAP_EXIT_HYPERCALL, BIT(KVM_HC_MAP_GPA_RANGE));

		snp_vm_launch_start(vm, policy);

		snp_vm_launch_update(vm);

		snp_vm_launch_finish(vm);

		return;
	}

	sev_vm_launch(vm, policy);

	if (!measurement)
		measurement = alloca(256);

	sev_vm_launch_measure(vm, measurement);

	sev_vm_launch_finish(vm);
}
