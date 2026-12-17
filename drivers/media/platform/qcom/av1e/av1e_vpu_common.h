/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_VPU_COMMON_H__
#define __AV1E_VPU_COMMON_H__

#include <linux/types.h>

struct av1e_core;

void av1e_vpu_init_top_regs(struct av1e_core *core);
int av1e_vpu_power_on(struct av1e_core *core);
void av1e_vpu_power_off(struct av1e_core *core);

#endif
