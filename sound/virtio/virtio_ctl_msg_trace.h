/* SPDX-License-Identifier: GPL-2.0+ */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM virtio_snd

#if !defined(_TRACE_VIRTIO_SND_CTL_MSG_H) || \
	defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_VIRTIO_SND_CTL_MSG_H

#include <linux/tracepoint.h>

#define VIRTSND_CTL_TRACE_ENQUEUE		0
#define VIRTSND_CTL_TRACE_RESPONSE		1
#define VIRTSND_CTL_TRACE_CANCEL		2
#define VIRTSND_CTL_TRACE_WAIT			3

#define VIRTSND_CTL_TRACE_OUTCOME_NONE		0
#define VIRTSND_CTL_TRACE_OUTCOME_ASYNC		1
#define VIRTSND_CTL_TRACE_OUTCOME_RESPONSE	2
#define VIRTSND_CTL_TRACE_OUTCOME_CANCEL	3
#define VIRTSND_CTL_TRACE_OUTCOME_TIMEOUT	4
#define VIRTSND_CTL_TRACE_OUTCOME_SIGNAL		5

#define VIRTSND_CTL_TRACE_VALID_OPCODE		0x01
#define VIRTSND_CTL_TRACE_VALID_STREAM_ID	0x02
#define VIRTSND_CTL_TRACE_VALID_RESULT		0x04
#define VIRTSND_CTL_TRACE_VALID_STATUS		0x08

/*
 * An ID identifies one send during this module's lifetime. Only requests sent
 * while this event is enabled receive an ID. Enabling it during an existing
 * request therefore does not produce a partial lifecycle for that request.
 *
 * A wait event describes the sender's return; response and cancel describe
 * queue ownership ending. A timeout or signal can precede a later response.
 * Invalid fields contain zero and must be interpreted using their valid flag.
 */
TRACE_EVENT(virtio_snd_ctl_msg,

	TP_PROTO(const char *device, u64 request_id, u8 phase, u8 outcome,
		 u8 flags, u32 opcode, u32 stream_id, int result,
		 u32 used_len, u32 status),

	TP_ARGS(device, request_id, phase, outcome, flags, opcode, stream_id,
		result, used_len, status),

	TP_STRUCT__entry(
		__string(device, device)
		__field(u64, request_id)
		__field(u8, phase)
		__field(u8, outcome)
		__field(bool, opcode_valid)
		__field(u32, opcode)
		__field(bool, stream_id_valid)
		__field(u32, stream_id)
		__field(int, result)
		__field(bool, result_valid)
		__field(u32, used_len)
		__field(bool, status_valid)
		__field(u32, status)
	),

	TP_fast_assign(
		__assign_str(device);
		__entry->request_id = request_id;
		__entry->phase = phase;
		__entry->outcome = outcome;
		__entry->opcode_valid = flags & VIRTSND_CTL_TRACE_VALID_OPCODE;
		__entry->opcode = opcode;
		__entry->stream_id_valid =
			flags & VIRTSND_CTL_TRACE_VALID_STREAM_ID;
		__entry->stream_id = stream_id;
		__entry->result = result;
		__entry->result_valid = flags & VIRTSND_CTL_TRACE_VALID_RESULT;
		__entry->used_len = used_len;
		__entry->status_valid = flags & VIRTSND_CTL_TRACE_VALID_STATUS;
		__entry->status = status;
	),

	TP_printk("device=%s id=%llu phase=%s outcome=%s opcode_valid=%d opcode=0x%08x stream_id_valid=%d stream_id=%u result_valid=%d result=%d used_len=%u status_valid=%d status=0x%08x",
		  __get_str(device),
		  (unsigned long long)__entry->request_id,
		  __print_symbolic(__entry->phase,
				   { VIRTSND_CTL_TRACE_ENQUEUE, "enqueue" },
				   { VIRTSND_CTL_TRACE_RESPONSE, "response" },
				   { VIRTSND_CTL_TRACE_CANCEL, "cancel" },
				   { VIRTSND_CTL_TRACE_WAIT, "wait" }),
		  __print_symbolic(__entry->outcome,
				   { VIRTSND_CTL_TRACE_OUTCOME_NONE, "none" },
				   { VIRTSND_CTL_TRACE_OUTCOME_ASYNC, "async" },
				   { VIRTSND_CTL_TRACE_OUTCOME_RESPONSE, "response" },
				   { VIRTSND_CTL_TRACE_OUTCOME_CANCEL, "cancel" },
				   { VIRTSND_CTL_TRACE_OUTCOME_TIMEOUT, "timeout" },
				   { VIRTSND_CTL_TRACE_OUTCOME_SIGNAL, "signal" }),
		  __entry->opcode_valid, __entry->opcode,
		  __entry->stream_id_valid, __entry->stream_id,
		  __entry->result_valid, __entry->result, __entry->used_len,
		  __entry->status_valid, __entry->status)
);

#endif /* _TRACE_VIRTIO_SND_CTL_MSG_H */

/* This part must be outside protection */
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE virtio_ctl_msg_trace
#include <trace/define_trace.h>
