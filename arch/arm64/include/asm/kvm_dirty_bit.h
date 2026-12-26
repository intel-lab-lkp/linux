/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Hardware-assisted stage-2 dirty tracking support.
 *
 * Copyright (C) 2026 Huawei Technologies Co., Ltd
 * Author: Tian Zheng <zhengtian10@huawei.com>
 */

#ifndef __ARM64_KVM_DIRTY_BIT_H__
#define __ARM64_KVM_DIRTY_BIT_H__

#include <asm/kvm_pgtable.h>
#include <asm/sysreg.h>
#include <linux/kvm_host.h>
#include <linux/sizes.h>

#define KVM_ARM_HDBSS_DEFAULT_SIZE  PAGE_SIZE
#define KVM_ARM_HDBSS_MIN_SIZE      SZ_4K
#define KVM_ARM_HDBSS_MAX_SIZE      SZ_2M

#define HDBSS_ENTRY_VALID	BIT(0)
#define HDBSS_ENTRY_IPA	GENMASK_ULL(55, 12)

static inline bool kvm_hdbss_enabled(struct kvm *kvm)
{
	return READ_ONCE(kvm->arch.mmu.vtcr) & VTCR_EL2_HDBSS;
}

void kvm_flush_hdbss_buffer(struct kvm_vcpu *vcpu);
int kvm_handle_hdbss_fault(struct kvm_vcpu *vcpu);
void kvm_arch_update_hdbss_buffer_size(struct kvm *kvm);

int kvm_arm_vcpu_alloc_hdbss(struct kvm_vcpu *vcpu);
void kvm_arm_vcpu_free_hdbss(struct kvm_vcpu *vcpu);
void __load_hdbss(struct kvm_vcpu *vcpu);

#endif /* __ARM64_KVM_DIRTY_BIT_H__ */
