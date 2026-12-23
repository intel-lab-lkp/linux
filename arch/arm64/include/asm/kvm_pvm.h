/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Huawei Technologies Co., Ltd.
 * Author: Kunkun Jiang <jiangkunkun@huawei.com>
 */

#ifndef __ARM64_KVM_PVM_H__
#define __ARM64_KVM_PVM_H__

#include <linux/types.h>

struct kvm_vcpu;
bool kvm_pvm_vgic_cpuif_access(struct kvm_vcpu *vcpu, u32 sysreg,
			       bool is_write, u64 *val);

bool kvm_pvm_vgic_vcpu_pending_irq(struct kvm_vcpu *vcpu);
void kvm_pvm_vgic_flush_hwstate(struct kvm_vcpu *vcpu);

#endif /* __ARM64_KVM_PVM_H__ */
