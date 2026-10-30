/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM virtio_balloon

#if !defined(_TRACE_VIRTIO_BALLOON_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_VIRTIO_BALLOON_H

#include <linux/tracepoint.h>

/*
 * All page counts reported by these events are in balloon page units, i.e.
 * the 4K units the virtio balloon device operates on.  Divide by
 * VIRTIO_BALLOON_PAGES_PER_PAGE to obtain the number of guest pages.
 */

TRACE_EVENT(virtio_balloon_config_change,

	TP_PROTO(unsigned long target, unsigned long num_pages, long delta),

	TP_ARGS(target, num_pages, delta),

	TP_STRUCT__entry(
		__field(unsigned long, target)
		__field(unsigned long, num_pages)
		__field(long, delta)
	),

	TP_fast_assign(
		__entry->target = target;
		__entry->num_pages = num_pages;
		__entry->delta = delta;
	),

	TP_printk("target=%lu num_pages=%lu delta=%ld",
		  __entry->target, __entry->num_pages, __entry->delta)
);

TRACE_EVENT(virtio_balloon_inflate,

	TP_PROTO(unsigned long requested, unsigned long inflated,
		 unsigned long num_pages),

	TP_ARGS(requested, inflated, num_pages),

	TP_STRUCT__entry(
		__field(unsigned long, requested)
		__field(unsigned long, inflated)
		__field(unsigned long, num_pages)
	),

	TP_fast_assign(
		__entry->requested = requested;
		__entry->inflated = inflated;
		__entry->num_pages = num_pages;
	),

	TP_printk("requested=%lu inflated=%lu num_pages=%lu",
		  __entry->requested, __entry->inflated, __entry->num_pages)
);

TRACE_EVENT(virtio_balloon_deflate,

	TP_PROTO(unsigned long requested, unsigned long deflated,
		 unsigned long num_pages),

	TP_ARGS(requested, deflated, num_pages),

	TP_STRUCT__entry(
		__field(unsigned long, requested)
		__field(unsigned long, deflated)
		__field(unsigned long, num_pages)
	),

	TP_fast_assign(
		__entry->requested = requested;
		__entry->deflated = deflated;
		__entry->num_pages = num_pages;
	),

	TP_printk("requested=%lu deflated=%lu num_pages=%lu",
		  __entry->requested, __entry->deflated, __entry->num_pages)
);

TRACE_EVENT(virtio_balloon_host_ack,

	TP_PROTO(unsigned int num_pfns, const char *vq_name, s64 latency_ns),

	TP_ARGS(num_pfns, vq_name, latency_ns),

	TP_STRUCT__entry(
		__field(unsigned int, num_pfns)
		__string(vq_name, vq_name)
		__field(s64, latency_ns)
	),

	TP_fast_assign(
		__entry->num_pfns = num_pfns;
		__assign_str(vq_name);
		__entry->latency_ns = latency_ns;
	),

	TP_printk("vq=%s num_pfns=%u latency=%lldns",
		  __get_str(vq_name), __entry->num_pfns, __entry->latency_ns)
);

TRACE_EVENT(virtio_balloon_free_page_hint,

	/*
	 * outstanding_blocks is the number of hint blocks still owned by the
	 * balloon (handed to the host but not yet reclaimed via a DONE/STOP
	 * command) at the end of the reporting round.  A high value means the
	 * host did not fully drain the round.
	 */
	TP_PROTO(u32 cmd_id, unsigned long outstanding_blocks),

	TP_ARGS(cmd_id, outstanding_blocks),

	TP_STRUCT__entry(
		__field(u32, cmd_id)
		__field(unsigned long, outstanding_blocks)
	),

	TP_fast_assign(
		__entry->cmd_id = cmd_id;
		__entry->outstanding_blocks = outstanding_blocks;
	),

	TP_printk("cmd_id=%u outstanding_blocks=%lu",
		  __entry->cmd_id, __entry->outstanding_blocks)
);

TRACE_EVENT(virtio_balloon_migrate,

	TP_PROTO(unsigned long old_pfn, unsigned long new_pfn, long ret),

	TP_ARGS(old_pfn, new_pfn, ret),

	TP_STRUCT__entry(
		__field(unsigned long, old_pfn)
		__field(unsigned long, new_pfn)
		__field(long, ret)
	),

	TP_fast_assign(
		__entry->old_pfn = old_pfn;
		__entry->new_pfn = new_pfn;
		__entry->ret = ret;
	),

	TP_printk("old_pfn=0x%lx new_pfn=0x%lx ret=%ld",
		  __entry->old_pfn, __entry->new_pfn, __entry->ret)
);

#endif /* _TRACE_VIRTIO_BALLOON_H */

/* This part must be outside protection */
#include <trace/define_trace.h>
