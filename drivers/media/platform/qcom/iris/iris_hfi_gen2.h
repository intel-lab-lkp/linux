/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#ifndef __IRIS_HFI_GEN2_H__
#define __IRIS_HFI_GEN2_H__

#include "iris_instance.h"

struct iris_core;

#define to_iris_inst_hfi_gen2(ptr) \
	container_of(ptr, struct iris_inst_hfi_gen2, inst)

/**
 * struct iris_inst_hfi_gen2 - holds per video instance parameters for hfi_gen2
 *
 * @inst: pointer to iris_instance structure
 * @packet: HFI packet
 * @ipsc_properties_set: boolean to set ipsc properties to fw
 * @opsc_properties_set: boolean to set opsc properties to fw
 * @hfi_frame_info: structure of frame info
 * @src_subcr_params: subscription params to fw on input port
 * @dst_subcr_params: subscription params to fw on output port
 * @stopping: a port stop is in progress, the firmware is returning its buffers
 * @src_change_pending: a resolution change waits for the firmware to end the old sequence
 * @retired_dpbs: DPBs returned by the firmware that it may still read as references
 */
struct iris_inst_hfi_gen2 {
	struct iris_inst		inst;
	struct iris_hfi_header		*packet;
	bool				ipsc_properties_set;
	bool				opsc_properties_set;
	struct iris_hfi_frame_info	hfi_frame_info;
	struct hfi_subscription_params	src_subcr_params;
	struct hfi_subscription_params	dst_subcr_params;
	bool				stopping;
	bool				src_change_pending;
	struct list_head		retired_dpbs;
};

void iris_hfi_gen2_sys_ops_init(struct iris_core *core);
void iris_hfi_gen2_free_retired_dpbs(struct iris_inst *inst);
void iris_hfi_gen2_response_handler(struct iris_core *core);

#endif
