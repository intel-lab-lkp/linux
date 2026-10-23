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
	/** @DRM_THAMES_BO_CREATE: Create a buffer object. */
	DRM_THAMES_BO_CREATE,

	/**
	 * @DRM_THAMES_BO_MMAP_OFFSET: Get the file offset to pass to
	 * mmap to map a GEM object.
	 */
	DRM_THAMES_BO_MMAP_OFFSET,

	/** @DRM_THAMES_DEV_QUERY: Query the device's capabilities. */
	DRM_THAMES_DEV_QUERY,

	/**
	 * @DRM_THAMES_BO_BIND: Bind buffers into the file's Context at the
	 * addresses the client chooses, or unbind them.
	 */
	DRM_THAMES_BO_BIND,
};

/**
 * DOC: IOCTL arguments
 */

/**
 * enum drm_thames_bo_flags - Buffer object flags, passed at creation time.
 *
 * A buffer with neither permission flag is user read-write and execute-never;
 * DRM_THAMES_BO_CONTIGUOUS chooses the backing, not the permissions.
 */
enum drm_thames_bo_flags {
	/**
	 * @DRM_THAMES_BO_READ_ONLY: Mapped user read-only in the Context.  For
	 * the params, the coefficients and the constants, so that a Kernel
	 * cannot alter the inputs of a Job's next run.
	 */
	DRM_THAMES_BO_READ_ONLY = 1 << 0,

	/**
	 * @DRM_THAMES_BO_EXECUTABLE: Mapped user read-execute and not
	 * writable.  Required of a Job's program.
	 */
	DRM_THAMES_BO_EXECUTABLE = 1 << 1,

	/**
	 * @DRM_THAMES_BO_CONTIGUOUS: Backed by one physically contiguous
	 * allocation, so that a transfer of a Job can name it.  For the buffers
	 * a DRU transfer reads or writes; any other buffer is backed page by
	 * page.
	 */
	DRM_THAMES_BO_CONTIGUOUS = 1 << 2,
};

/**
 * struct drm_thames_bo_create - Arguments passed to DRM_IOCTL_THAMES_BO_CREATE.
 *
 * Returns a handle and no address; the buffer is bound in no Context until
 * DRM_IOCTL_THAMES_BO_BIND.
 */
struct drm_thames_bo_create {
	/**
	 * @size: Requested size for the object
	 *
	 * The (page-aligned) allocated size for the object will be returned.
	 */
	__u64 size;

	/**
	 * @handle: MBZ on input; returns the object's handle, which is nonzero.
	 */
	__u32 handle;

	/** @flags: Combination of &enum drm_thames_bo_flags. */
	__u32 flags;
};

/**
 * struct drm_thames_bo_mmap_offset - Arguments passed to DRM_IOCTL_THAMES_BO_MMAP_OFFSET.
 */
struct drm_thames_bo_mmap_offset {
	/** @handle: Handle of the object we want an mmap offset for. */
	__u32 handle;

	/** @pad: MBZ. */
	__u32 pad;

	/** @offset: The fake offset to use for subsequent mmap calls. */
	__u64 offset;
};

/**
 * struct drm_thames_obj_array - An array of versioned objects passed by pointer.
 *
 * The stride is the size of the object userspace was built against, so a
 * structure can grow at its end under a minor bump.
 * The kernel reads each element with copy_struct_from_user(): a stride smaller
 * than its own size has the rest read as zero, down to the size the structure
 * had when it entered the uAPI and no smaller; a larger stride is accepted only
 * if the bytes the kernel does not know are zero.
 */
struct drm_thames_obj_array {
	/** @stride: Size of one element in bytes. */
	__u32 stride;

	/** @count: Number of elements. */
	__u32 count;

	/** @array: User pointer to the first element. */
	__u64 array;
};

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
 * DOC: Bind operation flags
 *
 * - %DRM_THAMES_BIND_OP_UNBIND: Unbind the buffer from the Context instead
 *   of binding it; &drm_thames_bind_op.dsp_va must be 0.
 */
#define DRM_THAMES_BIND_OP_UNBIND	(1 << 0)

/**
 * struct drm_thames_bind_op - One operation of DRM_IOCTL_THAMES_BO_BIND
 *
 * A bind maps the whole buffer at @dsp_va in every page table of the file's
 * Context, with the permissions of its creation flags; an unbind removes the
 * mapping.  A buffer is bound at most once in a Context, at one address, over
 * no range another buffer is bound in.  A buffer shared through a dma-buf may
 * be bound in each importing file's Context, each at its own address.  The
 * kernel maps 2 MiB blocks where both the address and the buffer's pages are
 * 2 MiB aligned, so a client aligns a buffer of 2 MiB or more to 2 MiB.
 *
 * Unbinding a buffer a submitted Job still reaches through the MMU is the
 * client's error: the mapping goes at once, and the Job faults in the client's
 * own Context as on any other fault.  A Job's transfers keep the buffers they
 * reach, whether bound or not, until the Job is destroyed.  Freeing a bound
 * buffer unbinds it.
 */
struct drm_thames_bind_op {
	/** @handle: The buffer. */
	__u32 handle;

	/**
	 * @flags: 0 to bind the buffer at @dsp_va,
	 * %DRM_THAMES_BIND_OP_UNBIND to unbind it.
	 */
	__u32 flags;

	/**
	 * @dsp_va: Where the buffer is bound in the DSP's address space,
	 * page-aligned, the buffer wholly inside
	 * &drm_thames_caps.dsp_va_range; 0 for an unbind.
	 *
	 * The address the core's MMU translates through the Context's page
	 * table, the same on every core.  It is the number userspace embeds
	 * in params and Kernel code.  It is neither the bus address the page
	 * table entries hold nor the CPU address mmap returns.
	 */
	__u64 dsp_va;
};

/**
 * struct drm_thames_bo_bind - Arguments passed to DRM_IOCTL_THAMES_BO_BIND
 *
 * The operations are applied in order and each is done when the call
 * returns.  The call stops at the first operation that fails and returns its
 * error; the operations before it hold, and @ops.count is set to their
 * number.
 */
struct drm_thames_bo_bind {
	/** @flags: MBZ. */
	__u32 flags;

	/** @pad: MBZ. */
	__u32 pad;

	/** @ops: Array of &struct drm_thames_bind_op, applied in order. */
	struct drm_thames_obj_array ops;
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
	 * @dsp_va_range: The span of the Context's address space the client
	 * binds its buffers in with DRM_IOCTL_THAMES_BO_BIND.  The windows
	 * above sit below it and @user_region above it.
	 */
	struct drm_thames_range dsp_va_range;

	/**
	 * @user_region: Where the kernel driver maps the Context's user stack
	 * and save page, outside @dsp_va_range.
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

/*
 * Starts a new transfer group.  The transfers are cut into groups, in array
 * order: the first group starts at the first transfer, each later group at a
 * transfer carrying this flag.  The firmware submits the first group before it
 * enters the Kernel, and each later group, whole, when the Kernel asks for it
 * with system call 2.  No group may hold more transfers on one channel than
 * &drm_thames_caps.dru_queue_depth.  Never on the first transfer.  A Job
 * without the flag is one group.
 */
#define DRM_THAMES_TRANSFER_GROUP	(1 << 0)

/**
 * struct drm_thames_transfer - One DRU transfer of a Job
 *
 * @words is a K3 DMA transfer record as the DRU takes it (SPRUIL1D 10.4.3.3,
 * Table 10-63 for type 15), with its source and destination address fields
 * holding a dsp_va of the Context.  The kernel reads the type from the flags
 * word, computes the byte footprint of each side from the counts, strides and
 * addressing mode of every type and flag it knows how to bound, checks the
 * source against readable mappings and the destination against writable ones,
 * and refuses any type, flag or mode it cannot bound; the indirect-address
 * flags are always refused, since they would let a record fetch addresses the
 * kernel never checked.  The kernel translates the two addresses to physical
 * once, at Job creation, and keeps the translated records where no Context
 * reaches them; the firmware submits the first group before it enters the
 * Kernel and each later group when the Kernel asks for it (see
 * DRM_THAMES_TRANSFER_GROUP), and waits for the channels to drain after the
 * Kernel returns, before the Job's fence signals.  This kernel and firmware
 * accept type 8, the 4D block move.  The kernel refuses a trigger other than
 * global trigger 0 (the one the firmware raises by software), a nonzero format
 * word, a zero count and a side whose byte count differs from the other's.  The
 * record's own flags say which loop level a software trigger advances; a record
 * with no trigger runs to completion once submitted.
 * A Kernel triggers and polls its channels through the page at
 * &drm_thames_caps.dru_realtime_dsp_va, mapped user read-write in every
 * Context, which reaches the channels of the core the Job runs on.
 *
 * A side addresses either a span of one buffer bound in the Context, found by
 * its dsp_va among all the Context's buffers, the buffer created
 * DRM_THAMES_BO_CONTIGUOUS (the DRU walks physical addresses linearly, and only
 * such a buffer is one physical run), the destination in a buffer not created
 * DRM_THAMES_BO_READ_ONLY or DRM_THAMES_BO_EXECUTABLE; or the L2 main or
 * auxiliary aperture, at &drm_thames_caps.l2_main_dsp_va and l2_aux, which the
 * kernel translates to the physical aperture of the core the Job runs on.  The
 * Job holds a reference on each buffer a transfer resolves to until it is
 * destroyed and its last submission has completed.
 */
struct drm_thames_transfer {
	/**
	 * @channel: The DRU channel this transfer queues on, below
	 * &drm_thames_caps.dru_channel_count.
	 */
	__u32 channel;

	/** @flags: DRM_THAMES_TRANSFER_* bits; others MBZ. */
	__u32 flags;

	/** @words: The transfer record, sixteen 32-bit words, flags first. */
	__u32 words[16];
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
	DRM_IOCTL_THAMES_BO_CREATE =
		DRM_IOCTL_THAMES(WR, BO_CREATE, bo_create),
	DRM_IOCTL_THAMES_BO_MMAP_OFFSET =
		DRM_IOCTL_THAMES(WR, BO_MMAP_OFFSET, bo_mmap_offset),
	DRM_IOCTL_THAMES_DEV_QUERY =
		DRM_IOCTL_THAMES(WR, DEV_QUERY, dev_query),
	DRM_IOCTL_THAMES_BO_BIND =
		DRM_IOCTL_THAMES(WR, BO_BIND, bo_bind),
};

#if defined(__cplusplus)
}
#endif

#endif /* _THAMES_DRM_H_ */
