/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_HFI_QUEUE_H__
#define __AV1E_HFI_QUEUE_H__

struct av1e_core;

int av1e_hfi_queues_allocate(struct av1e_core *core);
void av1e_hfi_queues_init(struct av1e_core *core);
void av1e_hfi_queues_deallocate(struct av1e_core *core);
int av1e_hfi_msgq_read(struct av1e_core *core, void *buf, u32 buf_size, u32 *read_len);
int av1e_hfi_dbgq_read(struct av1e_core *core, void *buf, u32 buf_size, u32 *read_len);
u32 av1e_hfi_cmdq_space(struct av1e_core *core);
int av1e_hfi_cmdq_write(struct av1e_core *core, const void *pkt);

#endif
