/* SPDX-License-Identifier: MIT */
/* Copyright (C) 2026 Texas Instruments Incorporated - https://www.ti.com/ */
#ifndef _THAMES_DRM_H_
#define _THAMES_DRM_H_

#include "drm.h"

#if defined(__cplusplus)
extern "C" {
#endif

/**
 * DOC: Terms
 *
 * Context: one client's address space on the DSP, a page table and the
 * buffers bound in it; a fault belongs to a Context, isolation is between
 * Contexts.
 *
 * Kernel: the compiled program a Job runs on a DSP core; never the Linux
 * kernel, which is "the kernel driver" here.
 *
 * Job: an object a client creates once and submits any number of times:
 * one Kernel with its parameters and its transfers.
 *
 * Ring: a core's queue of submitted Jobs, one entry each, run in order.
 *
 * Fence: a submitted Job's completion as the host sees it, a sequence
 * number the firmware writes and a sync object on the host.
 *
 * DRU: the Data Routing Unit, the DMA engine a Job's transfers program;
 * it addresses physical memory, not a Context.
 *
 * Dispatch: the Job type that runs a Kernel with its transfers; the only
 * type today.
 */

/**
 * DOC: IOCTL IDs
 *
 * enum drm_thames_ioctl_id - IOCTL IDs
 *
 * Place new ioctls at the end, don't re-order, don't replace or remove entries.
 *
 * These IDs are not meant to be used directly. Use the DRM_IOCTL_THAMES_xxx
 * definitions instead.
 */
enum drm_thames_ioctl_id {
	/** @DRM_THAMES_DEV_QUERY: Query the device's capabilities. */
	DRM_THAMES_DEV_QUERY,

};

/**
 * DOC: IOCTL arguments
 */

/**
 * struct drm_thames_range - A range of the Context's address space.
 */
struct drm_thames_range {
	/** @dsp_va: Start of the range. */
	__u64 dsp_va;

	/** @size: Size of the range in bytes. */
	__u64 size;
};

/**
 * enum drm_thames_dev_query_type - Query type
 *
 * Place new types at the end, don't re-order, don't remove or replace.
 */
enum drm_thames_dev_query_type {
	/** @DRM_THAMES_DEV_QUERY_CAPS: The capability query, &drm_thames_caps. */
	DRM_THAMES_DEV_QUERY_CAPS = 0,

};

/**
 * enum drm_thames_hardware_id - &drm_thames_caps.hardware_id
 */
enum drm_thames_hardware_id {
	/** @DRM_THAMES_HW_J722S_C7524: The C7524 cores of the J722S. */
	DRM_THAMES_HW_J722S_C7524 = 1,
};

/**
 * struct drm_thames_caps - The capability query
 *
 * Each window sits at one address whatever core runs the Job and reaches that
 * core's own memory.
 */
struct drm_thames_caps {
	/** @l2_size: Size in bytes of each core's L2 SRAM. */
	__u32 l2_size;

	/** @dru_channel_count: DRU channels a Job's transfers may name, from 0. */
	__u32 dru_channel_count;

	/**
	 * @dru_queue_depth: Transfers one channel queues; no channel's
	 * transfers in one transfer group may exceed it.
	 */
	__u32 dru_queue_depth;

	/**
	 * @max_transfers: The most transfers one Job may carry; 0 when the
	 * kernel driver accepts no transfers.
	 */
	__u32 max_transfers;

	/**
	 * @l2_main_dsp_va: Where the L2 main aperture starts in a Context's
	 * address space.  A Kernel is compiled against this address.
	 */
	__u64 l2_main_dsp_va;

	/** @l2_aux: Where the L2 auxiliary aperture sits in a Context. */
	struct drm_thames_range l2_aux;

	/**
	 * @dru_realtime_dsp_va: Where the DRU's real-time page starts in a
	 * Context: the software triggers and the status counts of the Kernels'
	 * channels, the only DRU page a Kernel reaches.  Channel n's registers
	 * start at n times the channel stride into it, 0x100 on the J722S.
	 */
	__u64 dru_realtime_dsp_va;

	/**
	 * @user_region: Where the kernel driver maps the Context's user stack
	 * and save page.
	 */
	struct drm_thames_range user_region;

	/**
	 * @hardware_id: The SoC and core the firmware was built for, one of
	 * &enum drm_thames_hardware_id.  Userspace keys the facts of the
	 * hardware the query does not carry on it.
	 */
	__u32 hardware_id;

	/**
	 * @transfer_types: The transfer record types the kernel driver accepts,
	 * bit n for type n; 0 when it accepts none.
	 */
	__u32 transfer_types;

	/**
	 * @dru_capabilities: The DRU's DRU_CAPABILITIES register as the
	 * firmware read it: the record types and formats the hardware supports.
	 * Zero when the firmware does not report it.
	 */
	__u64 dru_capabilities;
};

/**
 * struct drm_thames_dev_query - Arguments passed to DRM_IOCTL_THAMES_DEV_QUERY
 */
struct drm_thames_dev_query {
	/** @type: One of &enum drm_thames_dev_query_type. */
	__u32 type;

	/**
	 * @size: Size of the structure at @pointer.
	 *
	 * With @pointer NULL the driver writes the structure's size here and
	 * copies nothing.  Otherwise it copies min(@size, its own size) bytes
	 * and writes the count copied.
	 */
	__u32 size;

	/** @pointer: User pointer to the query type's structure. */
	__u64 pointer;
};

/**
 * DRM_IOCTL_THAMES() - Build a thames IOCTL number
 * @__access: Access type. Must be R, W or RW.
 * @__id: One of the DRM_THAMES_xxx id.
 * @__type: Suffix of the type being passed to the IOCTL.
 *
 * Don't use this macro directly, use the DRM_IOCTL_THAMES_xxx
 * values instead.
 *
 * Return: An IOCTL number to be passed to ioctl() from userspace.
 */
#define DRM_IOCTL_THAMES(__access, __id, __type) \
	DRM_IO ## __access(DRM_COMMAND_BASE + DRM_THAMES_ ## __id, \
			   struct drm_thames_ ## __type)

enum {
	DRM_IOCTL_THAMES_DEV_QUERY =
		DRM_IOCTL_THAMES(WR, DEV_QUERY, dev_query),
};

#if defined(__cplusplus)
}
#endif

#endif /* _THAMES_DRM_H_ */
