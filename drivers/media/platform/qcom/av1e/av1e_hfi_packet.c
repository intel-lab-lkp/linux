// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * HFI packets.
 *
 * Every packet is a struct av1e_hfi_pkt: one hfi_header, one hfi_packet and
 * the payload. The layout is defined by the firmware and must not change.
 */

#include <linux/device.h>
#include <linux/string.h>

#include "av1e_core.h"
#include "av1e_hfi_packet.h"
#include "av1e_session.h"

#define AV1E_HFI_HEADER_SIZE		sizeof(struct av1e_hfi_header)
#define AV1E_HFI_PACKET_SIZE		sizeof(struct av1e_hfi_packet)

static int av1e_hfi_build_pkt_header(struct av1e_hfi_header *hdr, u32 size, u32 sess_id,
				     u32 *header_id, u32 num_packets)
{
	if (size < AV1E_HFI_HEADER_SIZE)
		return -EINVAL;

	memset(hdr, 0, AV1E_HFI_HEADER_SIZE);
	hdr->size = size;
	hdr->session_id = sess_id;
	hdr->header_id = (*header_id)++;
	hdr->num_packets = num_packets;

	return 0;
}

static int av1e_hfi_build_pkt_packet(struct av1e_hfi_packet *packet, u32 size, u32 type,
				     u32 flags, u32 payload_info, u32 *packet_id)
{
	if (size < AV1E_HFI_PACKET_SIZE)
		return -EINVAL;

	memset(packet, 0, AV1E_HFI_PACKET_SIZE);
	packet->size = size;
	packet->type = type;
	packet->flags = flags;
	packet->payload_info = payload_info;
	packet->port = HFI_PORT_NONE;
	packet->packet_id = (*packet_id)++;

	return 0;
}

/*
 * Build a single command or property packet with at most one u32 payload
 * into @scratch. The packet is queued with av1e_hfi_cmdq_write().
 */
int av1e_hfi_build_cmd_prop(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			    u32 cmd_prop, u32 payload, u32 sess_id)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)scratch;
	u32 pkt_size = AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE;
	u32 payload_info = HFI_PAYLOAD_NONE;
	u32 host_flags = HFI_HOST_FLAGS_NONE;
	int ret;

	if (!scratch || scratch_size < sizeof(*pkt))
		return -EINVAL;

	switch (cmd_prop) {
	case HFI_CMD_INIT:
		payload_info = HFI_PAYLOAD_U32;
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	case HFI_CMD_OPEN:
		payload_info = HFI_PAYLOAD_U32;
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	case HFI_CMD_CLOSE:
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED |
			     HFI_HOST_FLAGS_NON_DISCARDABLE;
		break;
	case HFI_CMD_DRAIN:
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED;
		break;
	case HFI_CMD_START:
	case HFI_CMD_STOP:
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED;
		break;
	case HFI_PROP_DEBUG_CONFIG:
	case HFI_PROP_DEBUG_LOG_LEVEL:
	case HFI_PROP_DX_ARCH_VERSION:
	case HFI_PROP_PROFILE:
	case HFI_PROP_LEVEL:
	case HFI_PROP_TIER:
	case HFI_PROP_RATE_CONTROL:
	case HFI_PROP_COLOR_FORMAT:
	case HFI_PROP_REQUEST_SYNC_FRAME:
	case HFI_PROP_QUALITY_MODE:
		payload_info = HFI_PAYLOAD_U32_ENUM;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	case HFI_PROP_FRAME_RATE:
		payload_info = HFI_PAYLOAD_Q16;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	case HFI_PROP_BITSTREAM_RESOLUTION:
	case HFI_PROP_QP_PACKED:
	case HFI_PROP_MIN_QP_PACKED:
	case HFI_PROP_MAX_QP_PACKED:
	case HFI_PROP_PIXEL_ASPECT_RATIO:
		payload_info = HFI_PAYLOAD_32_PACKED;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	case HFI_PROP_BUFFER_MAX_NUM_REFERENCE:
	case HFI_PROP_MAX_B_FRAMES:
	case HFI_PROP_AV1_MAX_LOOK_AHEAD_FRAMES:
	case HFI_PROP_MAX_GOP_FRAMES:
	case HFI_PROP_TOTAL_BITRATE:
	case HFI_PROP_TOTAL_PEAK_BITRATE:
	case HFI_PROP_VBV_DELAY:
	case HFI_PROP_SECURE:
		payload_info = HFI_PAYLOAD_U32;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	case HFI_PROP_CODEC_CAPS:
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED;
		break;
	case HFI_PROP_INTERFACE_VERSION:
		payload_info = HFI_PAYLOAD_U32;
		pkt->payload[0] = payload;
		pkt_size += sizeof(u32);
		break;
	default:
		return -EOPNOTSUPP;
	}

	ret = av1e_hfi_build_pkt_header(&pkt->header, pkt_size, sess_id,
					&hfi->curr_header_id, 1);
	if (ret)
		return ret;

	return av1e_hfi_build_pkt_packet(&pkt->packet, pkt_size - AV1E_HFI_HEADER_SIZE,
					 cmd_prop, host_flags, payload_info,
					 &hfi->curr_packet_id);
}

/*
 * Opens a DMA submission. Fence packets carry session id 0.
 */
int av1e_hfi_build_start_fence(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			       u32 fence_id)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)scratch;
	u32 pkt_size = AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE +
		       sizeof(struct av1e_hfi_cmd_start_active_fence);
	int ret;

	if (!scratch || scratch_size < pkt_size)
		return -EINVAL;

	ret = av1e_hfi_build_pkt_header(&pkt->header, pkt_size, 0, &hfi->curr_header_id, 1);
	if (ret)
		return ret;

	ret = av1e_hfi_build_pkt_packet(&pkt->packet, pkt_size - AV1E_HFI_HEADER_SIZE,
					HFI_CMD_START_ACTIVE_FENCE, HFI_HOST_FLAGS_NONE,
					HFI_PAYLOAD_STRUCTURE, &hfi->curr_packet_id);
	if (ret)
		return ret;

	memset(&pkt->start_fence, 0, sizeof(pkt->start_fence));
	pkt->start_fence.size = sizeof(pkt->start_fence);
	pkt->start_fence.fence_id = fence_id;
	pkt->start_fence.sync_buffer = hfi->sync_buffer.engine_addr;

	return 0;
}

/*
 * Closes a DMA submission. This is the only packet of a submission that asks
 * for the host interrupt, the FW writes fence_id and sync_id to the sync
 * buffer when everything up to here has been consumed.
 */
int av1e_hfi_build_close_fence(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			       u32 fence_id, u32 sync_id, u32 sync_flags)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)scratch;
	u32 pkt_size = AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE +
		       sizeof(struct av1e_hfi_cmd_close_active_fence);
	int ret;

	if (!scratch || scratch_size < pkt_size)
		return -EINVAL;

	ret = av1e_hfi_build_pkt_header(&pkt->header, pkt_size, 0, &hfi->curr_header_id, 1);
	if (ret)
		return ret;

	ret = av1e_hfi_build_pkt_packet(&pkt->packet, pkt_size - AV1E_HFI_HEADER_SIZE,
					HFI_CMD_CLOSE_ACTIVE_FENCE, HFI_HOST_FLAGS_INTR_REQUIRED,
					HFI_PAYLOAD_STRUCTURE, &hfi->curr_packet_id);
	if (ret)
		return ret;

	memset(&pkt->close_fence, 0, sizeof(pkt->close_fence));
	pkt->close_fence.size = sizeof(pkt->close_fence);
	pkt->close_fence.fence_id = fence_id;
	pkt->close_fence.sync_buffer = hfi->sync_buffer.engine_addr;
	pkt->close_fence.sync_id = sync_id;
	pkt->close_fence.sync_flags = sync_flags;

	return 0;
}

int av1e_hfi_build_cmd_buffer(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			      u32 buf_type, bool secure, u32 buf_addr, u32 buf_size,
			      u32 sess_id)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)scratch;
	u32 pkt_size = AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE +
		       sizeof(struct av1e_hfi_buffer);
	u32 host_flags;
	int ret;

	if (!scratch || !buf_addr || !buf_size || scratch_size < pkt_size)
		return -EINVAL;

	ret = av1e_hfi_build_pkt_header(&pkt->header, pkt_size, sess_id, &hfi->curr_header_id, 1);
	if (ret)
		return ret;

	host_flags = secure ? HFI_HOST_FLAGS_CB_SECURE_NON_PIXEL : HFI_HOST_FLAGS_NONE;
	ret = av1e_hfi_build_pkt_packet(&pkt->packet, pkt_size - AV1E_HFI_HEADER_SIZE,
					HFI_CMD_BUFFER, host_flags, HFI_PAYLOAD_STRUCTURE,
					&hfi->curr_packet_id);
	if (ret)
		return ret;

	memset(&pkt->buffer, 0, sizeof(pkt->buffer));
	pkt->buffer.type = buf_type;
	pkt->buffer.base_address = buf_addr;
	pkt->buffer.buffer_size = buf_size;
	pkt->buffer.data_size = buf_size;

	return 0;
}

/*
 * Build a packet with a multi-word payload. @payload depends on @cmd_prop:
 *
 *   HFI_PROP_LINEAR_STRIDE_SCANLINE	struct av1e_res_reqs
 *   HFI_CMD_SESSION_GET_SEQ_HEADER	struct av1e_seq_hdr
 *   HFI_CMD_SESSION_ENC_FRAME		struct av1e_enc_frame
 */
int av1e_hfi_build_multi_payload(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
				 u32 cmd_prop, const void *payload, u32 sess_id)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)scratch;
	u32 pkt_size = AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE;
	u32 host_flags = HFI_HOST_FLAGS_NONE;
	const struct av1e_res_reqs *res_req;
	const struct av1e_enc_frame *frame;
	const struct av1e_seq_hdr *seq_hdr;
	u32 payload_info;
	int ret;

	if (!scratch || !payload || scratch_size < sizeof(*pkt))
		return -EINVAL;

	switch (cmd_prop) {
	case HFI_PROP_LINEAR_STRIDE_SCANLINE:
		res_req = payload;
		pkt_size += 2 * sizeof(u32);
		payload_info = HFI_PAYLOAD_64_PACKED;
		pkt->payload[0] = (res_req->stride[1] << 16) | res_req->height[1];
		pkt->payload[1] = (res_req->stride[3] << 16) | res_req->height[3];
		break;
	case HFI_CMD_SESSION_GET_SEQ_HEADER:
		seq_hdr = payload;
		pkt_size += sizeof(pkt->seq_header);
		payload_info = HFI_PAYLOAD_STRUCTURE;
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED;
		memset(&pkt->seq_header, 0, sizeof(pkt->seq_header));
		pkt->seq_header.size = sizeof(pkt->seq_header);
		pkt->seq_header.seq_header_buffer = seq_hdr->buff.daddr;
		pkt->seq_header.seq_header_buff_size = seq_hdr->buff_size;
		pkt->seq_header.seq_header_done = seq_hdr->done_buff;
		pkt->seq_header.seq_header_done_size = seq_hdr->done_buff_size;
		break;
	case HFI_CMD_SESSION_ENC_FRAME:
		frame = payload;
		pkt_size += sizeof(pkt->enc_frame);
		payload_info = HFI_PAYLOAD_STRUCTURE;
		host_flags = HFI_HOST_FLAGS_RESPONSE_REQUIRED;
		memset(&pkt->enc_frame, 0, sizeof(pkt->enc_frame));
		pkt->enc_frame.size = sizeof(pkt->enc_frame);
		pkt->enc_frame.pts_hi = upper_32_bits(frame->timestamp);
		pkt->enc_frame.pts_lo = lower_32_bits(frame->timestamp);
		memcpy(pkt->enc_frame.input, frame->input, sizeof(frame->input));
		memcpy(pkt->enc_frame.input_offset, frame->input_offset,
		       sizeof(frame->input_offset));
		pkt->enc_frame.output_len = frame->output_len;
		pkt->enc_frame.output = frame->output;
		pkt->enc_frame.output_offset = frame->output_offset;
		pkt->enc_frame.tag = frame->tag;
		pkt->enc_frame.eos = frame->eos;
		memcpy(pkt->enc_frame.qp_packed, frame->qp_packed, sizeof(frame->qp_packed));
		pkt->enc_frame.encode_done_data_size = frame->done_buff_size;
		pkt->enc_frame.encode_done_data = frame->done_buff;
		break;
	default:
		return -EOPNOTSUPP;
	}

	ret = av1e_hfi_build_pkt_header(&pkt->header, pkt_size, sess_id, &hfi->curr_header_id, 1);
	if (ret)
		return ret;

	return av1e_hfi_build_pkt_packet(&pkt->packet, pkt_size - AV1E_HFI_HEADER_SIZE,
					 cmd_prop, host_flags, payload_info,
					 &hfi->curr_packet_id);
}

/*
 * Checks shared by the SysInit responses: no session, at least min_size and
 * at most the bytes read from the MsgQ, then the firmware flags, which are
 * separate bits.
 */
static int av1e_hfi_check_sys_resp(struct av1e_core *core, const char *name,
				   const struct av1e_hfi_pkt *pkt, u32 read_len, u32 min_size)
{
	u32 flags = pkt->packet.flags;

	if (pkt->header.session_id || pkt->header.size < min_size ||
	    pkt->header.size > read_len) {
		dev_err(core->dev, "%s resp: unexpected session_id %u / size %u (min %u read %u)\n",
			name, pkt->header.session_id, pkt->header.size, min_size, read_len);
		return -EBADMSG;
	}

	if (flags & HFI_FW_FLAGS_SYSTEM_ERROR) {
		dev_err(core->dev, "%s resp: system error\n", name);
		return -EIO;
	}

	if (!(flags & HFI_FW_FLAGS_SUCCESS)) {
		dev_err(core->dev, "%s resp: unhandled flags 0x%x\n", name, flags);
		return -EINVAL;
	}

	return 0;
}

int av1e_hfi_process_cmd_init_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
				   u32 read_len)
{
	return av1e_hfi_check_sys_resp(core, "HFI_CMD_INIT", pkt, read_len,
				       AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE);
}

int av1e_hfi_process_prop_intf_ver_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
					u32 read_len, struct av1e_intf_ver *intf_ver)
{
	int ret;

	ret = av1e_hfi_check_sys_resp(core, "HFI_PROP_INTERFACE_VERSION", pkt, read_len,
				      AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE + sizeof(u32));
	if (ret)
		return ret;

	intf_ver->engine_intf_ver = pkt->payload[0];

	/* If major version mismatches, cannot proceed. If minor, warn and proceed */
	if ((intf_ver->host_intf_ver & 0xffff0000) !=
	    (intf_ver->engine_intf_ver & 0xffff0000)) {
		dev_err(core->dev, "HFI major version mismatch host 0x%x engine 0x%x\n",
			intf_ver->host_intf_ver, intf_ver->engine_intf_ver);
		return -EPROTO;
	}
	if ((intf_ver->host_intf_ver & 0xffff) != (intf_ver->engine_intf_ver & 0xffff))
		dev_warn(core->dev, "HFI minor version mismatch host 0x%x engine 0x%x\n",
			 intf_ver->host_intf_ver, intf_ver->engine_intf_ver);

	return 0;
}

int av1e_hfi_process_prop_caps_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
				    u32 read_len, struct av1e_codec_caps *caps)
{
	u32 *payload = pkt->payload;
	int ret;

	ret = av1e_hfi_check_sys_resp(core, "HFI_PROP_CODEC_CAPS", pkt, read_len,
				      AV1E_HFI_HEADER_SIZE + AV1E_HFI_PACKET_SIZE +
				      HFI_PROP_CODEC_CAPS_RESP_PAYLOAD_SIZE * sizeof(u32));
	if (ret)
		return ret;

	if (payload[0] != HFI_CODEC_ENCODE_AV1) {
		dev_err(core->dev, "unhandled codec type %u in caps\n", payload[0]);
		return -EPROTO;
	}
	caps->codec = payload[0];

	caps->max_width = (payload[2] & 0xffff0000) >> 16;
	caps->min_width = payload[2] & 0x0000ffff;
	caps->max_height = (payload[3] & 0xffff0000) >> 16;
	caps->min_height = payload[3] & 0x0000ffff;
	dev_dbg(core->dev, "caps: fw width %u..%u height %u..%u\n",
		caps->min_width, caps->max_width, caps->min_height, caps->max_height);

	/* Not used by the driver, logged as reported (FW units, 64x64 blocks) */
	dev_dbg(core->dev, "caps: color formats 0x%x mbs/frame %u mbs/sec %u secure %u\n",
		payload[1], payload[4], payload[5], payload[6]);
	dev_dbg(core->dev, "caps: bframes %u layers %u ltr %u ctb 0x%x profile 0x%x\n",
		payload[10] & 0x07, payload[11], payload[12], payload[13],
		(payload[14] & 0xffff0000) >> 16);

	/* Q16, saturated so a large FW value cannot wrap to no limit */
	caps->max_frame_rate = min_t(u32, payload[7], U16_MAX) << 16;
	caps->max_bit_rate = payload[8];
	caps->max_peak_bit_rate = payload[9];
	caps->max_level = payload[14] & 0x0000ffff;
	dev_dbg(core->dev, "caps: fps %u bitrate %u peak %u level %u\n",
		payload[7], caps->max_bit_rate, caps->max_peak_bit_rate, caps->max_level);

	/* QP range, not reported by the FW */
	caps->min_qp = 0;
	caps->max_qp = 63;

	return 0;
}
