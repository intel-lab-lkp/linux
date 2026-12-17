/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_FIRMWARE_H__
#define __AV1E_FIRMWARE_H__

struct av1e_core;

int av1e_fw_init(struct av1e_core *core);
void av1e_fw_deinit(struct av1e_core *core);

#endif
