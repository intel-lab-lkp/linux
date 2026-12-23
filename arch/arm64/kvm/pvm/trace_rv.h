/* SPDX-License-Identifier: GPL-2.0 */
#if !defined(_TRACE_RV_ARM64_KVM_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_RV_ARM64_KVM_H

#include <linux/tracepoint.h>

#include "rv_timer.h"

#undef TRACE_SYSTEM
#define TRACE_SYSTEM kvm

TRACE_EVENT(kvm_rv_timer_put_state,
	TP_PROTO(struct rv_timer_context *ctx),
	TP_ARGS(ctx),

	TP_STRUCT__entry(
		__field(unsigned long, ctl)
		__field(unsigned long long, cval)
		__field(unsigned long, vcpu_id)
	),

	TP_fast_assign(
		__entry->ctl			= rv_timer_get_ctl(ctx);
		__entry->cval			= rv_timer_get_cval(ctx);
		__entry->vcpu_id		= ctx->vcpu->vcpu_id;
	),

	TP_printk("   CTL: %#08lx CVAL: %#16llx vcpu: %lu",
		  __entry->ctl,
		  __entry->cval,
		  __entry->vcpu_id)
);

TRACE_EVENT(kvm_rv_timer_load_state,
	TP_PROTO(struct rv_timer_context *ctx),
	TP_ARGS(ctx),

	TP_STRUCT__entry(
		__field(unsigned long, ctl)
		__field(unsigned long long, cval)
		__field(unsigned long, vcpu_id)
	),

	TP_fast_assign(
		__entry->ctl			= rv_timer_get_ctl(ctx);
		__entry->cval			= rv_timer_get_cval(ctx);
		__entry->vcpu_id		= ctx->vcpu->vcpu_id;
	),

	TP_printk("CTL: %#08lx CVAL: %#16llx vcpu: %lu",
		  __entry->ctl,
		  __entry->cval,
		  __entry->vcpu_id)
);

TRACE_EVENT(kvm_rv_timer_hrtimer_expire,
	TP_PROTO(unsigned long vcpu_id, bool background),
	TP_ARGS(vcpu_id, background),

	TP_STRUCT__entry(
		__field(unsigned long, vcpu_id)
		__field(bool, background)
	),

	TP_fast_assign(
		__entry->vcpu_id		= vcpu_id;
		__entry->background	= background;
	),

	TP_printk("vcpu: %lu, background: %d",
		  __entry->vcpu_id, __entry->background)
);

TRACE_EVENT(kvm_rv_timer_emulate,
	TP_PROTO(struct rv_timer_context *ctx, bool should_fire),
	TP_ARGS(ctx, should_fire),

	TP_STRUCT__entry(
		__field(unsigned long, vcpu_id)
		__field(bool, should_fire)
	),

	TP_fast_assign(
		__entry->vcpu_id		= ctx->vcpu->vcpu_id;
		__entry->should_fire		= should_fire;
	),

	TP_printk("vcpu: %lu (should_fire: %d)",
		  __entry->vcpu_id, __entry->should_fire)
);

#endif /* _TRACE_RV_ARM64_KVM_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ./pvm
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE trace_rv

/* This part must be outside protection */
#include <trace/define_trace.h>
