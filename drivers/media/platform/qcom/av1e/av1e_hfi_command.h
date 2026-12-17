/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_HFI_COMMAND_H__
#define __AV1E_HFI_COMMAND_H__

#include <linux/types.h>

struct av1e_core;

int av1e_hfi_send_cmd_prop(struct av1e_core *core, u32 cmd_prop, u32 payload, u32 sess_id);
int av1e_hfi_send_multi_payload(struct av1e_core *core, u32 cmd_prop, const void *payload,
				u32 sess_id);
int av1e_hfi_send_cmd_buffer(struct av1e_core *core, u32 buf_type, bool secure, u32 buf_addr,
			     u32 buf_size, u32 sess_id);
int av1e_hfi_send_start_fence(struct av1e_core *core, u32 fence_id);
int av1e_hfi_send_close_fence(struct av1e_core *core, u32 fence_id, u32 sync_id, u32 sync_flags);
int av1e_hfi_send_sys_init(struct av1e_core *core);
int av1e_hfi_send_dbg_msg_level(struct av1e_core *core);
int av1e_hfi_send_dbg_config(struct av1e_core *core, u32 dbg_config);

#endif
