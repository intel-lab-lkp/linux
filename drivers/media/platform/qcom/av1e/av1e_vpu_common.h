/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_VPU_COMMON_H__
#define __AV1E_VPU_COMMON_H__

#include <linux/bits.h>
#include <linux/types.h>

struct av1e_core;

/* The firmware writes a single SFR info entry */
#define AV1E_MAX_SFR_INFO			1

struct av1e_sfr_info {
	u32 error_index;
	u32 error_type;
	u32 gpr[16];
	u32 cr1;
	u32 cr0;
	u32 ml;
	u32 mh;
	u32 er;
	u32 lr;
	u32 pc;
	u32 sr;
	u32 rev0;
	u32 rev1;
};

/*
 * Written by the firmware into the SFR buffer on an exception. The host seeds
 * the first word with the buffer size in av1e_hfi_queues_init().
 */
struct av1e_sfr_buffer_info {
	u32 signature;
	u32 num_errors;
	struct av1e_sfr_info sfr_info[AV1E_MAX_SFR_INFO];
};

/*
 * Bits returned by av1e_vpu_process_interrupt(), both can be set at once. The
 * SFR dump of an exception is deferred to the threaded handler.
 */
#define AV1E_VPU_IRQ_CMD_DONE		BIT(0)
#define AV1E_VPU_IRQ_EXCEPTION		BIT(1)

void av1e_vpu_host_int_req(struct av1e_core *core);
void av1e_vpu_init_top_regs(struct av1e_core *core);
void av1e_vpu_init_cmd_io_space(struct av1e_core *core);
int av1e_vpu_init_vpu(struct av1e_core *core);
int av1e_vpu_deinit_vpu(struct av1e_core *core);
int av1e_vpu_abort_vpu(struct av1e_core *core);
int av1e_vpu_get_vpu_info(struct av1e_core *core);
int av1e_vpu_wakeup_vpu(struct av1e_core *core);
int av1e_vpu_sleep_vpu(struct av1e_core *core);
u32 av1e_vpu_process_interrupt(struct av1e_core *core);
void av1e_vpu_handle_sfr(struct av1e_core *core);
void av1e_vpu_dump_status(struct av1e_core *core);
int av1e_vpu_power_on(struct av1e_core *core);
void av1e_vpu_power_off(struct av1e_core *core, bool reset);

#endif
