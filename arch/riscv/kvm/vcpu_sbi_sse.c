// SPDX-License-Identifier: GPL-2.0

#include <linux/errno.h>
#include <linux/err.h>
#include <linux/kvm_host.h>
#include <asm/csr.h>
#include <asm/sbi.h>
#include <asm/kvm_nacl.h>
#include <asm/kvm_vcpu_pmu.h>
#include <asm/kvm_vcpu_sbi.h>
#include <asm/kvm_vcpu_sbi_sse.h>

#define EVENT_IS_GLOBAL(__event_id)	(((__event_id) & SBI_SSE_EVENT_GLOBAL) ? 1 : 0)
#define SBI_SSE_ATTR_STATUS_PENDING_BIT	BIT(SBI_SSE_ATTR_STATUS_PENDING_OFFSET)

static bool sse_event_is_global(struct kvm_sbi_sse_event *event);

struct sbi_sse_entry_state {
	unsigned long pc;
	unsigned long arg;
};

struct sbi_sse_interrupted_state {
	unsigned long sepc;
	unsigned long flags;
	unsigned long a6;
	unsigned long a7;
};

struct kvm_sbi_sse_event {
	struct kvm_sbi_sse_event_desc *desc;
	unsigned long state;
	unsigned long pending;
	unsigned long prio;
	unsigned long config;
	unsigned long hartid;
	bool supported;
	struct sbi_sse_entry_state entry;
	struct sbi_sse_interrupted_state interrupted;
	struct list_head node;
};

/*
 * Per-vCPU lock serializing the vCPU enabled_event_list and the state of
 * its local events. Hot paths (e.g. PMU overflow events delivered as local
 * SSE events) only take this lock.
 */
DEFINE_GUARD(sse_ctx, struct kvm_sbi_sse_context *,
	     mutex_lock(&_T->lock),
	     mutex_unlock(&_T->lock))

/*
 * VM-wide lock serializing the state of global events, which are shared
 * between all vCPUs and can migrate from one vCPU enabled list to another.
 * Lock ordering when both locks are taken: VM sse lock -> per-vCPU lock.
 */
DEFINE_GUARD(sse_events, struct kvm_sbi_sse *,
	     mutex_lock(&_T->lock),
	     mutex_unlock(&_T->lock))

static struct mutex *sse_event_lock(struct kvm_vcpu *vcpu,
				    struct kvm_sbi_sse_event *event)
{
	if (sse_event_is_global(event))
		return &vcpu->kvm->arch.sse.lock;

	return &vcpu_to_sbi_sse(vcpu)->lock;
}

struct kvm_sbi_sse_event_desc {
	struct list_head node;
	u32 event_id;
	struct kvm_sbi_sse_event_ops *ops;
	void *priv;
};

enum event_desc_type {
	EVENT_DESC_LOCAL,
	EVENT_DESC_GLOBAL,
	EVENT_DESC_COUNT,
};

static DEFINE_MUTEX(event_descs_lock);

struct sse_event_desc_list {
	int count;
	struct list_head list;
};

static struct sse_event_desc_list event_descs[EVENT_DESC_COUNT] = {
	{
		.count = 0,
		.list = LIST_HEAD_INIT(event_descs[0].list)
	},
	{
		.count = 0,
		.list = LIST_HEAD_INIT(event_descs[1].list)
	},
};

/*
 * This array is used to distinguish between standard event and platform
 * events in order to return SBI_ERR_NOT_SUPPORTED for them.
 */
static const u32 standard_events[] = {
	SBI_SSE_EVENT_LOCAL_HIGH_PRIO_RAS,
	SBI_SSE_EVENT_LOCAL_DOUBLE_TRAP,
	SBI_SSE_EVENT_GLOBAL_HIGH_PRIO_RAS,
	SBI_SSE_EVENT_LOCAL_PMU_OVERFLOW,
	SBI_SSE_EVENT_LOCAL_LOW_PRIO_RAS,
	SBI_SSE_EVENT_GLOBAL_LOW_PRIO_RAS,
	SBI_SSE_EVENT_LOCAL_SOFTWARE_INJECTED,
	SBI_SSE_EVENT_GLOBAL_SOFTWARE_INJECTED,
};

static bool sse_is_standard_event(u32 event_id)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(standard_events); i++) {
		if (event_id == standard_events[i])
			return true;
	}

	return false;
}

static u32 sse_event_id(struct kvm_sbi_sse_event *event)
{
	return event->desc->event_id;
}

static bool sse_event_is_global(struct kvm_sbi_sse_event *event)
{
	return EVENT_IS_GLOBAL(sse_event_id(event));
}

/* Must be called with the target vCPU lock held */
static void kvm_sbi_sse_event_insert_ordered(struct kvm_vcpu *vcpu,
					     struct kvm_sbi_sse_event *event)
{
	struct kvm_sbi_sse_event *tmp;
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	/* 0 is the highest priority */
	list_for_each_entry(tmp, &ctx->enabled_event_list, node) {
		if (event->prio < tmp->prio)
			break;
		if (event->prio == tmp->prio &&
		    sse_event_id(event) < sse_event_id(tmp))
			break;
	}
	list_add_tail(&event->node, &tmp->node);
}

static struct kvm_sbi_sse_event *
kvm_sbi_sse_event_get(struct kvm_vcpu *vcpu, u32 event_id)
{
	int i;
	struct kvm_sbi_sse_events *events;
	struct kvm_sbi_sse_event *event;
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	if (EVENT_IS_GLOBAL(event_id))
		events = ctx->global;
	else
		events = &ctx->local;

	for (i = 0; i < events->count; i++) {
		event = &events->events[i];
		if (sse_event_id(event) != event_id)
			continue;

		if (!event->supported)
			return ERR_PTR(SBI_ERR_NOT_SUPPORTED);

		return event;
	}

	if (sse_is_standard_event(event_id))
		return ERR_PTR(SBI_ERR_NOT_SUPPORTED);

	return ERR_PTR(SBI_ERR_INVALID_PARAM);
}

static int kvm_sbi_sse_event_register(struct kvm_sbi_sse_event *event,
				      unsigned long handler_entry_pc,
				      unsigned long handler_entry_arg)
{
	if (event->state != SBI_SSE_STATE_UNUSED)
		return SBI_ERR_INVALID_STATE;

	if (handler_entry_pc & 0x1)
		return SBI_ERR_INVALID_PARAM;

	event->state = SBI_SSE_STATE_REGISTERED;
	event->entry.arg = handler_entry_arg;
	event->entry.pc = handler_entry_pc;

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_register(struct kvm_vcpu *vcpu, u32 event_id,
				unsigned long handler_entry_pc,
				unsigned long handler_entry_arg)
{
	struct kvm_sbi_sse_event *event;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	scoped_guard(mutex, sse_event_lock(vcpu, event)) {
		return kvm_sbi_sse_event_register(event, handler_entry_pc,
						handler_entry_arg);
	}
}

static void kvm_sbi_sse_event_reset(struct kvm_sbi_sse_event *event)
{
	WRITE_ONCE(event->state, SBI_SSE_STATE_UNUSED);
	WRITE_ONCE(event->pending, 0);

	event->prio = 0;
	event->config = 0;
	event->entry.pc = 0;
	event->entry.arg = 0;
	event->interrupted.sepc = 0;
	event->interrupted.flags = 0;
	event->interrupted.a6 = 0;
	event->interrupted.a7 = 0;
}

static int kvm_sbi_sse_event_unregister(struct kvm_vcpu *vcpu,
					struct kvm_sbi_sse_event *event)
{
	if (event->state != SBI_SSE_STATE_REGISTERED)
		return SBI_ERR_INVALID_STATE;

	kvm_sbi_sse_event_reset(event);

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_unregister(struct kvm_vcpu *vcpu, u32 event_id)
{
	struct kvm_sbi_sse_event *event;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	scoped_guard(mutex, sse_event_lock(vcpu, event)) {
		return kvm_sbi_sse_event_unregister(vcpu, event);
	}
}

/* Request SSE event injection on @vcpu and kick it to process the request */
static void sse_event_request_inject(struct kvm_vcpu *vcpu)
{
	kvm_make_request(KVM_REQ_SSE_EVENT_INJECT, vcpu);
	kvm_vcpu_kick(vcpu);
}

/* Must be called with the target vCPU lock held (and the VM lock for global events) */
static int kvm_sbi_sse_event_enable(struct kvm_vcpu *target_vcpu,
				    struct kvm_sbi_sse_event *event)
{
	if (event->state != SBI_SSE_STATE_REGISTERED)
		return SBI_ERR_INVALID_STATE;

	event->state = SBI_SSE_STATE_ENABLED;
	kvm_sbi_sse_event_insert_ordered(target_vcpu, event);

	if (event->pending)
		sse_event_request_inject(target_vcpu);

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_enable(struct kvm_vcpu *vcpu, u32 event_id)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);
	struct kvm_vcpu *target_vcpu = vcpu;
	struct kvm_sbi_sse_event *event;
	int ret;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	if (sse_event_is_global(event)) {
		scoped_guard(sse_events, &vcpu->kvm->arch.sse) {
			target_vcpu = kvm_get_vcpu_by_id(vcpu->kvm, event->hartid);
			if (!target_vcpu) {
				target_vcpu = vcpu;
				event->hartid = vcpu->vcpu_id;
			}
			scoped_guard(sse_ctx, vcpu_to_sbi_sse(target_vcpu)) {
				ret = kvm_sbi_sse_event_enable(target_vcpu, event);
			}
		}
	} else {
		scoped_guard(sse_ctx, ctx) {
			ret = kvm_sbi_sse_event_enable(vcpu, event);
		}
	}

	return ret;
}

static int kvm_sbi_sse_event_disable(struct kvm_sbi_sse_event *event)
{
	if (event->state != SBI_SSE_STATE_ENABLED)
		return SBI_ERR_INVALID_STATE;

	list_del(&event->node);
	event->state = SBI_SSE_STATE_REGISTERED;

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_disable(struct kvm_vcpu *vcpu, u32 event_id)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);
	struct kvm_vcpu *target_vcpu = vcpu;
	struct kvm_sbi_sse_event *event;
	int ret;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	if (sse_event_is_global(event)) {
		scoped_guard(sse_events, &vcpu->kvm->arch.sse) {
			target_vcpu = kvm_get_vcpu_by_id(vcpu->kvm, event->hartid);
			if (!target_vcpu)
				target_vcpu = vcpu;
			scoped_guard(sse_ctx, vcpu_to_sbi_sse(target_vcpu)) {
				ret = kvm_sbi_sse_event_disable(event);
			}
		}
	} else {
		scoped_guard(sse_ctx, ctx) {
			ret = kvm_sbi_sse_event_disable(event);
		}
	}

	return ret;
}

static void kvm_sbi_sse_event_resume(struct kvm_vcpu *vcpu,
				     struct kvm_sbi_sse_event *event)
{
	struct kvm_cpu_context *cp = &vcpu->arch.guest_context;
	struct kvm_vcpu_csr *csr = &vcpu->arch.guest_csr;
	unsigned long vsstatus = ncsr_read(CSR_VSSTATUS);

	cp->sstatus &= ~SR_SPP;
	if (vsstatus & SR_SPP)
		cp->sstatus |= SR_SPP;

	if (riscv_isa_extension_available(vcpu->arch.isa, ZICFILP)) {
		cp->sstatus &= ~SR_SPELP;
		if (vsstatus & SR_SPELP)
			cp->sstatus |= SR_SPELP;
	}

	vsstatus &= ~SR_SIE;
	if (vsstatus & SR_SPIE)
		vsstatus |= SR_SIE;

#define check_resume_flag(_flag) \
	do { \
		vsstatus &= ~SR_##_flag; \
		if (event->interrupted.flags & \
		    SBI_SSE_ATTR_INTERRUPTED_FLAGS_SSTATUS_##_flag) \
			vsstatus |= SR_##_flag; \
	} while (0)

	check_resume_flag(SPIE);
	check_resume_flag(SPP);
	check_resume_flag(SPELP);
	check_resume_flag(SDT);

	csr->vsstatus = vsstatus;
	ncsr_write(CSR_VSSTATUS, vsstatus);

	cp->sepc = ncsr_read(CSR_VSEPC);
	csr->vsepc = event->interrupted.sepc;
	ncsr_write(CSR_VSEPC, event->interrupted.sepc);

	cp->a7 = event->interrupted.a7;
	cp->a6 = event->interrupted.a6;
}

static int kvm_sbi_sse_event_complete(struct kvm_vcpu *vcpu,
				      struct kvm_sbi_sse_event *event,
				      struct kvm_vcpu_sbi_return *retdata)
{
	if (event->state != SBI_SSE_STATE_RUNNING)
		return SBI_ERR_INVALID_STATE;

	if (event->hartid != vcpu->vcpu_id)
		return SBI_ERR_INVALID_PARAM;

	event->state = SBI_SSE_STATE_ENABLED;
	if (event->config == SBI_SSE_ATTR_CONFIG_ONESHOT)
		kvm_sbi_sse_event_disable(event);

	kvm_sbi_sse_event_resume(vcpu, event);
	retdata->skip_regs_update = true;

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_complete(struct kvm_vcpu *vcpu,
				struct kvm_vcpu_sbi_return *retdata)
{
	int ret = SBI_SUCCESS;
	struct kvm_sbi_sse_event *event = NULL;
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	scoped_guard(sse_events, &vcpu->kvm->arch.sse) {
		scoped_guard(sse_ctx, ctx) {
			list_for_each_entry(event, &ctx->enabled_event_list, node) {
				if (event->state == SBI_SSE_STATE_RUNNING) {
					ret = kvm_sbi_sse_event_complete(vcpu, event, retdata);
					break;
				}
			}
		}
	}

	kvm_make_request(KVM_REQ_SSE_EVENT_INJECT, vcpu);

	return ret;
}

static unsigned long kvm_sbi_sse_interrupted_flags(unsigned long vsstatus)
{
	unsigned long flags = 0;

#define check_save_flag(_flag) \
	do { \
		if (vsstatus & SR_##_flag) \
			flags |= SBI_SSE_ATTR_INTERRUPTED_FLAGS_SSTATUS_##_flag; \
	} while (0)

	check_save_flag(SPIE);
	check_save_flag(SPP);
	check_save_flag(SPELP);
	check_save_flag(SDT);

	return flags;
}

static void kvm_sbi_sse_inject(struct kvm_vcpu *vcpu,
			       struct kvm_sbi_sse_event *event)
{
	struct kvm_cpu_context *cp = &vcpu->arch.guest_context;
	struct kvm_vcpu_csr *csr = &vcpu->arch.guest_csr;
	unsigned long vsstatus = ncsr_read(CSR_VSSTATUS);

	WRITE_ONCE(event->pending, 0);
	WRITE_ONCE(event->state, SBI_SSE_STATE_RUNNING);

	event->interrupted.a6 = cp->a6;
	event->interrupted.a7 = cp->a7;
	event->interrupted.flags = kvm_sbi_sse_interrupted_flags(vsstatus);
	event->interrupted.sepc = ncsr_read(CSR_VSEPC);
	vsstatus &= ~(SR_SPP | SR_SPIE);
	if (cp->sstatus & SR_SPP)
		vsstatus |= SR_SPP;
	if (vsstatus & SR_SIE)
		vsstatus |= SR_SPIE;

	vsstatus &= ~SR_SIE;

	if (riscv_isa_extension_available(vcpu->arch.isa, ZICFILP)) {
		vsstatus &= ~SR_SPELP;
		vsstatus |= cp->sstatus & SR_SPELP;
		cp->sstatus &= ~SR_SPELP;
	}

	csr->vsstatus = vsstatus;
	csr->vsepc = cp->sepc;
	ncsr_write(CSR_VSSTATUS, vsstatus);
	ncsr_write(CSR_VSEPC, cp->sepc);

	/* Setup entry context */
	cp->a6 = vcpu->vcpu_id;
	cp->a7 = event->entry.arg;
	cp->sepc = event->entry.pc;

	/* Return to VS-mode */
	cp->sstatus |= SR_SPP;
}

static bool kvm_sbi_sse_hart_id_valid(struct kvm *kvm,
				      unsigned long hart_id)
{
	struct kvm_vcpu *vcpu;

	if (hart_id >= KVM_MAX_VCPU_IDS)
		return false;

	vcpu = kvm_get_vcpu_by_id(kvm, hart_id);
	if (!vcpu)
		return false;

	return !kvm_riscv_vcpu_stopped(vcpu);
}

static void kvm_sbi_sse_event_set_pending(struct kvm_vcpu *vcpu,
					  struct kvm_sbi_sse_event *event)
{
	event->pending = 1;
	sse_event_request_inject(vcpu);
}

static int kvm_sbi_sse_inject_event_to_hart(struct kvm_vcpu *vcpu,
					    u32 event_id,
					    unsigned long hartid,
					    struct kvm_vcpu_sbi_return *retdata)
{
	struct kvm_sbi_sse_context *ctx;
	struct kvm_sbi_sse_event *event;

	/* Request to inject a local event on another CPU */
	if (!EVENT_IS_GLOBAL(event_id) && hartid != vcpu->vcpu_id)
		vcpu = kvm_get_vcpu_by_id(vcpu->kvm, hartid);

	ctx = vcpu_to_sbi_sse(vcpu);

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	if (sse_event_is_global(event)) {
		/* In case of global event, provided hart_id is ignored */
		scoped_guard(sse_events, &vcpu->kvm->arch.sse) {
			if (event->state == SBI_SSE_STATE_UNUSED)
				return SBI_ERR_INVALID_STATE;

			hartid = event->hartid;
			vcpu = kvm_get_vcpu_by_id(vcpu->kvm, hartid);
			if (!vcpu)
				return SBI_ERR_FAILURE;

			kvm_sbi_sse_event_set_pending(vcpu, event);
		}
	} else {
		scoped_guard(sse_ctx, ctx) {
			if (event->state == SBI_SSE_STATE_UNUSED)
				return SBI_ERR_INVALID_STATE;

			kvm_sbi_sse_event_set_pending(vcpu, event);
		}
	}

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_inject_from_ecall(struct kvm_vcpu *vcpu, u32 event_id,
					 unsigned long hart_id,
					 struct kvm_vcpu_sbi_return *retdata)
{
	if (!EVENT_IS_GLOBAL(event_id) &&
	    !kvm_sbi_sse_hart_id_valid(vcpu->kvm, hart_id))
		return SBI_ERR_INVALID_PARAM;

	return kvm_sbi_sse_inject_event_to_hart(vcpu, event_id, hart_id, retdata);
}

int kvm_sbi_sse_inject_event(struct kvm_vcpu *vcpu, u32 event_id)
{
	int ret;
	/* We don't really care about return value here */
	struct kvm_vcpu_sbi_return out;

	ret = kvm_sbi_sse_inject_event_to_hart(vcpu, event_id, vcpu->vcpu_id, &out);

	return sbi_err_map_linux_errno(ret);
}

bool kvm_sbi_sse_inject_event_hardirq(struct kvm_vcpu *vcpu, u32 event_id)
{
	struct kvm_sbi_sse_event *event;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event) || sse_event_is_global(event))
		return false;

	if (READ_ONCE(event->state) < SBI_SSE_STATE_ENABLED)
		return false;

	WRITE_ONCE(event->pending, 1);
	sse_event_request_inject(vcpu);

	return true;
}

static int sbi_sse_event_access_attr_buf(struct kvm_vcpu *vcpu, gpa_t ga,
					 size_t size, bool read, u8 *attrs)
{
	unsigned long hva;
	bool writable;
	int ret;

	hva = kvm_vcpu_gfn_to_hva_prot(vcpu, ga >> PAGE_SHIFT, &writable);
	if (kvm_is_error_hva(hva))
		return SBI_ERR_INVALID_ADDRESS;

	if (read) {
		ret = kvm_vcpu_read_guest(vcpu, ga, attrs, size);
		if (ret)
			return SBI_ERR_INVALID_ADDRESS;
	} else {
		if (!writable)
			return SBI_ERR_INVALID_ADDRESS;

		ret = kvm_vcpu_write_guest(vcpu, ga, attrs, size);
		if (ret)
			return SBI_ERR_INVALID_ADDRESS;
	}

	return SBI_SUCCESS;
}

static int sbi_sse_event_access_attr(struct kvm_vcpu *vcpu,
				     u32 attr_count, unsigned long phys_lo,
				     unsigned long phys_hi, bool read,
				     u8 *attrs)
{
	gpa_t ga = phys_lo;
	size_t size = attr_count * sizeof(unsigned long);

	if (!IS_ENABLED(CONFIG_64BIT))
		ga |= (gpa_t)phys_hi << 32;

	return sbi_sse_event_access_attr_buf(vcpu, ga, size, read, (u8 *)attrs);
}

static int sbi_sse_attr_check(u32 base_attr_id, u32 attr_count,
			      unsigned long phys_lo)
{
	const unsigned int align = __riscv_xlen >> 3;
	u64 end_id = (u64)base_attr_id + (attr_count - 1);

	if (attr_count == 0)
		return SBI_ERR_INVALID_PARAM;

	if (end_id >= SBI_SSE_ATTR_MAX)
		return SBI_ERR_BAD_RANGE;

	if (!IS_ALIGNED(phys_lo, align))
		return SBI_ERR_INVALID_ADDRESS;

	return 0;
}

static int sbi_sse_read_attrs(struct kvm_vcpu *vcpu,
			      struct kvm_sbi_sse_event *event, u32 base_attr_id,
			      u32 attr_count, unsigned long phys_lo,
			      unsigned long phys_hi)
{
	u32 attr, attr_id;
	unsigned long attrs_buf[SBI_SSE_ATTR_MAX] = {0};

	for (attr = 0; attr < attr_count; attr++) {
		attr_id = base_attr_id + attr;
		switch (attr_id) {
		case SBI_SSE_ATTR_STATUS:
			attrs_buf[attr] = event->state |
					  (event->pending << SBI_SSE_ATTR_STATUS_PENDING_OFFSET) |
					  BIT(SBI_SSE_ATTR_STATUS_INJECT_OFFSET);
			break;
		case SBI_SSE_ATTR_PRIO:
			attrs_buf[attr] = event->prio;
			break;
		case SBI_SSE_ATTR_CONFIG:
			attrs_buf[attr] = event->config;
			break;
		case SBI_SSE_ATTR_PREFERRED_HART:
			attrs_buf[attr] = event->hartid;
			break;
		case SBI_SSE_ATTR_ENTRY_PC:
			attrs_buf[attr] = event->entry.pc;
			break;
		case SBI_SSE_ATTR_ENTRY_ARG:
			attrs_buf[attr] = event->entry.arg;
			break;
		case SBI_SSE_ATTR_INTERRUPTED_SEPC:
			attrs_buf[attr] = event->interrupted.sepc;
			break;
		case SBI_SSE_ATTR_INTERRUPTED_FLAGS:
			attrs_buf[attr] = event->interrupted.flags;
			break;
		case SBI_SSE_ATTR_INTERRUPTED_A6:
			attrs_buf[attr] = event->interrupted.a6;
			break;
		case SBI_SSE_ATTR_INTERRUPTED_A7:
			attrs_buf[attr] = event->interrupted.a7;
			break;
		}
	}

	return sbi_sse_event_access_attr(vcpu, attr_count, phys_lo, phys_hi,
					 false, (u8 *)attrs_buf);
}

static int kvm_sbi_sse_read_attrs(struct kvm_vcpu *vcpu, u32 event_id,
				  u32 base_attr_id, u32 attr_count,
				  unsigned long phys_lo, unsigned long phys_hi)
{
	int ret;
	struct kvm_sbi_sse_event *event;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	scoped_guard(mutex, sse_event_lock(vcpu, event)) {
		ret = sbi_sse_attr_check(base_attr_id, attr_count, phys_lo);
		if (ret)
			return ret;

		return sbi_sse_read_attrs(vcpu, event, base_attr_id, attr_count,
					  phys_lo, phys_hi);
	}
}

static int sbi_sse_attr_write_check(struct kvm_vcpu *vcpu,
				    struct kvm_sbi_sse_event *event,
				    u32 attr, unsigned long val)
{
	switch (attr) {
	case SBI_SSE_ATTR_CONFIG:
		if (event->state >= SBI_SSE_STATE_ENABLED)
			return SBI_ERR_INVALID_STATE;

		if (val & ~SBI_SSE_ATTR_CONFIG_ONESHOT)
			return SBI_ERR_INVALID_PARAM;

		return SBI_SUCCESS;
	case SBI_SSE_ATTR_PRIO:
		if (event->state >= SBI_SSE_STATE_ENABLED)
			return SBI_ERR_INVALID_STATE;

#if __riscv_xlen > 32
		if (val != (u32)val)
			return SBI_ERR_INVALID_PARAM;
#endif
		return SBI_SUCCESS;
	case SBI_SSE_ATTR_PREFERRED_HART:
		if (event->state >= SBI_SSE_STATE_ENABLED)
			return SBI_ERR_INVALID_STATE;

		if (!sse_event_is_global(event))
			return SBI_ERR_DENIED;

		if (!kvm_sbi_sse_hart_id_valid(vcpu->kvm, val))
			return SBI_ERR_INVALID_PARAM;

		return SBI_SUCCESS;
	case SBI_SSE_ATTR_INTERRUPTED_FLAGS:
		if (val & ~(SBI_SSE_ATTR_INTERRUPTED_FLAGS_SSTATUS_SPP |
			    SBI_SSE_ATTR_INTERRUPTED_FLAGS_SSTATUS_SPIE |
			    SBI_SSE_ATTR_INTERRUPTED_FLAGS_SSTATUS_SPELP |
			    SBI_SSE_ATTR_INTERRUPTED_FLAGS_SSTATUS_SDT))
			return SBI_ERR_INVALID_PARAM;
		fallthrough;
	case SBI_SSE_ATTR_INTERRUPTED_SEPC:
	case SBI_SSE_ATTR_INTERRUPTED_A6:
	case SBI_SSE_ATTR_INTERRUPTED_A7:
		if (event->state != SBI_SSE_STATE_RUNNING)
			return SBI_ERR_INVALID_STATE;

		if (vcpu->vcpu_id != event->hartid)
			return SBI_ERR_INVALID_PARAM;

		return SBI_SUCCESS;
	default:
		return SBI_ERR_DENIED;
	}

	return SBI_SUCCESS;
}

static int sbi_sse_attr_write(struct kvm_vcpu *vcpu,
			      struct kvm_sbi_sse_event *event,
			      u32 attr, unsigned long val)
{
	switch (attr) {
	case SBI_SSE_ATTR_PRIO:
		event->prio = (u32)val;
		break;
	case SBI_SSE_ATTR_CONFIG:
		event->config = val;
		break;
	case SBI_SSE_ATTR_PREFERRED_HART:
		event->hartid = val;
		break;
	case SBI_SSE_ATTR_INTERRUPTED_SEPC:
		event->interrupted.sepc = val;
		break;
	case SBI_SSE_ATTR_INTERRUPTED_FLAGS:
		event->interrupted.flags = val;
		break;
	case SBI_SSE_ATTR_INTERRUPTED_A6:
		event->interrupted.a6 = val;
		break;
	case SBI_SSE_ATTR_INTERRUPTED_A7:
		event->interrupted.a7 = val;
		break;
	}

	return SBI_SUCCESS;
}

static int sbi_sse_write_attrs(struct kvm_vcpu *vcpu,
			       struct kvm_sbi_sse_event *event,
			       u32 base_attr_id, u32 attr_count,
			       unsigned long phys_lo, unsigned long phys_hi)
{
	unsigned long attrs_buf[SBI_SSE_ATTR_MAX] = {0};
	int ret;
	u32 i;

	ret = sbi_sse_event_access_attr(vcpu, attr_count, phys_lo, phys_hi,
					true, (u8 *)attrs_buf);
	if (ret)
		return ret;

	for (i = 0; i < attr_count; i++) {
		ret = sbi_sse_attr_write_check(vcpu, event, base_attr_id + i, attrs_buf[i]);
		if (ret)
			return ret;
	}

	for (i = 0; i < attr_count; i++) {
		ret = sbi_sse_attr_write(vcpu, event, base_attr_id + i, attrs_buf[i]);
		if (ret)
			return ret;
	}

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_write_attrs(struct kvm_vcpu *vcpu, u32 event_id,
				   u32 base_attr_id, u32 attr_count,
				   unsigned long phys_lo,
				   unsigned long phys_hi)
{
	struct kvm_sbi_sse_event *event;
	int ret;

	event = kvm_sbi_sse_event_get(vcpu, event_id);
	if (IS_ERR(event))
		return PTR_ERR(event);

	scoped_guard(mutex, sse_event_lock(vcpu, event)) {
		ret = sbi_sse_attr_check(base_attr_id, attr_count, phys_lo);
		if (ret)
			return ret;

		return sbi_sse_write_attrs(vcpu, event, base_attr_id, attr_count,
					  phys_lo, phys_hi);
	}
}

static bool kvm_sbi_sse_event_is_ready(struct kvm_sbi_sse_event *event)
{
	return event->pending && event->state == SBI_SSE_STATE_ENABLED;
}

static bool kvm_sbi_sse_event_check_inject(struct kvm_vcpu *vcpu,
					   struct kvm_sbi_sse_event *event)
{
	/*
	 * List of event is ordered by priority, stop at first running
	 * event since all other events after this one are of lower
	 * priority. This means an event of higher priority is already
	 * running.
	 */
	if (event->state == SBI_SSE_STATE_RUNNING)
		return true;

	if (kvm_sbi_sse_event_is_ready(event)) {
		kvm_sbi_sse_inject(vcpu, event);
		return true;
	}

	return false;
}

static int kvm_sbi_sse_hart_unmask(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	if (!ctx->masked)
		return SBI_ERR_ALREADY_STARTED;

	ctx->masked = false;
	kvm_make_request(KVM_REQ_SSE_EVENT_INJECT, vcpu);

	return SBI_SUCCESS;
}

static int kvm_sbi_sse_hart_mask(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	if (ctx->masked)
		return SBI_ERR_ALREADY_STOPPED;

	ctx->masked = true;

	return SBI_SUCCESS;
}

void kvm_sbi_sse_process_pending_events(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);
	struct kvm_sbi_sse_event *event;

	if (ctx->masked)
		return;

	scoped_guard(sse_events, &vcpu->kvm->arch.sse) {
		scoped_guard(sse_ctx, ctx) {
			list_for_each_entry(event, &ctx->enabled_event_list, node) {
				if (kvm_sbi_sse_event_check_inject(vcpu, event))
					return;
			}
		}
	}
}

static int kvm_sbi_ext_sse_handler(struct kvm_vcpu *vcpu, struct kvm_run *run,
				   struct kvm_vcpu_sbi_return *retdata)
{
	struct kvm_cpu_context *cp = &vcpu->arch.guest_context;
	unsigned long funcid = cp->a6;
	int ret = 0;

	switch (funcid) {
	case SBI_SSE_EVENT_ATTR_READ:
		ret = kvm_sbi_sse_read_attrs(vcpu, cp->a0, cp->a1, cp->a2,
					     cp->a3, cp->a4);
		break;
	case SBI_SSE_EVENT_ATTR_WRITE:
		ret = kvm_sbi_sse_write_attrs(vcpu, cp->a0, cp->a1, cp->a2,
					      cp->a3, cp->a4);
		break;
	case SBI_SSE_EVENT_REGISTER:
		ret = kvm_sbi_sse_register(vcpu, cp->a0, cp->a1, cp->a2);
		break;
	case SBI_SSE_EVENT_UNREGISTER:
		ret = kvm_sbi_sse_unregister(vcpu, cp->a0);
		break;
	case SBI_SSE_EVENT_ENABLE:
		ret = kvm_sbi_sse_enable(vcpu, cp->a0);
		break;
	case SBI_SSE_EVENT_DISABLE:
		ret = kvm_sbi_sse_disable(vcpu, cp->a0);
		break;
	case SBI_SSE_EVENT_COMPLETE:
		ret = kvm_sbi_sse_complete(vcpu, retdata);
		break;
	case SBI_SSE_HART_UNMASK:
		ret = kvm_sbi_sse_hart_unmask(vcpu);
		break;
	case SBI_SSE_HART_MASK:
		ret = kvm_sbi_sse_hart_mask(vcpu);
		break;
	case SBI_SSE_EVENT_INJECT:
		ret = kvm_sbi_sse_inject_from_ecall(vcpu, cp->a0, cp->a1, retdata);
		break;
	default:
		ret = SBI_ERR_NOT_SUPPORTED;
	}

	retdata->err_val = ret;

	return 0;
}

/*
 * Must be called with the VM sse lock and the lock of the vcpu being
 * deinitialized held.
 */
static void sse_global_event_detach(struct kvm_vcpu *target,
				    struct kvm_sbi_sse_event *event,
				    struct list_head *detached)
{
	if (target)
		event->hartid = target->vcpu_id;

	if (event->state < SBI_SSE_STATE_ENABLED)
		return;

	if (event->state == SBI_SSE_STATE_RUNNING || !target) {
		/* A running handler cannot migrate to another vcpu */
		list_del_init(&event->node);
		kvm_sbi_sse_event_reset(event);
		return;
	}

	list_move_tail(&event->node, detached);
}

/* Must be called with the VM sse lock held */
static void sse_global_event_move(struct kvm_vcpu *target,
				  struct list_head *detached)
{
	struct kvm_sbi_sse_event *event, *tmp;

	scoped_guard(sse_ctx, vcpu_to_sbi_sse(target)) {
		list_for_each_entry_safe(event, tmp, detached, node) {
			list_del_init(&event->node);
			kvm_sbi_sse_event_insert_ordered(target, event);

			if (event->pending)
				sse_event_request_inject(target);
		}
	}
}

/*
 * Redirect global events assigned to @vcpu to the first available vcpu
 * so that they don't dangle once @vcpu is freed. @vcpu may still be
 * visible in the VM vcpu array here: kvm_destroy_vcpus() erases it only
 * after kvm_vcpu_destroy() returns. The VM lock is held throughout and
 * the two vcpu locks are taken sequentially, never nested.
 */
static void kvm_sbi_sse_redirect_global_events(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);
	struct kvm_sbi_sse *global = &vcpu->kvm->arch.sse;
	struct kvm_sbi_sse_event *event;
	struct kvm_vcpu *target = NULL, *iter;
	LIST_HEAD(detached);
	unsigned long i;
	unsigned int j;

	scoped_guard(sse_events, global) {
		if (!global->init)
			return;

		/* First available vcpu, skipping this one */
		kvm_for_each_vcpu(i, iter, vcpu->kvm) {
			if (iter == vcpu)
				continue;
			target = iter;
			break;
		}

		scoped_guard(sse_ctx, ctx) {
			for (j = 0; j < global->events.count; j++) {
				event = &global->events.events[j];

				if (event->hartid != vcpu->vcpu_id)
					continue;

				sse_global_event_detach(target, event, &detached);
			}
		}

		if (target)
			sse_global_event_move(target, &detached);
	}
}

static void kvm_sbi_sse_deinit(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	kvm_sbi_sse_redirect_global_events(vcpu);
	kfree(ctx->local.events);
}

int kvm_sbi_sse_add_event(u32 event_id, struct kvm_sbi_sse_event_ops *ops, void *priv)
{
	struct sse_event_desc_list *descs = &event_descs[EVENT_IS_GLOBAL(event_id)];
	struct kvm_sbi_sse_event_desc *desc;

	scoped_guard(mutex, &event_descs_lock) {
		list_for_each_entry(desc, &descs->list, node) {
			if (desc->event_id == event_id)
				return -EEXIST;
		}

		desc = kzalloc(sizeof(*desc), GFP_KERNEL);
		if (!desc)
			return -ENOMEM;

		descs->count++;

		desc->event_id = event_id;
		desc->ops = ops;
		desc->priv = priv;
		list_add(&desc->node, &descs->list);
	}

	return 0;
}

static void kvm_sbi_sse_events_exit(void)
{
	struct kvm_sbi_sse_event_desc *desc, *tmp;
	struct sse_event_desc_list *descs;
	int i = 0;

	scoped_guard(mutex, &event_descs_lock) {
		for (i = 0; i < EVENT_DESC_COUNT; i++) {
			descs = &event_descs[i];
			list_for_each_entry_safe(desc, tmp, &descs->list, node) {
				list_del(&desc->node);
				kfree(desc);
			}
			descs->count = 0;
		}
	}
}

static int kvm_sbi_sse_events_init(void)
{
	int ret;
	u32 default_events[] = {SBI_SSE_EVENT_LOCAL_SOFTWARE_INJECTED,
				SBI_SSE_EVENT_GLOBAL_SOFTWARE_INJECTED};

	for (int i = 0; i < ARRAY_SIZE(default_events); i++) {
		ret = kvm_sbi_sse_add_event(default_events[i], NULL, NULL);
		if (ret) {
			kvm_sbi_sse_events_exit();
			return ret;
		}
	}

	ret = kvm_riscv_pmu_sse_register_overflow_event();
	if (ret && ret != -EEXIST) {
		kvm_sbi_sse_events_exit();
		return ret;
	}

	return 0;
}

static int kvm_sbi_events_alloc(struct kvm_sbi_sse_events *event, unsigned int count)
{
	event->events = kcalloc(count, sizeof(struct kvm_sbi_sse_event), GFP_KERNEL);
	if (!event->events)
		return -ENOMEM;

	event->count = count;

	return 0;
}

static void kvm_sbi_sse_destroy_vm(struct kvm *kvm)
{
	struct kvm_sbi_sse *global = &kvm->arch.sse;

	kfree(global->events.events);
	global->init = false;
}

static int kvm_sbi_sse_init_vm(struct kvm *kvm)
{
	struct sse_event_desc_list *descs = &event_descs[EVENT_DESC_GLOBAL];
	struct kvm_sbi_sse *global = &kvm->arch.sse;

	mutex_init(&global->lock);

	scoped_guard(mutex, &event_descs_lock) {
		return kvm_sbi_events_alloc(&global->events, descs->count);
	}
}

static void kvm_sbi_sse_init_events(struct kvm_vcpu *vcpu, struct kvm_sbi_sse_event *events,
				    enum event_desc_type event_type)
{
	struct sse_event_desc_list *descs = &event_descs[event_type];
	struct kvm_sbi_sse_event_desc *desc;
	struct kvm_sbi_sse_event *event;
	int i = 0;

	list_for_each_entry(desc, &descs->list, node) {
		event = &events[i];
		event->desc = desc;
		event->hartid = vcpu->vcpu_id;
		event->supported = true;
		i++;
	}
}

static void kvm_sbi_sse_check_event_supported(struct kvm_vcpu *vcpu,
					      struct kvm_sbi_sse_event *event)
{
	if (event->desc->ops && event->desc->ops->is_supported)
		event->supported = event->desc->ops->is_supported(event->desc->priv,
								  vcpu);
}

static void kvm_sbi_sse_check_is_supported(struct kvm_vcpu *vcpu,
					   struct kvm_sbi_sse_events *events)
{
	int i;

	for (i = 0; i < events->count; i++)
		kvm_sbi_sse_check_event_supported(vcpu, &events->events[i]);
}

static void kvm_sbi_sse_post_init(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse *global = &vcpu->kvm->arch.sse;
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);

	scoped_guard(sse_ctx, ctx) {
		kvm_sbi_sse_check_is_supported(vcpu, &ctx->local);
	}

	scoped_guard(sse_events, global) {
		if (!global->init) {
			scoped_guard(mutex, &event_descs_lock) {
				kvm_sbi_sse_init_events(vcpu, global->events.events,
							EVENT_DESC_GLOBAL);
			}
			kvm_sbi_sse_check_is_supported(vcpu, &global->events);
			global->init = true;
		}
	}
}

static int kvm_sbi_sse_init(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse *global = &vcpu->kvm->arch.sse;
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);
	int ret;

	INIT_LIST_HEAD(&ctx->enabled_event_list);
	ctx->global = &global->events;
	ctx->masked = true;
	mutex_init(&ctx->lock);

	scoped_guard(mutex, &event_descs_lock) {
		ret = kvm_sbi_events_alloc(&ctx->local, event_descs[EVENT_DESC_LOCAL].count);
		if (ret)
			return ret;

		kvm_sbi_sse_init_events(vcpu, ctx->local.events, EVENT_DESC_LOCAL);
	}

	return 0;
}

static void kvm_sbi_sse_reset(struct kvm_vcpu *vcpu)
{
	struct kvm_sbi_sse_context *ctx = vcpu_to_sbi_sse(vcpu);
	struct kvm_sbi_sse *global = &vcpu->kvm->arch.sse;
	struct kvm_sbi_sse_event *event, *tmp;
	LIST_HEAD(detached_list);
	unsigned int i;

	scoped_guard(sse_events, global) {
		scoped_guard(sse_ctx, ctx) {
			/* Restore the defaults established by kvm_sbi_sse_init() */
			ctx->masked = true;
			kvm_clear_request(KVM_REQ_SSE_EVENT_INJECT, vcpu);

			/* Detach all enabled events from this vcpu list */
			list_for_each_entry_safe(event, tmp, &ctx->enabled_event_list, node)
				list_move_tail(&event->node, &detached_list);

			list_for_each_entry_safe(event, tmp, &detached_list, node) {
				list_del(&event->node);
				kvm_sbi_sse_event_reset(event);
			}

			for (i = 0; i < ctx->local.count; i++) {
				event = &ctx->local.events[i];
				kvm_sbi_sse_event_reset(event);
			}

			if (global->init) {
				for (i = 0; i < ctx->global->count; i++) {
					event = &ctx->global->events[i];

					if (event->hartid != vcpu->vcpu_id)
						continue;

					kvm_sbi_sse_event_reset(event);
				}
			}
		}
	}
}

const struct kvm_vcpu_sbi_extension vcpu_sbi_ext_sse = {
	.extid_start = SBI_EXT_SSE,
	.extid_end = SBI_EXT_SSE,
	.handler = kvm_sbi_ext_sse_handler,
	.init = kvm_sbi_sse_init,
	.deinit = kvm_sbi_sse_deinit,
	.reset = kvm_sbi_sse_reset,
	.vcpu_post_init = kvm_sbi_sse_post_init,
	.global_init = kvm_sbi_sse_events_init,
	.global_exit = kvm_sbi_sse_events_exit,
	.init_vm = kvm_sbi_sse_init_vm,
	.destroy_vm = kvm_sbi_sse_destroy_vm,
};
