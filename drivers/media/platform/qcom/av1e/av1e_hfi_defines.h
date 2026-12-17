/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * AV1E HFI (host firmware interface) definitions.
 *
 * These are the firmware interface: every value and structure layout must
 * stay bit-exact with the firmware. Names follow the firmware interface
 * definitions; structures get an av1e_ prefix.
 */

#ifndef __AV1E_HFI_DEFINES_H__
#define __AV1E_HFI_DEFINES_H__

#include <linux/bits.h>
#include <linux/types.h>

#define HFI_INTERFACE_MAJOR_VERSION			3
#define HFI_INTERFACE_MINOR_VERSION			0

/* HFI_FW_FLAGS_* (hfi_packet.flags, firmware to host) */
#define HFI_FW_FLAGS_NONE				0x00000000
#define HFI_FW_FLAGS_SUCCESS				0x00000001
#define HFI_FW_FLAGS_INFORMATION			0x00000002
#define HFI_FW_FLAGS_SESSION_ERROR			0x00000004
#define HFI_FW_FLAGS_SYSTEM_ERROR			0x00000008

/* HFI_HOST_FLAGS_* (hfi_packet.flags, host to firmware) */
#define HFI_HOST_FLAGS_NONE				0x00000000
#define HFI_HOST_FLAGS_INTR_REQUIRED			0x00000001
#define HFI_HOST_FLAGS_RESPONSE_REQUIRED		0x00000002
#define HFI_HOST_FLAGS_NON_DISCARDABLE			0x00000004
#define HFI_HOST_FLAGS_GET_PROPERTY			0x00000008
#define HFI_HOST_FLAGS_CB_NON_SECURE			0x00000010
#define HFI_HOST_FLAGS_CB_SECURE_PIXEL			0x00000020
#define HFI_HOST_FLAGS_CB_SECURE_BITSTREAM		0x00000040
#define HFI_HOST_FLAGS_CB_SECURE_NON_PIXEL		0x00000080
#define HFI_HOST_FLAGS_CB_NON_SECURE_PIXEL		0x00000100

/* HFI_PAYLOAD_* (hfi_packet.payload_info) */
#define HFI_PAYLOAD_NONE				0x0
#define HFI_PAYLOAD_U32					0x1
#define HFI_PAYLOAD_S32					0x2
#define HFI_PAYLOAD_U64					0x3
#define HFI_PAYLOAD_S64					0x4
#define HFI_PAYLOAD_STRUCTURE				0x5
#define HFI_PAYLOAD_BLOB				0x6
#define HFI_PAYLOAD_STRING				0x7
#define HFI_PAYLOAD_Q16					0x8
#define HFI_PAYLOAD_U32_ENUM				0x9
#define HFI_PAYLOAD_32_PACKED				0xa
#define HFI_PAYLOAD_U32_ARRAY				0xb
#define HFI_PAYLOAD_S32_ARRAY				0xc
#define HFI_PAYLOAD_64_PACKED				0xd

/* HFI_PORT_* (ports are not used) */
#define HFI_PORT_NONE					0x00000000
#define HFI_PORT_BITSTREAM				0x00000001
#define HFI_PORT_RAW					0x00000002

/* HFI_BUFFER_* (hfi_buffer.type) */
#define HFI_BUFFER_BITSTREAM				0x00000001
#define HFI_BUFFER_RAW					0x00000002
#define HFI_BUFFER_METADATA				0x00000003
#define HFI_BUFFER_SUBCACHE				0x00000004
#define HFI_BUFFER_DPB					0x00000006
#define HFI_BUFFER_BIN					0x00000007
#define HFI_BUFFER_LINE					0x00000008
#define HFI_BUFFER_ARP					0x00000009
#define HFI_BUFFER_COMV					0x0000000a
#define HFI_BUFFER_NON_COMV				0x0000000b
#define HFI_BUFFER_PERSIST				0x0000000c
#define HFI_BUFFER_VPSS					0x0000000d
#define HFI_BUFFER_SOURCE				0x0000000e
#define HFI_BUFFER_DESTINATION				0x0000000f
#define HFI_BUFFER_MISR					0x00000010

#define HFI_CMD_BEGIN					0x01000000
#define HFI_CMD_INIT					0x01000001
#define HFI_CMD_OPEN					0x01000003
#define HFI_CMD_CLOSE					0x01000004
#define HFI_CMD_START					0x01000005
#define HFI_CMD_STOP					0x01000006
#define HFI_CMD_DRAIN					0x01000007
#define HFI_CMD_BUFFER					0x01000009
#define HFI_CMD_END					0x01ffffff

/* HFI_VIDEO_ARCH_* (HFI_CMD_INIT payload) */
#define HFI_VIDEO_ARCH_LX				0x1
#define HFI_VIDEO_ARCH_DX				0x2

#define HFI_PROP_DEBUG_CONFIG				0x0300000a
#define HFI_DEBUG_CONFIG_DEFAULT			0x00000000
#define HFI_DEBUG_CONFIG_CLRDBGQ			0x00000001
#define HFI_DEBUG_CONFIG_WFI				0x00000002
#define HFI_DEBUG_CONFIG_ARM9WD				0x00000004

#define HFI_PROP_DEBUG_LOG_LEVEL			0x0300000b
#define HFI_DEBUG_LOG_NONE				0x00000000
#define HFI_DEBUG_LOG_ERROR				0x00000001
#define HFI_DEBUG_LOG_FATAL				0x00000002
#define HFI_DEBUG_LOG_PERF				0x00000004
#define HFI_DEBUG_LOG_HIGH				0x00000008
#define HFI_DEBUG_LOG_MEDIUM				0x00000010
#define HFI_DEBUG_LOG_LOW				0x00000020

#define HFI_CODEC_DECODE_AVC				1
#define HFI_CODEC_ENCODE_AVC				2
#define HFI_CODEC_DECODE_HEVC				3
#define HFI_CODEC_ENCODE_HEVC				4
#define HFI_CODEC_DECODE_VP9				5
#define HFI_CODEC_DECODE_MPEG2				6
#define HFI_CODEC_DECODE_AV1				7
#define HFI_CODEC_ENCODE_AV1				8

/* HFI_COLOR_FMT_* (HFI_PROP_COLOR_FORMAT, caps bitmask) */
#define HFI_COLOR_FMT_OPAQUE				0
#define HFI_COLOR_FMT_NV12				1
#define HFI_COLOR_FMT_NV12_UBWC				2
#define HFI_COLOR_FMT_P010				3
#define HFI_COLOR_FMT_TP10_UBWC				4
#define HFI_COLOR_FMT_RGBA8888				5
#define HFI_COLOR_FMT_RGBA8888_UBWC			6
#define HFI_COLOR_FMT_NV21				7

#define HFI_PROP_COLOR_FORMAT				0x03000101
#define HFI_PROP_SECURE					0x03000102
#define HFI_PROP_BITSTREAM_RESOLUTION			0x03000103
#define HFI_BITSTREAM_RESOLUTION_WIDTH			GENMASK(31, 16)
#define HFI_BITSTREAM_RESOLUTION_HEIGHT			GENMASK(15, 0)
#define HFI_PROP_LINEAR_STRIDE_SCANLINE			0x03000104
#define HFI_PROP_PROFILE				0x03000107
#define HFI_AV1_PROFILE_MAIN				0
#define HFI_AV1_PROFILE_HIGH				1
#define HFI_AV1_PROFILE_PROF				2
#define HFI_PROP_LEVEL					0x03000108
#define HFI_AV1_LEVEL_2_0				0
#define HFI_AV1_LEVEL_7_3				23
#define HFI_AV1_LEVEL_MAX				31
#define HFI_PROP_TIER					0x03000109
#define HFI_AV1_TIER_MAIN				0
#define HFI_AV1_TIER_HIGH				1
#define HFI_PROP_FRAME_RATE				0x0300010c
#define HFI_PROP_BUFFER_MAX_NUM_REFERENCE		0x03000126
#define HFI_PROP_RATE_CONTROL				0x0300012a
#define HFI_RC_VBR_CFR					0x00000000
#define HFI_RC_CBR_CFR					0x00000001
#define HFI_RC_CQ					0x00000002
#define HFI_RC_OFF					0x00000003
#define HFI_RC_CBR_VFR					0x00000004
#define HFI_RC_LOSSLESS					0x00000005
#define HFI_PROP_QP_PACKED				0x0300012e
#define HFI_QP_PACKED_I					GENMASK(7, 0)
#define HFI_QP_PACKED_P					GENMASK(15, 8)
#define HFI_QP_PACKED_B					GENMASK(23, 16)
#define HFI_QP_PACKED_ENABLE				GENMASK(27, 24)
#define HFI_QP_PACKED_LAYERS				GENMASK(31, 28)
#define HFI_PROP_MIN_QP_PACKED				0x0300012f
#define HFI_PROP_MAX_QP_PACKED				0x03000130
#define HFI_PROP_TOTAL_BITRATE				0x0300013b
#define HFI_PROP_REQUEST_SYNC_FRAME			0x03000145
#define HFI_SYNC_FRAME_REQUEST_WITHOUT_SEQ_HDR		0x00000001
#define HFI_SYNC_FRAME_REQUEST_WITH_PREFIX_SEQ_HDR	0x00000002
#define HFI_PROP_MAX_GOP_FRAMES				0x03000146
#define HFI_PROP_MAX_B_FRAMES				0x03000147
#define HFI_PROP_QUALITY_MODE				0x03000148
#define HFI_MODE_MAX_QUALITY				0x1
#define HFI_MODE_POWER_SAVE				0x2
#define HFI_PROP_VBV_DELAY				0x03000176
#define HFI_PROP_TOTAL_PEAK_BITRATE			0x0300017c
#define HFI_PROP_AV1_MAX_LOOK_AHEAD_FRAMES		0x03000186
#define HFI_PROP_PIXEL_ASPECT_RATIO			0x030001a0

#define HFI_PROP_DX_ARCH_VERSION			0x06000001
#define HFI_DX_ARCH_VERSION_DX11			1
#define HFI_DX_ARCH_VERSION_DX12			2
#define HFI_PROP_INTERFACE_VERSION			0x06000002
#define HFI_PROP_CODEC_CAPS				0x06000003
#define HFI_PROP_CODEC_CAPS_RESP_PAYLOAD_SIZE		15

#define HFI_CMD_SESSION_GET_SEQ_HEADER			0x02000001
#define HFI_CMD_SESSION_ENC_FRAME			0x02000002
#define HFI_CMD_START_ACTIVE_FENCE			0x02000010
#define HFI_CMD_CLOSE_ACTIVE_FENCE			0x02000011
#define HFI_MSG_EVENT_NOTIFY_2				0x02000020

/* HFI_SYNC_BUFFER_* (u32 index into the sync buffer) */
#define HFI_SYNC_BUFFER_COMPLETED_FENCE_ID		0
#define HFI_SYNC_BUFFER_ACTIVE_FENCE_ID			1
#define HFI_SYNC_BUFFER_COMPLETED_SYNC_ID		2

#define HFI_SYNC_FLAGS_SET_COMPLETED_FENCE_ID		0x1
#define HFI_SYNC_FLAGS_NEED_PREEMPTION			0x2

#define HFI_PICTURE_TYPE_IDR				0x00000001
#define HFI_PICTURE_TYPE_P				0x00000002
#define HFI_PICTURE_TYPE_B				0x00000004
#define HFI_PICTURE_TYPE_I				0x00000008
#define HFI_PICTURE_TYPE_CRA				0x00000010
#define HFI_PICTURE_TYPE_BLA				0x00000020
#define HFI_PICTURE_TYPE_NOSHOW				0x00000040

/* struct hfi_header */
struct av1e_hfi_header {
	u32 size;
	u32 session_id;
	u32 header_id;
	u32 reserved[4];
	u32 num_packets;
};

/* struct hfi_packet */
struct av1e_hfi_packet {
	u32 size;
	u32 type;
	u32 flags;
	u32 payload_info;
	u32 port;
	u32 packet_id;
	u32 reserved[2];
};

/* struct hfi_buffer */
struct av1e_hfi_buffer {
	u32 type;
	u32 index;
	u64 base_address;
	u32 addr_offset;
	u32 buffer_size;
	u32 data_offset;
	u32 data_size;
	u64 timestamp;
	u32 flags;
	u32 reserved[5];
};

/* struct hfi_debug_header */
struct av1e_hfi_debug_header {
	u32 size;
	u32 debug_level;
	u32 reserved[2];
};

/* HFI_CMD_START_ACTIVE_FENCE_PACKET */
struct av1e_hfi_cmd_start_active_fence {
	u32 size;
	u32 fence_id;
	u32 sync_buffer;
	u32 reserved[5];
};

/* HFI_CMD_CLOSE_ACTIVE_FENCE_PACKET */
struct av1e_hfi_cmd_close_active_fence {
	u32 size;
	u32 fence_id;
	u32 sync_buffer;
	u32 sync_id;
	u32 sync_flags;
	u32 reserved[3];
};

/* HFI_CMD_SESSION_GET_SEQ_HEADER_PACKET (HFI_DX_ARCH_VERSION_DX11 layout) */
struct av1e_hfi_cmd_get_seq_header {
	u32 size;
	u32 seq_header_buff_size;
	u32 seq_header_buffer;
	u32 seq_header_done_size;
	u32 seq_header_done;
	u32 reserved[3];
};

/* HFI_CMD_SESSION_GET_SEQ_HEADER_DONE_PACKET (HFI_DX_ARCH_VERSION_DX11 layout) */
struct av1e_hfi_cmd_get_seq_header_done {
	u32 size;
	u32 packet_type;
	u32 session_id;
	u32 error_type;
	u32 seq_header_size;
	u32 seq_header;
	u32 reserved[6];
};

/* HFI_CMD_SESSION_ENCODE_FRAME_PACKET (HFI_DX_ARCH_VERSION_DX11 layout) */
struct av1e_hfi_cmd_encode_frame {
	u32 size;
	u32 pts_hi;
	u32 pts_lo;
	u32 input[4];
	u32 input_offset[4];
	u32 output_len;
	u32 output;
	u32 output_offset;
	u32 tag;
	u32 eos;
	u32 qp_packed[4];
	u32 reserved1;
	u32 encode_done_data_size;
	u32 encode_done_data;
	u32 reserved[9];
};

/* HFI_CMD_SESSION_ENCODE_FRAME_DONE_PACKET (HFI_DX_ARCH_VERSION_DX11 layout) */
struct av1e_hfi_cmd_encode_frame_done {
	u32 size;
	u32 packet_type;
	u32 session_id;
	u32 error_type;
	u32 picture_type;
	u32 output_len;
	u32 output_buffer;
	u32 start_offset;
	u32 dts_hi;
	u32 dts_lo;
	u32 pts_hi;
	u32 pts_lo;
	u32 tag;
	u32 skip_frame;
	u32 ltr_frame_info;
	u32 obu_size[42];
	u32 input_released[4];
	u32 reserved[3];
};

/* HFI_EVENT_NOTIFY_DATA */
struct av1e_hfi_event_notify {
	u32 size;
	u32 event_id;
	u32 data1;
	u32 data2;
	u32 reserved[3];
};

/*
 * A single-packet HFI message: header, packet, then the payload.
 */
struct av1e_hfi_pkt {
	struct av1e_hfi_header header;
	struct av1e_hfi_packet packet;
	union {
		u32 payload[16];
		struct av1e_hfi_cmd_start_active_fence start_fence;
		struct av1e_hfi_cmd_close_active_fence close_fence;
		struct av1e_hfi_cmd_encode_frame enc_frame;
		struct av1e_hfi_buffer buffer;
		struct av1e_hfi_cmd_get_seq_header seq_header;
		struct av1e_hfi_cmd_encode_frame_done enc_frame_done;
		struct av1e_hfi_cmd_get_seq_header_done seq_hdr_done;
		struct av1e_hfi_event_notify event_notify;
	};
};

/* Queue indexes in the queue table */
#define AV1E_IFACEQ_NUMQ				3
#define AV1E_IFACEQ_CMDQ				0
#define AV1E_IFACEQ_MSGQ				1
#define AV1E_IFACEQ_DBGQ				2

/* Queue directions */
#define AV1E_IFACEQ_HOST_TO_ENGINE			0
#define AV1E_IFACEQ_ENGINE_TO_HOST			1

#define AV1E_HFI_MAX_PKT_SIZE_PER_CMD			0x4000

#define AV1E_HFI_SYNC_BUFFER_SIZE			4096

/* Queue table header */
struct av1e_hfi_queue_table_header {
	u32 qtable_version;
	u32 qtable_size;
	u32 qtable_num_queues;
	u32 reserved[5];
};

/* Queue header */
struct av1e_hfi_queue_header {
	u32 qheader_version;
	u32 qheader_size;
	u32 qheader_qstart_addr;
	u32 qheader_q_size;
	u32 qheader_q_type;
	u32 reserved0[3];
	u32 qheader_read_idx;
	u32 reserved1[3];
	u32 qheader_write_idx;
	u32 reserved2[3];
	u32 qheader_tx_req;
	u32 reserved3[3];
	u32 qheader_rx_req;
	u32 reserved4[3];
};

/* Queue table size: table header and one header per queue */
#define AV1E_IFACEQ_TABLE_SIZE	(sizeof(struct av1e_hfi_queue_table_header) + \
				 sizeof(struct av1e_hfi_queue_header) * AV1E_IFACEQ_NUMQ)

#endif
