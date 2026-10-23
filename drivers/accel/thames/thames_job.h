/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */
/* Copyright 2026 Texas Instruments Incorporated - https://www.ti.com/ */

#ifndef __THAMES_JOB_H__
#define __THAMES_JOB_H__

#include <drm/drm_drv.h>
#include <drm/gpu_scheduler.h>
#include <drm/thames_accel.h>

#include "thames_core.h"
#include "thames_drv.h"
#include "thames_transfers.h"

struct thames_submit_bos;

struct thames_sched_job {
	struct drm_sched_job base;

	struct thames_device *tdev;
	struct thames_file_priv *file_priv;

	struct dma_fence *inference_done_fence;
	struct dma_fence *done_fence;

	/* @seqno moves at every push; the done fence keeps the first push's. */
	u64 seqno;
	u32 ring_index;
	u64 stamps[6];
	struct list_head node;

	struct thames_job *job;

	struct thames_submit_bos *bos;

	struct kref refcount;
};

struct thames_job {
	struct kref refcount;
	struct thames_device *tdev;
	u32 handle;

	struct drm_gem_object *program;
	struct drm_gem_object *params;

	/*
	 * Taken at create: after an unbind the Job faults in its Context rather
	 * than read a binding that is gone.
	 */
	u64 program_dsp_va;
	u64 params_dsp_va;

	struct thames_transfer_table transfers;

	struct mutex lock;

	bool fault_valid;
	u32 fault_kind;
	u64 fault_registers[DRM_THAMES_FAULT_REGISTERS];
};

int thames_ioctl_job_create(struct drm_device *dev, void *data, struct drm_file *file);
int thames_ioctl_job_submit(struct drm_device *dev, void *data, struct drm_file *file);
int thames_ioctl_job_destroy(struct drm_device *dev, void *data, struct drm_file *file);
int thames_job_query_fault(struct thames_file_priv *file_priv, struct drm_thames_job_fault *fault);

void thames_job_complete(struct thames_core *core);
void thames_job_fail_submitted(struct thames_core *core);
void thames_job_release_held(struct thames_core *core);

int thames_job_init(struct thames_core *core);
int thames_job_suspend(struct thames_core *core);
void thames_job_resume(struct thames_core *core);
void thames_job_drain(struct thames_core *core);
void thames_job_fini(struct thames_core *core);
int thames_job_open(struct thames_file_priv *thames_priv);
void thames_job_close(struct thames_file_priv *thames_priv);

#endif
