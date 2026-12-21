/* SPDX-License-Identifier: GPL-2.0 */
/*
 * RISC-V KVM backend operations.
 */
#ifndef __ASM_KVM_RISCV_OPS_H
#define __ASM_KVM_RISCV_OPS_H

#include <linux/kvm_types.h>
#include <linux/mm_types.h>

struct kvm;
struct kvm_vcpu;
struct file;
struct vm_fault;
struct kvm_memory_slot;
struct kvm_gfn_range;
struct kvm_enable_cap;
struct kvm_pre_fault_memory;
enum kvm_mr_change;

struct kvm_riscv_ops {
	const char *name;
	int (*check_extension)(struct kvm *kvm, long ext);
	long (*dev_ioctl)(struct file *filp,
			unsigned int ioctl, unsigned long arg);
	int (*enable_virtualization_cpu)(void);
	void (*disable_virtualization_cpu)(void);
	int (*init_vm)(struct kvm *kvm, unsigned long type);
	void (*destroy_vm)(struct kvm *kvm);
	int (*vm_enable_cap)(struct kvm *kvm, struct kvm_enable_cap *cap);
	int (*vm_ioctl)(struct file *filp, unsigned int ioctl, unsigned long arg);
	void (*mmu_enable_log_dirty_pt_masked)(struct kvm *kvm,
					     struct kvm_memory_slot *slot,
					     gfn_t gfn_offset,
					     unsigned long mask);
	void (*sync_dirty_log)(struct kvm *kvm, struct kvm_memory_slot *memslot);
	void (*free_memslot)(struct kvm *kvm, struct kvm_memory_slot *free);
	void (*memslots_updated)(struct kvm *kvm, u64 gen);
	void (*flush_shadow_all)(struct kvm *kvm);
	void (*flush_shadow_memslot)(struct kvm *kvm,
				   struct kvm_memory_slot *slot);
	void (*commit_memory_region)(struct kvm *kvm,
				struct kvm_memory_slot *old,
				const struct kvm_memory_slot *new,
				enum kvm_mr_change change);
	int (*prepare_memory_region)(struct kvm *kvm,
				const struct kvm_memory_slot *old,
				struct kvm_memory_slot *new,
				enum kvm_mr_change change);
	int (*pre_fault_allowed)(struct kvm_vcpu *vcpu);
	long (*vcpu_pre_fault_memory)(struct kvm_vcpu *vcpu,
				    struct kvm_pre_fault_memory *range);
	int (*mmu_ioremap)(struct kvm *kvm, gpa_t gpa, phys_addr_t hpa,
			  unsigned long size, bool writable, bool in_atomic);
	void (*mmu_iounmap)(struct kvm *kvm, gpa_t gpa, unsigned long size);
	bool (*unmap_gfn_range)(struct kvm *kvm, struct kvm_gfn_range *range);
	bool (*age_gfn)(struct kvm *kvm, struct kvm_gfn_range *range);
	bool (*test_age_gfn)(struct kvm *kvm, struct kvm_gfn_range *range);
	int (*flush_remote_tlbs_range)(struct kvm *kvm, gfn_t gfn, u64 nr_pages);
	int (*vcpu_precreate)(struct kvm *kvm, unsigned int id);
	int (*vcpu_create)(struct kvm_vcpu *vcpu);
	void (*vcpu_postcreate)(struct kvm_vcpu *vcpu);
	void (*vcpu_destroy)(struct kvm_vcpu *vcpu);
	int (*vcpu_runnable)(struct kvm_vcpu *vcpu);
	bool (*vcpu_in_kernel)(struct kvm_vcpu *vcpu);
#ifdef CONFIG_GUEST_PERF_EVENTS
	unsigned long (*vcpu_get_ip)(struct kvm_vcpu *vcpu);
#endif
	vm_fault_t (*vcpu_fault)(struct kvm_vcpu *vcpu, struct vm_fault *vmf);
	long (*vcpu_unlocked_ioctl)(struct file *filp, unsigned int ioctl,
				  unsigned long arg);
	long (*vcpu_ioctl)(struct file *filp,
			 unsigned int ioctl, unsigned long arg);
	int (*vcpu_get_sregs)(struct kvm_vcpu *vcpu,
				  struct kvm_sregs *sregs);
	int (*vcpu_set_sregs)(struct kvm_vcpu *vcpu,
				  struct kvm_sregs *sregs);
	int (*vcpu_get_fpu)(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu);
	int (*vcpu_set_fpu)(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu);
	int (*vcpu_translate)(struct kvm_vcpu *vcpu,
				  struct kvm_translation *tr);
	int (*vcpu_get_regs)(struct kvm_vcpu *vcpu, struct kvm_regs *regs);
	int (*vcpu_set_regs)(struct kvm_vcpu *vcpu, struct kvm_regs *regs);
	int (*vcpu_get_mpstate)(struct kvm_vcpu *vcpu,
				    struct kvm_mp_state *mp_state);
	int (*vcpu_set_mpstate)(struct kvm_vcpu *vcpu,
				    struct kvm_mp_state *mp_state);
	int (*vcpu_set_guest_debug)(struct kvm_vcpu *vcpu,
					struct kvm_guest_debug *dbg);
	void (*vcpu_load)(struct kvm_vcpu *vcpu, int cpu);
	void (*vcpu_put)(struct kvm_vcpu *vcpu);
	int (*vcpu_run)(struct kvm_vcpu *vcpu);
	int (*vcpu_set_interrupt)(struct kvm_vcpu *vcpu, unsigned int irq);
	int (*vcpu_unset_interrupt)(struct kvm_vcpu *vcpu, unsigned int irq);
	bool (*vcpu_has_interrupts)(struct kvm_vcpu *vcpu, u64 mask);
	int (*cpu_has_pending_timer)(struct kvm_vcpu *vcpu);
};

int kvm_arch_enable_virtualization_cpu(void);
void kvm_arch_disable_virtualization_cpu(void);
int kvm_riscv_backend_register(const struct kvm_riscv_ops *ops);
void kvm_riscv_backend_unregister(const struct kvm_riscv_ops *ops);

#endif /* __ASM_KVM_RISCV_OPS_H */
