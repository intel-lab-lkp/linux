/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Huawei Technologies Co., Ltd.
 * Author: Kunkun Jiang <jiangkunkun@huawei.com>
 */
#ifndef __ARM64_KVM_PVM_H
#define __ARM64_KVM_PVM_H

#include <linux/kvm_host.h>

int kvm_pvm_emulate_sysreg(struct kvm_vcpu *vcpu, u32 insn);
int kvm_pvm_emulate_dc_by_va(struct kvm_vcpu *vcpu, u32 insn);
int kvm_pvm_emulate_at(struct kvm_vcpu *vcpu, u32 insn);
int kvm_pvm_read_guest_insn(struct kvm_vcpu *vcpu, u32 *insn);

void kvm_pvm_emulate_eret(struct kvm_vcpu *vcpu);
void kvm_pvm_inject_serror(struct kvm_vcpu *vcpu);

#endif /* __ARM64_KVM_PVM_H */
