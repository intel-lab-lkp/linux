/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_RESOURCES_H__
#define __AV1E_RESOURCES_H__

struct av1e_core;

int av1e_set_icc_bw(struct av1e_core *core);
int av1e_unset_icc_bw(struct av1e_core *core);
int av1e_enable_power_domains(struct av1e_core *core);
void av1e_disable_power_domains(struct av1e_core *core);
int av1e_prepare_enable_clocks(struct av1e_core *core);
void av1e_disable_unprepare_clocks(struct av1e_core *core);
int av1e_reset_controller(struct av1e_core *core);
int av1e_scale_resources(struct av1e_core *core, u32 mbps);

#endif
