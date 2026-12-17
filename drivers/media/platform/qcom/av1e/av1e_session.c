// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * Encode sessions.
 *
 * The buffer requirements of the firmware are computed by
 * av1e_calc_buffer_reqs().
 */

#include <linux/align.h>
#include <linux/string.h>

#include "av1e_core.h"
#include "av1e_session.h"

/* Session buffer start alignment */
#define AV1E_BUFFER_START_ALIGN			4096

/* NV12 linear stride/height alignment */
#define AV1E_NV12_STRIDE_ALIGN			256
#define AV1E_NV12_HEIGHT_ALIGN			32
#define AV1E_NV12_SIZE_ALIGN			128

/*
 * Linear NV12 only. Fills @r (input layout) and @bits_size, with no session
 * so that the format ioctls can use it.
 */
int av1e_calc_buffer_reqs(struct av1e_session_prop *p, struct av1e_res_reqs *r,
			  u32 *bits_size)
{
	u32 y_size, uv_size;

	if (!p->input_width || !p->input_height)
		return -EINVAL;

	memset(r, 0, sizeof(*r));

	r->stride[1] = ALIGN(p->input_width, AV1E_NV12_STRIDE_ALIGN);
	r->height[1] = ALIGN((p->input_height + 1) / 2, AV1E_NV12_HEIGHT_ALIGN);
	r->size[1] = ALIGN(r->stride[1] * r->height[1], AV1E_NV12_SIZE_ALIGN);
	r->height[1] *= 2;
	r->size[1] *= 2;

	r->stride[3] = ALIGN(p->input_width, AV1E_NV12_STRIDE_ALIGN);
	r->height[3] = ALIGN((p->input_height + 1) / 2, AV1E_NV12_HEIGHT_ALIGN);
	r->height[3] = ALIGN((r->height[3] + 1) / 2, AV1E_NV12_HEIGHT_ALIGN);
	r->size[3] = ALIGN(r->stride[3] * r->height[3], AV1E_NV12_SIZE_ALIGN);
	r->height[3] *= 2;
	r->size[3] *= 2;

	y_size = r->size[1];
	uv_size = r->size[3];

	*bits_size = ALIGN((y_size + uv_size) / 2, AV1E_BUFFER_START_ALIGN);

	return 0;
}

/* Fence completion: wake the submitters that wait for space or for a fence */
void av1e_session_process_fence(struct av1e_core *core)
{
	u32 *sync = (u32 *)core->hfi.sync_buffer.kva;
	u32 fence, sync_id;

	if (!sync)
		return;

	/* Read the sync buffer after the FW interrupt that announced it */
	rmb();
	fence = READ_ONCE(sync[HFI_SYNC_BUFFER_COMPLETED_FENCE_ID]);
	sync_id = READ_ONCE(sync[HFI_SYNC_BUFFER_COMPLETED_SYNC_ID]);

	if (sync_id > core->hfi.queue_info.max_dma_queue_entries) {
		dev_err(core->dev, "invalid sync id %u\n", sync_id);
		return;
	}

	if (fence != READ_ONCE(core->completed_fence_id)) {
		dev_dbg(core->dev, "fence %u sync %u completed\n", fence, sync_id);
		WRITE_ONCE(core->completed_fence_id, fence);
		wake_up_all(&core->fence_wq);
	}
}
