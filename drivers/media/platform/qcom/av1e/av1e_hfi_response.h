/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_HFI_RESPONSE_H__
#define __AV1E_HFI_RESPONSE_H__

#include <linux/interrupt.h>

struct av1e_core;

int av1e_hfi_handle_sys_init_resp(struct av1e_core *core);
int av1e_hfi_process_dbg_queue(struct av1e_core *core);
void av1e_hfi_process_msg_queue(struct av1e_core *core);
irqreturn_t av1e_hfi_isr(int irq, void *data);
irqreturn_t av1e_hfi_isr_handler(int irq, void *data);

#endif
