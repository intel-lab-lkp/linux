/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef __KVM_VCPU_RISCV_SBI_SSE_H
#define __KVM_VCPU_RISCV_SBI_SSE_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <asm/sbi.h>

struct kvm;
struct kvm_vcpu;
struct kvm_vcpu_sbi_return;

struct kvm_sbi_sse_events {
	struct kvm_sbi_sse_event *events;
	unsigned int count;
};

struct kvm_sbi_sse {
	struct kvm_sbi_sse_events events;
	/* Serializes global (VM-wide) event state shared between vCPUs */
	struct mutex lock;
	/* Global events are initialized by the first vcpu that runs */
	bool init;
};

/* SSE data structure per vcpu */
struct kvm_sbi_sse_context {
	/* Local events are per-vcpu */
	struct kvm_sbi_sse_events local;
	struct list_head enabled_event_list;
	/* Serializes enabled_event_list and local event state */
	struct mutex lock;
	/* Global events are shared between all vcpus */
	struct kvm_sbi_sse_events *global;
	bool masked;
};

struct kvm_sbi_sse_event_ops {
	bool (*is_supported)(void *priv, struct kvm_vcpu *vcpu);
};

#define vcpu_to_sbi_sse(vcpu) (&(vcpu)->arch.sbi_sse_context)

#if IS_ENABLED(CONFIG_RISCV_SBI_SSE)

int kvm_sbi_sse_inject_event(struct kvm_vcpu *vcpu, u32 event_id);
bool kvm_sbi_sse_inject_event_hardirq(struct kvm_vcpu *vcpu, u32 event_id);
void kvm_sbi_sse_process_pending_events(struct kvm_vcpu *vcpu);
int kvm_sbi_sse_add_event(u32 event_id, struct kvm_sbi_sse_event_ops *ops, void *priv);

#else

static inline int kvm_sbi_sse_inject_event(struct kvm_vcpu *vcpu, u32 event_id)
{
	return SBI_ERR_NOT_SUPPORTED;
}

static inline bool kvm_sbi_sse_inject_event_hardirq(struct kvm_vcpu *vcpu, u32 event_id)
{
	return false;
}

static inline void kvm_sbi_sse_process_pending_events(struct kvm_vcpu *vcpu) {}

static inline int kvm_sbi_sse_add_event(u32 event_id, struct kvm_sbi_sse_event_ops *ops, void *priv)
{
	return 0;
}

#endif /* IS_ENABLED(CONFIG_RISCV_SBI_SSE) */
#endif /* __KVM_VCPU_RISCV_SBI_SSE_H */
