/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_HFI_PACKET_H__
#define __AV1E_HFI_PACKET_H__

#include <linux/types.h>

struct av1e_core;
struct av1e_codec_caps;
struct av1e_hfi_data;
struct av1e_hfi_pkt;
struct av1e_intf_ver;

int av1e_hfi_build_cmd_prop(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			    u32 cmd_prop, u32 payload, u32 sess_id);
int av1e_hfi_build_start_fence(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			       u32 fence_id);
int av1e_hfi_build_close_fence(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			       u32 fence_id, u32 sync_id, u32 sync_flags);
int av1e_hfi_build_cmd_buffer(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			      u32 buf_type, bool secure, u32 buf_addr, u32 buf_size,
			      u32 sess_id);
int av1e_hfi_build_multi_payload(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
				 u32 cmd_prop, const void *payload, u32 sess_id);
int av1e_hfi_process_cmd_init_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
				   u32 read_len);
int av1e_hfi_process_prop_intf_ver_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
					u32 read_len, struct av1e_intf_ver *intf_ver);
int av1e_hfi_process_prop_caps_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
				    u32 read_len, struct av1e_codec_caps *caps);

#endif
