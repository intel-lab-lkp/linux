/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_FIRMWARE_H__
#define __AV1E_FIRMWARE_H__

struct av1e_core;
struct firmware;

int av1e_fw_init(struct av1e_core *core);
void av1e_fw_deinit(struct av1e_core *core);
int av1e_fw_request(struct av1e_core *core, const struct firmware **fw);
int av1e_fw_load(struct av1e_core *core, const struct firmware *fw);
int av1e_fw_unload(struct av1e_core *core);
int av1e_fw_warmboot(struct av1e_core *core);

#endif
