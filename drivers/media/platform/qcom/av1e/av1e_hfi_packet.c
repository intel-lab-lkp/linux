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

#include <linux/string.h>

#include "av1e_core.h"
#include "av1e_hfi_packet.h"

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
