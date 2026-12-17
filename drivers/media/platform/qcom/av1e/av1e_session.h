/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_SESSION_H__
#define __AV1E_SESSION_H__

#include <linux/types.h>

struct av1e_core;

/* Input buffer requirements, plane order is Y meta, Y, UV meta, UV */
struct av1e_res_reqs {
	u32 stride[4];
	u32 height[4];
	u32 size[4];
};

struct av1e_session_prop {
	u32 input_width;
	u32 input_height;
};

/*
 * struct av1e_session - one FW encode session
 */
struct av1e_session {
	struct av1e_session_prop prop;
	struct av1e_res_reqs yuv_req;
	u32 bits_buff_size;
};

int av1e_calc_buffer_reqs(struct av1e_session_prop *p, struct av1e_res_reqs *r,
			  u32 *bits_size);

void av1e_session_process_fence(struct av1e_core *core);

#endif
