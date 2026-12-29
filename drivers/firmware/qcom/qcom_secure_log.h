/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM qcom_secure_log

#if !defined(_QCOM_SECURE_LOG_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _QCOM_SECURE_LOG_TRACE_H

#include <linux/tracepoint.h>

TRACE_EVENT_FN(qcom_log,
	TP_PROTO(const char *source, const char *line),
	TP_ARGS(source, line),
	TP_STRUCT__entry(
		__string(source, source)
		__string(line, line)
	),
	TP_fast_assign(
		__assign_str(source);
		__assign_str(line);
	),
	TP_printk("%s: %s", __get_str(source), __get_str(line)),
	qcom_log_trace_enable,
	qcom_log_trace_disable
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE qcom_secure_log

#include <trace/define_trace.h>
