/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KVM_RISCV_H_OPS_H
#define __KVM_RISCV_H_OPS_H

#include <linux/kvm_host.h>
#include <linux/kvm_types.h>

long kvm_h_dev_ioctl(struct file *filp,
			unsigned int ioctl, unsigned long arg);
int kvm_h_enable_virtualization_cpu(void);
void kvm_h_disable_virtualization_cpu(void);
int kvm_h_init_vm(struct kvm *kvm, unsigned long type);
void kvm_h_destroy_vm(struct kvm *kvm);
int kvm_h_vm_enable_cap(struct kvm *kvm, struct kvm_enable_cap *cap);
int kvm_h_vm_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg);
void kvm_h_mmu_enable_log_dirty_pt_masked(struct kvm *kvm,
					     struct kvm_memory_slot *slot,
					     gfn_t gfn_offset,
					     unsigned long mask);
void kvm_h_sync_dirty_log(struct kvm *kvm, struct kvm_memory_slot *memslot);
void kvm_h_free_memslot(struct kvm *kvm, struct kvm_memory_slot *free);
void kvm_h_memslots_updated(struct kvm *kvm, u64 gen);
void kvm_h_flush_shadow_all(struct kvm *kvm);
void kvm_h_flush_shadow_memslot(struct kvm *kvm,
				   struct kvm_memory_slot *slot);
void kvm_h_commit_memory_region(struct kvm *kvm,
				struct kvm_memory_slot *old,
				const struct kvm_memory_slot *new,
				enum kvm_mr_change change);
int kvm_h_prepare_memory_region(struct kvm *kvm,
				const struct kvm_memory_slot *old,
				struct kvm_memory_slot *new,
				enum kvm_mr_change change);
int kvm_h_pre_fault_allowed(struct kvm_vcpu *vcpu);
long kvm_h_vcpu_pre_fault_memory(struct kvm_vcpu *vcpu,
				    struct kvm_pre_fault_memory *range);
int kvm_h_mmu_ioremap(struct kvm *kvm, gpa_t gpa, phys_addr_t hpa,
			  unsigned long size, bool writable, bool in_atomic);
void kvm_h_mmu_iounmap(struct kvm *kvm, gpa_t gpa, unsigned long size);
bool kvm_h_unmap_gfn_range(struct kvm *kvm, struct kvm_gfn_range *range);
bool kvm_h_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range);
bool kvm_h_test_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range);
int kvm_h_flush_remote_tlbs_range(struct kvm *kvm, gfn_t gfn, u64 nr_pages);
int kvm_h_vcpu_precreate(struct kvm *kvm, unsigned int id);
int kvm_h_vcpu_create(struct kvm_vcpu *vcpu);
void kvm_h_vcpu_postcreate(struct kvm_vcpu *vcpu);
void kvm_h_vcpu_destroy(struct kvm_vcpu *vcpu);
int kvm_h_vcpu_runnable(struct kvm_vcpu *vcpu);
bool kvm_h_vcpu_in_kernel(struct kvm_vcpu *vcpu);
#ifdef CONFIG_GUEST_PERF_EVENTS
unsigned long kvm_h_vcpu_get_ip(struct kvm_vcpu *vcpu);
#endif
vm_fault_t kvm_h_vcpu_fault(struct kvm_vcpu *vcpu, struct vm_fault *vmf);
long kvm_h_vcpu_unlocked_ioctl(struct file *filp, unsigned int ioctl,
				  unsigned long arg);
long kvm_h_vcpu_ioctl(struct file *filp,
			 unsigned int ioctl, unsigned long arg);
int kvm_h_vcpu_get_sregs(struct kvm_vcpu *vcpu,
				  struct kvm_sregs *sregs);
int kvm_h_vcpu_set_sregs(struct kvm_vcpu *vcpu,
				  struct kvm_sregs *sregs);
int kvm_h_vcpu_get_fpu(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu);
int kvm_h_vcpu_set_fpu(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu);
int kvm_h_vcpu_translate(struct kvm_vcpu *vcpu,
				  struct kvm_translation *tr);
int kvm_h_vcpu_get_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs);
int kvm_h_vcpu_set_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs);
int kvm_h_vcpu_get_mpstate(struct kvm_vcpu *vcpu,
				    struct kvm_mp_state *mp_state);
int kvm_h_vcpu_set_mpstate(struct kvm_vcpu *vcpu,
				    struct kvm_mp_state *mp_state);
int kvm_h_vcpu_set_guest_debug(struct kvm_vcpu *vcpu,
					struct kvm_guest_debug *dbg);
void kvm_h_vcpu_load(struct kvm_vcpu *vcpu, int cpu);
void kvm_h_vcpu_put(struct kvm_vcpu *vcpu);
int kvm_h_vcpu_run(struct kvm_vcpu *vcpu);
int kvm_h_vcpu_set_interrupt(struct kvm_vcpu *vcpu, unsigned int irq);
int kvm_h_vcpu_unset_interrupt(struct kvm_vcpu *vcpu, unsigned int irq);
bool kvm_h_vcpu_has_interrupts(struct kvm_vcpu *vcpu, u64 mask);
int kvm_h_cpu_has_pending_timer(struct kvm_vcpu *vcpu);

extern const struct kvm_riscv_ops kvm_riscv_h_ops;

#endif
