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

#endif /* _TRACE_VIRTIO_BALLOON_H */

/* This part must be outside protection */
#include <trace/define_trace.h>
