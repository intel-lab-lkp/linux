/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM ring_buffer

#if !defined(_TRACE_RING_BUFFER_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_RING_BUFFER_H

#include <linux/tracepoint.h>

struct ring_buffer_per_cpu;

DECLARE_TRACE(rb_head_page_set,
	      TP_PROTO(struct ring_buffer_per_cpu *cpu_buffer,
		       int old_flag, int new_flag,
		       unsigned long committing, bool interrupted),
	      TP_ARGS(cpu_buffer, old_flag, new_flag, committing, interrupted));

#endif /* _TRACE_RING_BUFFER_H */

/* This part must be outside protection */
#include <trace/define_trace.h>
