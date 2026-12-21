// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 Western Digital Corporation or its affiliates.
 *
 * Authors:
 *     Anup Patel <anup.patel@wdc.com>
 */

#include <linux/errno.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <linux/kvm_host.h>
#include <asm/kvm_riscv_ops.h>
#include "h_ops.h"
#include <asm/kvm_mmu.h>

int kvm_h_init_vm(struct kvm *kvm, unsigned long type)
{
	int r;

	r = kvm_riscv_mmu_alloc_pgd(kvm);
	if (r)
		return r;

	r = kvm_riscv_gstage_vmid_init(kvm);
	if (r) {
		kvm_riscv_mmu_free_pgd(kvm);
		return r;
	}

	kvm_riscv_aia_init_vm(kvm);

	kvm_riscv_guest_timer_init(kvm);

	return 0;
}

void kvm_h_destroy_vm(struct kvm *kvm)
{
	kvm_destroy_vcpus(kvm);

	kvm_riscv_aia_destroy_vm(kvm);

	/* Wait for pending G-stage page-table RCU callbacks. */
	rcu_barrier();

	kvm_mmu_free_memory_cache(&kvm->arch.pgd_split_page_cache);
}

int kvm_h_vm_enable_cap(struct kvm *kvm, struct kvm_enable_cap *cap)
{
	if (cap->flags)
		return -EINVAL;

	switch (cap->cap) {
	case KVM_CAP_RISCV_MP_STATE_RESET:
		kvm->arch.mp_state_reset = true;
		return 0;
	case KVM_CAP_VM_GPA_BITS: {
		unsigned long gpa_bits = cap->args[0];
		unsigned long new_levels;
		int r = 0;

		/* Decide target pgd levels from requested gpa_bits */
#ifdef CONFIG_64BIT
		if (gpa_bits <= 41)
			new_levels = 3;        /* Sv39x4 */
		else if (gpa_bits <= 50)
			new_levels = 4;        /* Sv48x4 */
		else if (gpa_bits <= 59)
			new_levels = 5;        /* Sv57x4 */
		else
			return -EINVAL;
#else
		/* 32-bit: only Sv32x4*/
		if (gpa_bits <= 34)
			new_levels = 2;
		else
			return -EINVAL;
#endif
		if (new_levels > kvm_riscv_gstage_max_pgd_levels)
			return -EINVAL;

		/* Follow KVM's lock ordering: kvm->lock -> kvm->slots_lock. */
		mutex_lock(&kvm->lock);
		mutex_lock(&kvm->slots_lock);

		if (kvm->created_vcpus || !kvm_are_all_memslots_empty(kvm) ||
		    kvm_riscv_aia_initialized(kvm))
			r = -EBUSY;
		else
			kvm->arch.pgd_levels = new_levels;

		mutex_unlock(&kvm->slots_lock);
		mutex_unlock(&kvm->lock);

		return r;
	}
	default:
		return -EINVAL;
	}
}

int kvm_h_vm_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	return -EINVAL;
}
