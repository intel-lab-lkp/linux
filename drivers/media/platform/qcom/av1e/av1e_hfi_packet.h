/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_HFI_PACKET_H__
#define __AV1E_HFI_PACKET_H__

#include <linux/types.h>

struct av1e_hfi_data;

int av1e_hfi_build_cmd_prop(struct av1e_hfi_data *hfi, u8 *scratch, u32 scratch_size,
			    u32 cmd_prop, u32 payload, u32 sess_id);

#endif
