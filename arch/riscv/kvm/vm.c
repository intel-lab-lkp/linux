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
#include <asm/kvm_mmu.h>
#include <asm/sbi.h>

const struct kvm_stats_desc kvm_vm_stats_desc[] = {
	KVM_GENERIC_VM_STATS()
};
static_assert(ARRAY_SIZE(kvm_vm_stats_desc) ==
		sizeof(struct kvm_vm_stat) / sizeof(u64));

const struct kvm_stats_header kvm_vm_stats_header = {
	.name_size = KVM_STATS_NAME_SIZE,
	.num_desc = ARRAY_SIZE(kvm_vm_stats_desc),
	.id_offset =  sizeof(struct kvm_stats_header),
	.desc_offset = sizeof(struct kvm_stats_header) + KVM_STATS_NAME_SIZE,
	.data_offset = sizeof(struct kvm_stats_header) + KVM_STATS_NAME_SIZE +
		       sizeof(kvm_vm_stats_desc),
};

int kvm_arch_init_vm(struct kvm *kvm, unsigned long type)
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

void kvm_arch_destroy_vm(struct kvm *kvm)
{
	kvm_destroy_vcpus(kvm);

	synchronize_srcu_expedited(&kvm->srcu);
	kfree(srcu_dereference_check(kvm->arch.pmu_event_filter, &kvm->srcu, 1));

	kvm_riscv_aia_destroy_vm(kvm);

	kvm_mmu_free_memory_cache(&kvm->arch.pgd_split_page_cache);
}

int kvm_vm_ioctl_irq_line(struct kvm *kvm, struct kvm_irq_level *irql,
			  bool line_status)
{
	if (!irqchip_in_kernel(kvm))
		return -ENXIO;

	return kvm_riscv_aia_inject_irq(kvm, irql->irq, irql->level);
}

int kvm_set_msi(struct kvm_kernel_irq_routing_entry *e,
		struct kvm *kvm, int irq_source_id,
		int level, bool line_status)
{
	struct kvm_msi msi;

	if (!level)
		return -1;

	msi.address_lo = e->msi.address_lo;
	msi.address_hi = e->msi.address_hi;
	msi.data = e->msi.data;
	msi.flags = e->msi.flags;
	msi.devid = e->msi.devid;

	return kvm_riscv_aia_inject_msi(kvm, &msi);
}

static int kvm_riscv_set_irq(struct kvm_kernel_irq_routing_entry *e,
			     struct kvm *kvm, int irq_source_id,
			     int level, bool line_status)
{
	return kvm_riscv_aia_inject_irq(kvm, e->irqchip.pin, level);
}

int kvm_riscv_setup_default_irq_routing(struct kvm *kvm, u32 lines)
{
	struct kvm_irq_routing_entry *ents;
	int i, rc;

	ents = kzalloc_objs(*ents, lines);
	if (!ents)
		return -ENOMEM;

	for (i = 0; i < lines; i++) {
		ents[i].gsi = i;
		ents[i].type = KVM_IRQ_ROUTING_IRQCHIP;
		ents[i].u.irqchip.irqchip = 0;
		ents[i].u.irqchip.pin = i;
	}
	rc = kvm_set_irq_routing(kvm, ents, lines, 0);
	kfree(ents);

	return rc;
}

bool kvm_arch_can_set_irq_routing(struct kvm *kvm)
{
	return irqchip_in_kernel(kvm);
}

int kvm_set_routing_entry(struct kvm *kvm,
			  struct kvm_kernel_irq_routing_entry *e,
			  const struct kvm_irq_routing_entry *ue)
{
	int r = -EINVAL;

	switch (ue->type) {
	case KVM_IRQ_ROUTING_IRQCHIP:
		e->set = kvm_riscv_set_irq;
		e->irqchip.irqchip = ue->u.irqchip.irqchip;
		e->irqchip.pin = ue->u.irqchip.pin;
		if ((e->irqchip.pin >= KVM_IRQCHIP_NUM_PINS) ||
		    (e->irqchip.irqchip >= KVM_NR_IRQCHIPS))
			goto out;
		break;
	case KVM_IRQ_ROUTING_MSI:
		e->set = kvm_set_msi;
		e->msi.address_lo = ue->u.msi.address_lo;
		e->msi.address_hi = ue->u.msi.address_hi;
		e->msi.data = ue->u.msi.data;
		e->msi.flags = ue->flags;
		e->msi.devid = ue->u.msi.devid;
		break;
	default:
		goto out;
	}
	r = 0;
out:
	return r;
}

int kvm_arch_set_irq_inatomic(struct kvm_kernel_irq_routing_entry *e,
			      struct kvm *kvm, int irq_source_id, int level,
			      bool line_status)
{
	if (!level)
		return -EWOULDBLOCK;

	switch (e->type) {
	case KVM_IRQ_ROUTING_MSI:
		return kvm_set_msi(e, kvm, irq_source_id, level, line_status);

	case KVM_IRQ_ROUTING_IRQCHIP:
		return kvm_riscv_set_irq(e, kvm, irq_source_id,
					 level, line_status);
	}

	return -EWOULDBLOCK;
}

bool kvm_arch_irqchip_in_kernel(struct kvm *kvm)
{
	return irqchip_in_kernel(kvm);
}

int kvm_vm_ioctl_check_extension(struct kvm *kvm, long ext)
{
	int r;

	switch (ext) {
	case KVM_CAP_IRQCHIP:
		r = kvm_riscv_aia_available();
		break;
	case KVM_CAP_IOEVENTFD:
	case KVM_CAP_USER_MEMORY:
	case KVM_CAP_DESTROY_MEMORY_REGION_WORKS:
	case KVM_CAP_ONE_REG:
	case KVM_CAP_READONLY_MEM:
	case KVM_CAP_MP_STATE:
	case KVM_CAP_IMMEDIATE_EXIT:
	case KVM_CAP_SET_GUEST_DEBUG:
	case KVM_CAP_PMU_EVENT_FILTER:
	case KVM_CAP_PRE_FAULT_MEMORY:
		r = 1;
		break;
	case KVM_CAP_NR_VCPUS:
		r = min_t(unsigned int, num_online_cpus(), KVM_MAX_VCPUS);
		break;
	case KVM_CAP_MAX_VCPUS:
		r = KVM_MAX_VCPUS;
		break;
	case KVM_CAP_NR_MEMSLOTS:
		r = KVM_USER_MEM_SLOTS;
		break;
	case KVM_CAP_VM_GPA_BITS:
		if (!kvm)
			r = kvm_riscv_gstage_gpa_bits(kvm_riscv_gstage_max_pgd_levels);
		else
			r = kvm_riscv_gstage_gpa_bits(kvm->arch.pgd_levels);
		break;
	default:
		r = 0;
		break;
	}

	return r;
}

int kvm_vm_ioctl_enable_cap(struct kvm *kvm, struct kvm_enable_cap *cap)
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

static int kvm_riscv_pmu_event_validate(const struct kvm_pmu_event *event)
{
	u32 idx = event->event_idx;
	u32 code = idx & SBI_PMU_EVENT_IDX_CODE_MASK;

	if (event->pad || !idx || (idx & ~SBI_PMU_EVENT_IDX_MASK))
		return -EINVAL;

	switch ((idx & SBI_PMU_EVENT_IDX_TYPE_MASK) >> 16) {
	case SBI_PMU_EVENT_TYPE_HW:
		if (!code || code >= SBI_PMU_HW_GENERAL_MAX || event->event_data)
			return -EINVAL;
		break;
	case SBI_PMU_EVENT_TYPE_CACHE:
		if (event->event_data ||
		    ((code & SBI_PMU_EVENT_CACHE_ID_CODE_MASK) >> SBI_PMU_EVENT_CACHE_ID_SHIFT) >=
				PERF_COUNT_HW_CACHE_MAX ||
		    ((code & SBI_PMU_EVENT_CACHE_OP_ID_CODE_MASK) >>
			 SBI_PMU_EVENT_CACHE_OP_SHIFT) >=
				PERF_COUNT_HW_CACHE_OP_MAX ||
		    (code & SBI_PMU_EVENT_CACHE_RESULT_ID_CODE_MASK) >=
				PERF_COUNT_HW_CACHE_RESULT_MAX)
			return -EINVAL;
		break;
	case SBI_PMU_EVENT_TYPE_RAW:
		if (code || (event->event_data & ~RISCV_PMU_RAW_EVENT_MASK))
			return -EINVAL;
		break;
	case SBI_PMU_EVENT_TYPE_RAW_V2:
		if (code || (event->event_data & ~RISCV_PMU_RAW_EVENT_V2_MASK))
			return -EINVAL;
		break;
	case SBI_PMU_EVENT_TYPE_FW:
		if (code < SBI_PMU_FW_MAX) {
			if (event->event_data)
				return -EINVAL;
		} else if (code < 256) {
			return -EINVAL;
		} else if (code < RISCV_PLAT_FW_EVENT) {
			if (event->event_data)
				return -EINVAL;
		} else if (code == RISCV_PLAT_FW_EVENT) {
			if (event->event_data & ~RISCV_PMU_PLAT_FW_EVENT_MASK)
				return -EINVAL;
		} else {
			return -EINVAL;
		}
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

#define KVM_PMU_EVENT_FILTER_MAX_EVENTS	256

static int kvm_riscv_vm_ioctl_set_pmu_event_filter(struct kvm *kvm,
						   void __user *argp)
{
	struct kvm_pmu_event_filter __user *user_filter = argp;
	struct kvm_pmu_event_filter *filter, tmp;
	size_t size;
	unsigned int i;
	int ret;

	if (copy_from_user(&tmp, user_filter, sizeof(tmp)))
		return -EFAULT;
	if (tmp.action != KVM_PMU_EVENT_ACTION_ALLOW &&
	    tmp.action != KVM_PMU_EVENT_ACTION_DENY)
		return -EINVAL;
	if (tmp.pad[0] || tmp.pad[1])
		return -EINVAL;
	if (tmp.nevents > KVM_PMU_EVENT_FILTER_MAX_EVENTS)
		return -E2BIG;

	size = struct_size(filter, events, tmp.nevents);
	filter = kzalloc(size, GFP_KERNEL_ACCOUNT);
	if (!filter)
		return -ENOMEM;
	filter->action = tmp.action;
	filter->nevents = tmp.nevents;
	if (copy_from_user(filter->events, user_filter->events,
			   flex_array_size(filter, events, filter->nevents))) {
		ret = -EFAULT;
		goto out_free;
	}
	for (i = 0; i < filter->nevents; i++) {
		ret = kvm_riscv_pmu_event_validate(&filter->events[i]);
		if (ret)
			goto out_free;
	}

	mutex_lock(&kvm->lock);
	filter = rcu_replace_pointer(kvm->arch.pmu_event_filter, filter,
				     mutex_is_locked(&kvm->lock));
	mutex_unlock(&kvm->lock);
	synchronize_srcu_expedited(&kvm->srcu);
	ret = 0;
out_free:
	kfree(filter);
	return ret;
}

int kvm_arch_vm_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	if (ioctl == KVM_SET_PMU_EVENT_FILTER)
		return kvm_riscv_vm_ioctl_set_pmu_event_filter(filp->private_data,
							(void __user *)arg);
	return -EINVAL;
}
