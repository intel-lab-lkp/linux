/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022 SiFive
 *
 * Authors:
 *     Vincent Chen <vincent.chen@sifive.com>
 *     Greentime Hu <greentime.hu@sifive.com>
 */

#ifndef __KVM_VCPU_RISCV_VECTOR_H
#define __KVM_VCPU_RISCV_VECTOR_H

#include <linux/types.h>
#include <asm/vector.h>

#ifdef CONFIG_RISCV_ISA_V
#include <asm/kvm_host.h>

static __always_inline void __kvm_riscv_vector_save(struct kvm_cpu_context *context)
{
	__riscv_v_vstate_save(&context->vector, context->vector.datap);
}

static __always_inline void __kvm_riscv_vector_restore(struct kvm_cpu_context *context)
{
	__riscv_v_vstate_restore(&context->vector, context->vector.datap);
}

static __always_inline void __kvm_riscv_vector_restore_csrs(struct kvm_cpu_context *context)
{
	riscv_v_enable();
	__vstate_csr_restore(&context->vector);
	riscv_v_disable();
}

void kvm_riscv_vcpu_vector_reset(struct kvm_vcpu *vcpu);
void kvm_riscv_vcpu_guest_vector_save(struct kvm_cpu_context *cntx,
				      unsigned long *isa);
void kvm_riscv_vcpu_guest_vector_restore(struct kvm_cpu_context *cntx,
					 unsigned long *isa, bool csr_only);
void kvm_riscv_vcpu_host_vector_save(struct kvm_cpu_context *cntx);
void kvm_riscv_vcpu_host_vector_restore(struct kvm_cpu_context *cntx,
					bool preserve_guest);
int kvm_riscv_vcpu_alloc_vector_context(struct kvm_vcpu *vcpu);
void kvm_riscv_vcpu_free_vector_context(struct kvm_vcpu *vcpu);
void kvm_riscv_register_vctx_callback(void (*func)(void));
void kvm_riscv_unregister_vctx_callback(void);
bool kvm_riscv_vcpu_vector_owner_enabled(void);
bool kvm_riscv_vcpu_vector_owner_load(struct kvm_vcpu *vcpu, int cpu);
bool kvm_riscv_vcpu_vector_owner_put(struct kvm_vcpu *vcpu);
void kvm_riscv_vcpu_vector_owner_invalidate(enum riscv_v_invalidate_reason reason);
void kvm_riscv_vcpu_flush_vector(void);

static inline void kvm_riscv_v_init(void)
{
	if (has_vector()) {
		kvm_riscv_register_vctx_callback(&kvm_riscv_vcpu_flush_vector);
		if (kvm_riscv_vcpu_vector_owner_enabled())
			kvm_riscv_register_vctx_invalidate(&kvm_riscv_vcpu_vector_owner_invalidate);
	}
}

static inline void kvm_riscv_v_exit(void)
{
	if (has_vector()) {
		if (kvm_riscv_vcpu_vector_owner_enabled())
			kvm_riscv_unregister_vctx_invalidate();
		kvm_riscv_unregister_vctx_callback();
	}
}

#else

struct kvm_cpu_context;

static __always_inline void __kvm_riscv_vector_restore(struct kvm_cpu_context *context)
{
}

static inline void __kvm_riscv_vector_restore_csrs(struct kvm_cpu_context *context)
{
}

static inline void kvm_riscv_vcpu_vector_reset(struct kvm_vcpu *vcpu)
{
}

static inline void kvm_riscv_vcpu_guest_vector_save(struct kvm_cpu_context *cntx,
						    unsigned long *isa)
{
}

static inline void kvm_riscv_vcpu_guest_vector_restore(struct kvm_cpu_context *cntx,
					       unsigned long *isa, bool csr_only)
{
}

static inline void kvm_riscv_vcpu_host_vector_save(struct kvm_cpu_context *cntx)
{
}

static inline void
kvm_riscv_vcpu_host_vector_restore(struct kvm_cpu_context *cntx, bool preserve_guest)
{
}

static inline int kvm_riscv_vcpu_alloc_vector_context(struct kvm_vcpu *vcpu)
{
	return 0;
}

static inline void kvm_riscv_vcpu_free_vector_context(struct kvm_vcpu *vcpu)
{
}

static inline bool kvm_riscv_vcpu_vector_owner_enabled(void)
{
	return false;
}

static inline bool kvm_riscv_vcpu_vector_owner_load(struct kvm_vcpu *vcpu, int cpu)
{
	return false;
}

static inline bool kvm_riscv_vcpu_vector_owner_put(struct kvm_vcpu *vcpu)
{
	return false;
}

static inline void kvm_riscv_vcpu_vector_owner_invalidate(enum riscv_v_invalidate_reason reason)
{
}

static inline void kvm_riscv_v_init(void)
{
}

static inline void kvm_riscv_v_exit(void)
{
}
#endif

int kvm_riscv_vcpu_get_reg_vector(struct kvm_vcpu *vcpu,
				  const struct kvm_one_reg *reg);
int kvm_riscv_vcpu_set_reg_vector(struct kvm_vcpu *vcpu,
				  const struct kvm_one_reg *reg);
#endif
