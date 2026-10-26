// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2021 Western Digital Corporation or its affiliates.
 *
 * Authors:
 *     Atish Patra <atish.patra@wdc.com>
 *     Anup Patel <anup.patel@wdc.com>
 */

#include <linux/errno.h>
#include <linux/err.h>
#include <linux/kvm_host.h>
#include <linux/nospec.h>
#include <linux/uaccess.h>
#include <asm/cpufeature.h>
#include <asm/kvm_isa.h>

#ifdef CONFIG_FPU
void kvm_riscv_vcpu_fp_reset(struct kvm_vcpu *vcpu)
{
	struct kvm_cpu_context *cntx = &vcpu->arch.guest_context;

	cntx->sstatus &= ~SR_FS;
	if (riscv_isa_extension_available(vcpu->arch.isa, F) ||
	    riscv_isa_extension_available(vcpu->arch.isa, D))
		cntx->sstatus |= SR_FS_INITIAL;
	else
		cntx->sstatus |= SR_FS_OFF;
}

static void kvm_riscv_vcpu_fp_clean(struct kvm_cpu_context *cntx)
{
	cntx->sstatus &= ~SR_FS;
	cntx->sstatus |= SR_FS_CLEAN;
}

void kvm_riscv_vcpu_guest_fp_save(struct kvm_cpu_context *cntx,
				  const unsigned long *isa)
{
	if ((cntx->sstatus & SR_FS) == SR_FS_DIRTY) {
		if (riscv_isa_extension_available(isa, D))
			__kvm_riscv_fp_d_save(cntx);
		else if (riscv_isa_extension_available(isa, F))
			__kvm_riscv_fp_f_save(cntx);
		kvm_riscv_vcpu_fp_clean(cntx);
	}
}

void kvm_riscv_vcpu_guest_fp_restore(struct kvm_cpu_context *cntx,
				     const unsigned long *isa)
{
	if ((cntx->sstatus & SR_FS) != SR_FS_OFF) {
		if (riscv_isa_extension_available(isa, D))
			__kvm_riscv_fp_d_restore(cntx);
		else if (riscv_isa_extension_available(isa, F))
			__kvm_riscv_fp_f_restore(cntx);
		kvm_riscv_vcpu_fp_clean(cntx);
	}
}

void kvm_riscv_vcpu_host_fp_save(struct kvm_cpu_context *cntx)
{
	/* No need to check host sstatus as it can be modified outside */
	if (!kvm_riscv_isa_check_host(D))
		__kvm_riscv_fp_d_save(cntx);
	else if (!kvm_riscv_isa_check_host(F))
		__kvm_riscv_fp_f_save(cntx);
}

void kvm_riscv_vcpu_host_fp_restore(struct kvm_cpu_context *cntx)
{
	if (!kvm_riscv_isa_check_host(D))
		__kvm_riscv_fp_d_restore(cntx);
	else if (!kvm_riscv_isa_check_host(F))
		__kvm_riscv_fp_f_restore(cntx);
}
#endif

int kvm_riscv_vcpu_get_reg_fp(struct kvm_vcpu *vcpu,
			      const struct kvm_one_reg *reg,
			      unsigned long rtype)
{
	struct kvm_cpu_context *cntx = &vcpu->arch.guest_context;
	unsigned long __user *uaddr =
			(unsigned long __user *)(unsigned long)reg->addr;
	unsigned long token_reg_num = reg->id & ~(KVM_REG_ARCH_MASK |
					    KVM_REG_SIZE_MASK |
					    rtype);
	void *reg_val;

	u32 *fcsr_addr;
	void *f_array_addr;
	size_t byte_offset = 0;
	unsigned long offical_fcsr_num = 0;
	unsigned long offical_first_reg = 0;
	unsigned long offical_last_reg = 0;

	if ((rtype == KVM_REG_RISCV_FP_F) &&
	    riscv_isa_extension_available(vcpu->arch.isa, F)) {
		fcsr_addr = &cntx->fp.f.fcsr;
		f_array_addr = &cntx->fp.f.f;
		byte_offset = 4;
		offical_fcsr_num = KVM_REG_RISCV_FP_F_REG(fcsr);
		offical_first_reg = KVM_REG_RISCV_FP_F_REG(f[0]);
		offical_last_reg = KVM_REG_RISCV_FP_F_REG(f[31]);
	} else if  ((rtype == KVM_REG_RISCV_FP_D) &&
			   riscv_isa_extension_available(vcpu->arch.isa, D)) {
		fcsr_addr = &cntx->fp.d.fcsr;
		f_array_addr = &cntx->fp.d.f;
		byte_offset = 8;
		offical_fcsr_num = KVM_REG_RISCV_FP_D_REG(fcsr);
		offical_first_reg = KVM_REG_RISCV_FP_D_REG(f[0]);
		offical_last_reg = KVM_REG_RISCV_FP_D_REG(f[31]);
	} else {
		return -ENOENT;
	}

	if (token_reg_num == offical_fcsr_num) {
		if (KVM_REG_SIZE(reg->id) != sizeof(u32))
			return -EINVAL;
		reg_val = fcsr_addr;
	} else if ((offical_first_reg <= token_reg_num) && (token_reg_num <= offical_last_reg)) {
		if ((KVM_REG_SIZE(reg->id) != sizeof(u32)) &&
		    (KVM_REG_SIZE(reg->id) != sizeof(u64))) {
			return -EINVAL;
		}
		token_reg_num = array_index_nospec(token_reg_num,
						   32);
		reg_val = (u8 *)f_array_addr + (token_reg_num * byte_offset);
	} else {
		return -ENOENT;
	}

	if (copy_to_user(uaddr, reg_val, KVM_REG_SIZE(reg->id)))
		return -EFAULT;

	return 0;
}

int kvm_riscv_vcpu_set_reg_fp(struct kvm_vcpu *vcpu,
			      const struct kvm_one_reg *reg,
			      unsigned long rtype)
{
	struct kvm_cpu_context *cntx = &vcpu->arch.guest_context;
	unsigned long __user *uaddr =
			(unsigned long __user *)(unsigned long)reg->addr;
	unsigned long token_reg_num = reg->id & ~(KVM_REG_ARCH_MASK |
					    KVM_REG_SIZE_MASK |
					    rtype);
	void *reg_val;

	u32 *fcsr_addr;
	void *f_array_addr;
	size_t byte_offset = 0;
	unsigned long offical_fcsr_num = 0;
	unsigned long offical_first_reg = 0;
	unsigned long offical_last_reg = 0;

	if ((rtype == KVM_REG_RISCV_FP_F) &&
	    riscv_isa_extension_available(vcpu->arch.isa, F)) {
		fcsr_addr = &cntx->fp.f.fcsr;
		f_array_addr = &cntx->fp.f.f;
		byte_offset = 4;
		offical_fcsr_num = KVM_REG_RISCV_FP_F_REG(fcsr);
		offical_first_reg = KVM_REG_RISCV_FP_F_REG(f[0]);
		offical_last_reg = KVM_REG_RISCV_FP_F_REG(f[31]);
	} else if  ((rtype == KVM_REG_RISCV_FP_D) &&
			   riscv_isa_extension_available(vcpu->arch.isa, D)) {
		fcsr_addr = &cntx->fp.d.fcsr;
		f_array_addr = &cntx->fp.d.f;
		byte_offset = 8;
		offical_fcsr_num = KVM_REG_RISCV_FP_D_REG(fcsr);
		offical_first_reg = KVM_REG_RISCV_FP_D_REG(f[0]);
		offical_last_reg = KVM_REG_RISCV_FP_D_REG(f[31]);
	} else {
		return -ENOENT;
	}

	if (token_reg_num == offical_fcsr_num) {
		if (KVM_REG_SIZE(reg->id) != sizeof(u32))
			return -EINVAL;
		reg_val = fcsr_addr;
	} else if ((offical_first_reg <= token_reg_num) && (token_reg_num <= offical_last_reg)) {
		if ((KVM_REG_SIZE(reg->id) != sizeof(u32)) &&
		    (KVM_REG_SIZE(reg->id) != sizeof(u64))) {
			return -EINVAL;
		}
		token_reg_num = array_index_nospec(token_reg_num,
						   32);
		reg_val = (u8 *)f_array_addr + (token_reg_num * byte_offset);
	} else {
		return -ENOENT;
	}

	if (copy_from_user(reg_val, uaddr, KVM_REG_SIZE(reg->id)))
		return -EFAULT;

	return 0;
}
