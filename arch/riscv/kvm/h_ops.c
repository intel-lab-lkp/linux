// SPDX-License-Identifier: GPL-2.0
/*
 * RISC-V Hypervisor-extension KVM backend operations.
 */
#include <linux/kvm_host.h>
#include <linux/kvm_types.h>
#include <asm/kvm_gstage.h>
#include <asm/kvm_riscv_ops.h>
#include "h_ops.h"

static int kvm_h_check_extension(struct kvm *kvm, long ext)
{
	switch (ext) {
	case KVM_CAP_PRE_FAULT_MEMORY:
	case KVM_CAP_SET_GUEST_DEBUG:
		return 1;
	case KVM_CAP_VM_GPA_BITS:
		if (!kvm)
			return kvm_riscv_gstage_gpa_bits(kvm_riscv_gstage_max_pgd_levels);
		return kvm_riscv_gstage_gpa_bits(kvm->arch.pgd_levels);
	default:
		return 0;
	}
}

const struct kvm_riscv_ops kvm_riscv_h_ops = {
	.name = "riscv-h",
	.check_extension = kvm_h_check_extension,
	.dev_ioctl = kvm_h_dev_ioctl,
	.enable_virtualization_cpu = kvm_h_enable_virtualization_cpu,
	.disable_virtualization_cpu = kvm_h_disable_virtualization_cpu,
	.init_vm = kvm_h_init_vm,
	.destroy_vm = kvm_h_destroy_vm,
	.vm_enable_cap = kvm_h_vm_enable_cap,
	.vm_ioctl = kvm_h_vm_ioctl,
	.mmu_enable_log_dirty_pt_masked = kvm_h_mmu_enable_log_dirty_pt_masked,
	.sync_dirty_log = kvm_h_sync_dirty_log,
	.free_memslot = kvm_h_free_memslot,
	.memslots_updated = kvm_h_memslots_updated,
	.flush_shadow_all = kvm_h_flush_shadow_all,
	.flush_shadow_memslot = kvm_h_flush_shadow_memslot,
	.commit_memory_region = kvm_h_commit_memory_region,
	.prepare_memory_region = kvm_h_prepare_memory_region,
	.pre_fault_allowed = kvm_h_pre_fault_allowed,
	.vcpu_pre_fault_memory = kvm_h_vcpu_pre_fault_memory,
	.mmu_ioremap = kvm_h_mmu_ioremap,
	.mmu_iounmap = kvm_h_mmu_iounmap,
	.unmap_gfn_range = kvm_h_unmap_gfn_range,
	.age_gfn = kvm_h_age_gfn,
	.test_age_gfn = kvm_h_test_age_gfn,
	.flush_remote_tlbs_range = kvm_h_flush_remote_tlbs_range,
	.vcpu_precreate = kvm_h_vcpu_precreate,
	.vcpu_create = kvm_h_vcpu_create,
	.vcpu_postcreate = kvm_h_vcpu_postcreate,
	.vcpu_destroy = kvm_h_vcpu_destroy,
	.vcpu_runnable = kvm_h_vcpu_runnable,
	.vcpu_in_kernel = kvm_h_vcpu_in_kernel,
#ifdef CONFIG_GUEST_PERF_EVENTS
	.vcpu_get_ip = kvm_h_vcpu_get_ip,
#endif
	.vcpu_fault = kvm_h_vcpu_fault,
	.vcpu_unlocked_ioctl = kvm_h_vcpu_unlocked_ioctl,
	.vcpu_ioctl = kvm_h_vcpu_ioctl,
	.vcpu_get_sregs = kvm_h_vcpu_get_sregs,
	.vcpu_set_sregs = kvm_h_vcpu_set_sregs,
	.vcpu_get_fpu = kvm_h_vcpu_get_fpu,
	.vcpu_set_fpu = kvm_h_vcpu_set_fpu,
	.vcpu_translate = kvm_h_vcpu_translate,
	.vcpu_get_regs = kvm_h_vcpu_get_regs,
	.vcpu_set_regs = kvm_h_vcpu_set_regs,
	.vcpu_get_mpstate = kvm_h_vcpu_get_mpstate,
	.vcpu_set_mpstate = kvm_h_vcpu_set_mpstate,
	.vcpu_set_guest_debug = kvm_h_vcpu_set_guest_debug,
	.vcpu_load = kvm_h_vcpu_load,
	.vcpu_put = kvm_h_vcpu_put,
	.vcpu_run = kvm_h_vcpu_run,
	.vcpu_set_interrupt = kvm_h_vcpu_set_interrupt,
	.vcpu_unset_interrupt = kvm_h_vcpu_unset_interrupt,
	.vcpu_has_interrupts = kvm_h_vcpu_has_interrupts,
	.cpu_has_pending_timer = kvm_h_cpu_has_pending_timer,
};
