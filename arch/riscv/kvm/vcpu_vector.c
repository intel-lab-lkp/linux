// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2022 SiFive
 *
 * Authors:
 *     Vincent Chen <vincent.chen@sifive.com>
 *     Greentime Hu <greentime.hu@sifive.com>
 */

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/kvm_host.h>
#include <linux/moduleparam.h>
#include <linux/nospec.h>
#include <linux/uaccess.h>
#include <asm/cpufeature.h>
#include <asm/kvm_isa.h>
#include <asm/kvm_vcpu_vector.h>
#include <asm/vector.h>

#include "trace.h"

#ifdef CONFIG_RISCV_ISA_V
enum kvm_riscv_vector_owner_reason {
	KVM_RISCV_VECTOR_OWNER_HIT,
	KVM_RISCV_VECTOR_OWNER_EMPTY,
	KVM_RISCV_VECTOR_OWNER_OTHER_VCPU,
	KVM_RISCV_VECTOR_OWNER_COOKIE,
	KVM_RISCV_VECTOR_OWNER_GENERATION,
	KVM_RISCV_VECTOR_OWNER_GUEST_OFF,
	KVM_RISCV_VECTOR_OWNER_HOST_ON,
	KVM_RISCV_VECTOR_OWNER_MIGRATION,
	KVM_RISCV_VECTOR_OWNER_PUT_CANDIDATE,
	KVM_RISCV_VECTOR_OWNER_TASK_SAVE,
	KVM_RISCV_VECTOR_OWNER_TASK_RESTORE,
	KVM_RISCV_VECTOR_OWNER_KERNEL_VECTOR,
	KVM_RISCV_VECTOR_OWNER_CPU_STATE,
	KVM_RISCV_VECTOR_OWNER_NOT_RESIDENT,
};

struct kvm_riscv_vector_owner {
	/* Opaque comparison token; cookie rejects address reuse after destroy. */
	unsigned long identity;
	u64 cookie;
	u64 generation;
	unsigned long vcpu_id;
	unsigned long guest_vs;
};

static DEFINE_PER_CPU(struct kvm_riscv_vector_owner,
			      kvm_riscv_vector_owner);
static atomic64_t kvm_riscv_vector_owner_cookie = ATOMIC64_INIT(0);
static bool kvm_riscv_vector_owner_fastpath;
module_param_named(vector_owner_fastpath, kvm_riscv_vector_owner_fastpath,
		   bool, 0444);
MODULE_PARM_DESC(vector_owner_fastpath,
		 "Preserve matched guest Vector registers across vCPU put/load");

bool kvm_riscv_vcpu_vector_owner_enabled(void)
{
	return READ_ONCE(kvm_riscv_vector_owner_fastpath);
}

void kvm_riscv_vcpu_vector_reset(struct kvm_vcpu *vcpu)
{
	unsigned long *isa = vcpu->arch.isa;
	struct kvm_cpu_context *cntx = &vcpu->arch.guest_context;

	cntx->sstatus &= ~SR_VS;

	cntx->vector.vlenb = riscv_v_vsize / 32;

	if (riscv_isa_extension_available(isa, V)) {
		cntx->sstatus |= SR_VS_INITIAL;
		WARN_ON(!cntx->vector.datap);
		memset(cntx->vector.datap, 0, riscv_v_vsize);
	} else {
		cntx->sstatus |= SR_VS_OFF;
	}

	vcpu->arch.vector_state_generation++;
}

static void kvm_riscv_vcpu_vector_clean(struct kvm_cpu_context *cntx)
{
	cntx->sstatus &= ~SR_VS;
	cntx->sstatus |= SR_VS_CLEAN;
}

void kvm_riscv_vcpu_guest_vector_save(struct kvm_cpu_context *cntx,
				      unsigned long *isa)
{
	if ((cntx->sstatus & SR_VS) == SR_VS_DIRTY) {
		if (riscv_isa_extension_available(isa, V)) {
			struct kvm_vcpu *vcpu = container_of(cntx, struct kvm_vcpu,
							  arch.guest_context);

			__kvm_riscv_vector_save(cntx);
			vcpu->arch.vector_state_generation++;
		}
		kvm_riscv_vcpu_vector_clean(cntx);
	}
}

void kvm_riscv_vcpu_guest_vector_restore(struct kvm_cpu_context *cntx,
					 unsigned long *isa, bool csr_only)
{
	if ((cntx->sstatus & SR_VS) != SR_VS_OFF) {
		if (riscv_isa_extension_available(isa, V)) {
			struct kvm_vcpu *vcpu = container_of(cntx, struct kvm_vcpu,
							  arch.guest_context);
			unsigned long host_vs = task_pt_regs(current)->status & SR_VS;
			u32 flags = riscv_v_flags();

			flags &= ~(RISCV_V_VCPU_NEED_RESTORE |
				   RISCV_V_VCPU_CSR_RESTORE);
			flags |= csr_only ? RISCV_V_VCPU_CSR_RESTORE :
					    RISCV_V_VCPU_NEED_RESTORE;
			riscv_v_flags_set(flags);
			trace_kvm_riscv_vector_restore_request(vcpu->vcpu_id,
							       smp_processor_id(), 0, host_vs);
		}
	}
}

void kvm_riscv_vcpu_host_vector_save(struct kvm_cpu_context *cntx)
{
	/* No need to check host sstatus as it can be modified outside */
	if (!kvm_riscv_isa_check_host(V))
		__kvm_riscv_vector_save(cntx);
}

void kvm_riscv_vcpu_host_vector_restore(struct kvm_cpu_context *cntx,
					bool preserve_guest)
{
	if (!preserve_guest && !kvm_riscv_isa_check_host(V))
		__kvm_riscv_vector_restore(cntx);
	riscv_v_flags_set(riscv_v_flags() &
			  ~(RISCV_V_VCPU_CTX | RISCV_V_VCPU_NEED_RESTORE |
			    RISCV_V_VCPU_CSR_RESTORE));
}

bool kvm_riscv_vcpu_vector_owner_load(struct kvm_vcpu *vcpu, int cpu)
{
	struct kvm_riscv_vector_owner *owner;
	unsigned long guest_vs = vcpu->arch.guest_context.sstatus & SR_VS;
	unsigned long host_vs = task_pt_regs(current)->status & SR_VS;
	enum kvm_riscv_vector_owner_reason reason;
	bool eligible = false;

	if (!kvm_riscv_vcpu_vector_owner_enabled())
		return false;

	owner = this_cpu_ptr(&kvm_riscv_vector_owner);
	if (guest_vs == SR_VS_OFF) {
		reason = KVM_RISCV_VECTOR_OWNER_GUEST_OFF;
	} else if (host_vs != SR_VS_OFF) {
		reason = KVM_RISCV_VECTOR_OWNER_HOST_ON;
	} else if (!owner->identity) {
		reason = vcpu->arch.last_exit_cpu == cpu ?
			 KVM_RISCV_VECTOR_OWNER_EMPTY :
			 KVM_RISCV_VECTOR_OWNER_MIGRATION;
	} else if (owner->identity != (unsigned long)vcpu) {
		reason = KVM_RISCV_VECTOR_OWNER_OTHER_VCPU;
	} else if (owner->cookie != vcpu->arch.vector_owner_cookie) {
		reason = KVM_RISCV_VECTOR_OWNER_COOKIE;
	} else if (owner->generation != vcpu->arch.vector_state_generation) {
		reason = KVM_RISCV_VECTOR_OWNER_GENERATION;
	} else {
		reason = KVM_RISCV_VECTOR_OWNER_HIT;
		eligible = true;
	}

	trace_kvm_riscv_vector_owner(vcpu->vcpu_id, cpu, 0, eligible,
				     reason, host_vs, guest_vs,
				     vcpu->arch.vector_state_generation);

	/* A load consumes the cached owner; the next put publishes it. */
	owner->identity = 0;
	owner->cookie = 0;
	owner->generation = 0;
	owner->vcpu_id = 0;
	owner->guest_vs = 0;

	return eligible;
}

bool kvm_riscv_vcpu_vector_owner_put(struct kvm_vcpu *vcpu)
{
	struct kvm_riscv_vector_owner *owner;
	unsigned long guest_vs = vcpu->arch.guest_context.sstatus & SR_VS;
	unsigned long host_vs = task_pt_regs(current)->status & SR_VS;
	u32 flags = riscv_v_flags();
	enum kvm_riscv_vector_owner_reason reason;
	bool eligible;

	if (!kvm_riscv_vcpu_vector_owner_enabled())
		return false;

	owner = this_cpu_ptr(&kvm_riscv_vector_owner);
	eligible = guest_vs != SR_VS_OFF && host_vs == SR_VS_OFF &&
		   (flags & RISCV_V_VCPU_CTX) &&
		   !(flags & (RISCV_V_VCPU_NEED_RESTORE |
			      RISCV_V_VCPU_CSR_RESTORE));
	if (eligible) {
		owner->identity = (unsigned long)vcpu;
		owner->cookie = vcpu->arch.vector_owner_cookie;
		owner->generation = vcpu->arch.vector_state_generation;
		owner->vcpu_id = vcpu->vcpu_id;
		owner->guest_vs = guest_vs;
		reason = KVM_RISCV_VECTOR_OWNER_PUT_CANDIDATE;
	} else {
		owner->identity = 0;
		owner->cookie = 0;
		owner->generation = 0;
		owner->vcpu_id = 0;
		owner->guest_vs = 0;
		if (guest_vs == SR_VS_OFF)
			reason = KVM_RISCV_VECTOR_OWNER_GUEST_OFF;
		else if (host_vs != SR_VS_OFF)
			reason = KVM_RISCV_VECTOR_OWNER_HOST_ON;
		else
			reason = KVM_RISCV_VECTOR_OWNER_NOT_RESIDENT;
	}

	trace_kvm_riscv_vector_owner(vcpu->vcpu_id, smp_processor_id(), 1,
				     eligible, reason, host_vs, guest_vs,
				     vcpu->arch.vector_state_generation);

	return eligible;
}

void kvm_riscv_vcpu_vector_owner_invalidate(enum riscv_v_invalidate_reason reason)
{
	struct kvm_riscv_vector_owner *owner;
	struct kvm_vcpu *vcpu;
	enum kvm_riscv_vector_owner_reason trace_reason;
	unsigned long host_vs;
	u32 flags;

	switch (reason) {
	case RISCV_V_INVALIDATE_TASK_SAVE:
		trace_reason = KVM_RISCV_VECTOR_OWNER_TASK_SAVE;
		break;
	case RISCV_V_INVALIDATE_TASK_RESTORE:
		trace_reason = KVM_RISCV_VECTOR_OWNER_TASK_RESTORE;
		break;
	case RISCV_V_INVALIDATE_KERNEL_VECTOR:
		trace_reason = KVM_RISCV_VECTOR_OWNER_KERNEL_VECTOR;
		break;
	case RISCV_V_INVALIDATE_CPU_STATE:
		trace_reason = KVM_RISCV_VECTOR_OWNER_CPU_STATE;
		break;
	default:
		return;
	}

	preempt_disable();
	flags = riscv_v_flags();
	if (flags & RISCV_V_VCPU_CSR_RESTORE) {
		vcpu = *this_cpu_ptr(kvm_get_running_vcpus());
		if (!WARN_ON_ONCE(!vcpu)) {
			flags &= ~RISCV_V_VCPU_CSR_RESTORE;
			flags |= RISCV_V_VCPU_NEED_RESTORE;
			riscv_v_flags_set(flags);
			host_vs = task_pt_regs(current)->status & SR_VS;
			trace_kvm_riscv_vector_owner(vcpu->vcpu_id,
						     smp_processor_id(), 2, false,
					     trace_reason, host_vs,
					     vcpu->arch.guest_context.sstatus & SR_VS,
					     vcpu->arch.vector_state_generation);
		}
	}

	owner = this_cpu_ptr(&kvm_riscv_vector_owner);
	if (!owner->identity)
		goto out;

	host_vs = task_pt_regs(current)->status & SR_VS;
	trace_kvm_riscv_vector_owner(owner->vcpu_id, smp_processor_id(), 2,
				     false, trace_reason, host_vs,
				     owner->guest_vs, owner->generation);
	owner->identity = 0;
	owner->cookie = 0;
	owner->generation = 0;
	owner->vcpu_id = 0;
	owner->guest_vs = 0;

out:
	preempt_enable();
}

int kvm_riscv_vcpu_alloc_vector_context(struct kvm_vcpu *vcpu)
{
	vcpu->arch.guest_context.vector.datap = kzalloc(riscv_v_vsize, GFP_KERNEL_ACCOUNT);
	if (!vcpu->arch.guest_context.vector.datap)
		return -ENOMEM;

	vcpu->arch.host_context.vector.datap = kzalloc(riscv_v_vsize, GFP_KERNEL_ACCOUNT);
	if (!vcpu->arch.host_context.vector.datap) {
		kfree(vcpu->arch.guest_context.vector.datap);
		vcpu->arch.guest_context.vector.datap = NULL;
		return -ENOMEM;
	}

	vcpu->arch.vector_owner_cookie =
		atomic64_inc_return(&kvm_riscv_vector_owner_cookie);
	vcpu->arch.vector_state_generation = 0;

	return 0;
}

void kvm_riscv_vcpu_free_vector_context(struct kvm_vcpu *vcpu)
{
	kfree(vcpu->arch.guest_context.vector.datap);
	kfree(vcpu->arch.host_context.vector.datap);
}

void kvm_riscv_vcpu_flush_vector(void)
{
	struct kvm_vcpu *vcpu = *this_cpu_ptr(kvm_get_running_vcpus());

	/*
	 * Only reached from __riscv_flush_vector_context() when RISCV_V_VCPU_CTX is set, which
	 * always have kvm_get_running_vcpus non-NULL.
	 */
	if (WARN_ON_ONCE(!vcpu))
		return;

	kvm_riscv_vcpu_guest_vector_save(&vcpu->arch.guest_context, vcpu->arch.isa);

	if ((vcpu->arch.guest_context.sstatus & SR_VS) != SR_VS_OFF) {
		unsigned long host_vs = task_pt_regs(current)->status & SR_VS;

		riscv_v_flags_set(riscv_v_flags() | RISCV_V_VCPU_NEED_RESTORE);
		trace_kvm_riscv_vector_restore_request(vcpu->vcpu_id,
						       smp_processor_id(), 1, host_vs);
	}
}

#endif

static int kvm_riscv_vcpu_vreg_addr(struct kvm_vcpu *vcpu,
				    unsigned long reg_num,
				    size_t reg_size,
				    void **reg_addr)
{
	struct kvm_cpu_context *cntx = &vcpu->arch.guest_context;
	size_t vlenb = riscv_v_vsize / 32;

	if (reg_num < KVM_REG_RISCV_VECTOR_REG(0)) {
		if (reg_size != sizeof(unsigned long))
			return -EINVAL;
		switch (reg_num) {
		case KVM_REG_RISCV_VECTOR_CSR_REG(vstart):
			*reg_addr = &cntx->vector.vstart;
			break;
		case KVM_REG_RISCV_VECTOR_CSR_REG(vl):
			*reg_addr = &cntx->vector.vl;
			break;
		case KVM_REG_RISCV_VECTOR_CSR_REG(vtype):
			*reg_addr = &cntx->vector.vtype;
			break;
		case KVM_REG_RISCV_VECTOR_CSR_REG(vcsr):
			*reg_addr = &cntx->vector.vcsr;
			break;
		case KVM_REG_RISCV_VECTOR_CSR_REG(vlenb):
			*reg_addr = &cntx->vector.vlenb;
			break;
		case KVM_REG_RISCV_VECTOR_CSR_REG(datap):
		default:
			return -ENOENT;
		}
	} else if (reg_num <= KVM_REG_RISCV_VECTOR_REG(31)) {
		unsigned long reg_offset;

		if (reg_size != vlenb)
			return -EINVAL;
		WARN_ON(!cntx->vector.datap);
		/*
		 * The reg_num is derived from the userspace-provided ONE_REG
		 * id. Sanitize it with array_index_nospec() to prevent
		 * speculative out-of-bounds access to the vector register
		 * buffer (32 vector registers: v0..v31).
		 */
		reg_offset = array_index_nospec(
				reg_num - KVM_REG_RISCV_VECTOR_REG(0), 32);
		*reg_addr = cntx->vector.datap + reg_offset * vlenb;
	} else {
		return -ENOENT;
	}

	return 0;
}

int kvm_riscv_vcpu_get_reg_vector(struct kvm_vcpu *vcpu,
				  const struct kvm_one_reg *reg)
{
	unsigned long *isa = vcpu->arch.isa;
	unsigned long __user *uaddr =
			(unsigned long __user *)(unsigned long)reg->addr;
	unsigned long reg_num = reg->id & ~(KVM_REG_ARCH_MASK |
					    KVM_REG_SIZE_MASK |
					    KVM_REG_RISCV_VECTOR);
	size_t reg_size = KVM_REG_SIZE(reg->id);
	void *reg_addr;
	int rc;

	if (!riscv_isa_extension_available(isa, V))
		return -ENOENT;

	rc = kvm_riscv_vcpu_vreg_addr(vcpu, reg_num, reg_size, &reg_addr);
	if (rc)
		return rc;

	if (copy_to_user(uaddr, reg_addr, reg_size))
		return -EFAULT;

	return 0;
}

int kvm_riscv_vcpu_set_reg_vector(struct kvm_vcpu *vcpu,
				  const struct kvm_one_reg *reg)
{
	unsigned long *isa = vcpu->arch.isa;
	unsigned long __user *uaddr =
			(unsigned long __user *)(unsigned long)reg->addr;
	unsigned long reg_num = reg->id & ~(KVM_REG_ARCH_MASK |
					    KVM_REG_SIZE_MASK |
					    KVM_REG_RISCV_VECTOR);
	size_t reg_size = KVM_REG_SIZE(reg->id);
	void *reg_addr;
	int rc;

	if (!riscv_isa_extension_available(isa, V))
		return -ENOENT;

	if (reg_num == KVM_REG_RISCV_VECTOR_CSR_REG(vlenb)) {
		struct kvm_cpu_context *cntx = &vcpu->arch.guest_context;
		unsigned long reg_val;

		if (reg_size != sizeof(reg_val))
			return -EINVAL;
		if (copy_from_user(&reg_val, uaddr, reg_size))
			return -EFAULT;
		if (reg_val != cntx->vector.vlenb)
			return -EINVAL;

		return 0;
	}

	rc = kvm_riscv_vcpu_vreg_addr(vcpu, reg_num, reg_size, &reg_addr);
	if (rc)
		return rc;

	/*
	 * copy_from_user() can modify a prefix of the destination before it
	 * reports a fault.  Invalidate any cached hardware copy first so a
	 * failed SET_ONE_REG cannot leave newer memory hidden behind a stale
	 * per-hart owner.
	 */
	vcpu->arch.vector_state_generation++;
	if (copy_from_user(reg_addr, uaddr, reg_size))
		return -EFAULT;

	return 0;
}
