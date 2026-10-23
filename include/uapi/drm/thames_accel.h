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

	/** @DRM_THAMES_BO_PREP: Prepare a BO for CPU access after DSP writes. */
	DRM_THAMES_BO_PREP,

	/** @DRM_THAMES_BO_FINI: Finish CPU access and prepare BO for DSP access. */
	DRM_THAMES_BO_FINI,

	/** @DRM_THAMES_DEV_QUERY: Query the device's capabilities. */
	DRM_THAMES_DEV_QUERY,

	/** @DRM_THAMES_JOB_CREATE: Validate a Dispatch once into a Job. */
	DRM_THAMES_JOB_CREATE,

	/** @DRM_THAMES_JOB_SUBMIT: Run created Jobs once, in order. */
	DRM_THAMES_JOB_SUBMIT,

	/** @DRM_THAMES_JOB_DESTROY: Release a Job and the buffers it holds. */
	DRM_THAMES_JOB_DESTROY,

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
 * struct drm_thames_bo_prep - ioctl argument for preparing a BO for CPU access.
 *
 * Waits for the DSP to be done with the buffer and invalidates the CPU caches,
 * so that what the DSP wrote is visible to the CPU.  The DSP is not coherent
 * with the CPU, and the wait and the cache invalidation are deliberately the
 * same operation: userspace has no way of skipping the wait and keeping the
 * invalidation, so a mapping is never handed out with stale cache lines.
 *
 * Returns 0 once the buffer is ready for CPU access, -ETIMEDOUT if
 * &drm_thames_bo_prep.timeout_ns passed before the DSP was done with it, or
 * -EBUSY if that timestamp was not in the future at the call, 0 included, and
 * the buffer is still in use.  It must never return -EAGAIN: userspace reaches
 * this ioctl through drmIoctl(), which restarts on both -EINTR and -EAGAIN and
 * would spin forever.
 */
struct drm_thames_bo_prep {
	/** @handle: Handle of the buffer to prepare for CPU access. */
	__u32 handle;

	/** @reserved: MBZ. */
	__u32 reserved;

	/**
	 * @timeout_ns: Absolute CLOCK_MONOTONIC timestamp at which the wait
	 * gives up.  A timestamp in the past, 0 included, makes the ioctl
	 * return without blocking.
	 */
	__s64 timeout_ns;
};

/**
 * struct drm_thames_bo_fini - ioctl argument for finishing CPU access to a BO.
 *
 * Flushes the CPU caches, so that what the CPU wrote is visible to the DSP.
 * Userspace has to call this after writing to a mapping and before the buffer
 * is used by a job, as the DSP is not coherent with the CPU.
 */
struct drm_thames_bo_fini {
	/** @handle: Handle of the buffer the CPU is done writing to. */
	__u32 handle;

	/** @reserved: MBZ. */
	__u32 reserved;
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

	/**
	 * @DRM_THAMES_DEV_QUERY_JOB_FAULT: The fault record of a failed Job,
	 * &drm_thames_job_fault.
	 */
	DRM_THAMES_DEV_QUERY_JOB_FAULT,
};

/**
 * enum drm_thames_job_type - What a Job is
 *
 * A Job is one Dispatch, and a submission is an ordered array of Jobs.  A Job
 * whose transfers are not K3 DMA records would be a new type, not a new
 * operation, and so are the copies, fills, timestamps and the list-carrying
 * command buffer a Vulkan compute driver will add.  The query grows a field
 * naming the types beyond the Dispatch when the first one comes; an absent type
 * is refused at Job creation.
 */
enum drm_thames_job_type {
	/** @DRM_THAMES_JOB_DISPATCH: Run a Kernel with its transfers. */
	DRM_THAMES_JOB_DISPATCH = 0,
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
 * The submit's limits are stated on &struct drm_thames_job_submit.  Each window
 * sits at one address whatever core runs the Job and reaches that core's own
 * memory.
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
 * enum drm_thames_fault_kind - The kind of a Job's fault
 *
 * The kind is what the firmware knows without decoding a register: what stopped
 * the Job and whose mode it stopped in.
 */
enum drm_thames_fault_kind {
	/**
	 * @DRM_THAMES_FAULT_KERNEL: A Kernel took an exception in user mode.
	 * The Context continues; the registers say why.
	 */
	DRM_THAMES_FAULT_KERNEL = 1,

	/**
	 * @DRM_THAMES_FAULT_FIRMWARE: The firmware took an exception in
	 * supervisor mode while running this Job.  The core was reset.
	 */
	DRM_THAMES_FAULT_FIRMWARE,

	/**
	 * @DRM_THAMES_FAULT_TIMEOUT: The device's Job timeout fired: the Kernel
	 * ran longer than the driver lets a Kernel run and the device ended it,
	 * or the Kernel returned with transfers still running and they did not
	 * drain. The Context continues; NRP and NTSR say where the Kernel was,
	 * and are 0 for transfers that did not drain.
	 */
	DRM_THAMES_FAULT_TIMEOUT,
};

/**
 * enum drm_thames_fault_register - Index into &drm_thames_job_fault.registers
 *
 * The control registers the fault handler saves, by the names SPRUIP0 gives
 * them.  A register another core generation reports is appended here and at the
 * end of &drm_thames_job_fault.registers, which the query's size convention
 * lets grow; a register the firmware did not save reads 0.
 */
enum drm_thames_fault_register {
	/** @DRM_THAMES_REG_IERR: Internal exception report register. */
	DRM_THAMES_REG_IERR = 0,

	/** @DRM_THAMES_REG_IEAR: Internal exception address register. */
	DRM_THAMES_REG_IEAR,

	/** @DRM_THAMES_REG_IESR: Internal exception status register. */
	DRM_THAMES_REG_IESR,

	/** @DRM_THAMES_REG_NRP: The return pointer saved at the exception, the faulting PC. */
	DRM_THAMES_REG_NRP,

	/** @DRM_THAMES_REG_NTSR: The task state register saved at the exception. */
	DRM_THAMES_REG_NTSR,

	/**
	 * @DRM_THAMES_REG_SE0_FAR: Streaming engine 0's fault address register:
	 * the virtual address of the earliest fault on stream 0, 128-byte
	 * aligned; 0 when no stream has faulted since one last closed, or the
	 * engine could not capture the address.
	 */
	DRM_THAMES_REG_SE0_FAR,

	/**
	 * @DRM_THAMES_REG_SE0_FSR: Streaming engine 0's fault status register:
	 * bit 12 ERROR and a 12-bit syndrome below it, SPRUIP0 figures 3-139 to
	 * 3-144.
	 */
	DRM_THAMES_REG_SE0_FSR,

	/**
	 * @DRM_THAMES_REG_SE1_FAR: Streaming engine 1's fault address register:
	 * the virtual address of the earliest fault on stream 1, 128-byte
	 * aligned; 0 when no stream has faulted since one last closed, or the
	 * engine could not capture the address.
	 */
	DRM_THAMES_REG_SE1_FAR,

	/**
	 * @DRM_THAMES_REG_SE1_FSR: Streaming engine 1's fault status register:
	 * bit 12 ERROR and a 12-bit syndrome below it, SPRUIP0 figures 3-139 to
	 * 3-144.
	 */
	DRM_THAMES_REG_SE1_FSR,
};

#define DRM_THAMES_FAULT_REGISTERS	9

/**
 * struct drm_thames_job_fault - Argument of DRM_THAMES_DEV_QUERY_JOB_FAULT
 *
 * What the device reported for the Job's last failed submission, filled by the
 * firmware before it signalled the Fence, read by the host on bounded fields
 * and never trusted beyond them; the registers raw, decoded by userspace.
 * Every kind counts towards the Context's ban; the kernel resets the core for
 * %DRM_THAMES_FAULT_FIRMWARE.  The record is cleared whenever the Job is
 * submitted, a refused submit call not counting, and set when a submission of
 * it fails with one; the query returns -ENOENT while it is clear.  A client
 * that submits a Job again before its last submission completed may read the
 * earlier one's record.
 *
 * When the kernel resets a core, the Jobs on its Ring other than the one that
 * failed are pushed again after the reset, on the same fences.  Such a Job may
 * have started before the reset, so its Kernel may run twice, the second time
 * from its start: a Kernel whose outputs depend on running once, one that reads
 * what it wrote in place, must not rely on a single run.
 */
struct drm_thames_job_fault {
	/** @job: Handle of the Job, input. */
	__u32 job;

	/** @kind: One of &enum drm_thames_fault_kind. */
	__u32 kind;

	/**
	 * @registers: The saved control registers, indexed by
	 * &enum drm_thames_fault_register.  For a timeout only NRP, NTSR and the
	 * four stream registers, the Kernel's PC and TSR and the streams' state
	 * when the timer interrupted it; every register is 0 when the timeout
	 * is transfers that did not drain after the Kernel returned.
	 */
	__u64 registers[DRM_THAMES_FAULT_REGISTERS];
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
 * with system call 2 (see &struct drm_thames_job_create).  No group may hold
 * more transfers on one channel than &drm_thames_caps.dru_queue_depth.  Never
 * on the first transfer.  A Job without the flag is one group.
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
 * destroyed and its last submission has completed.  No list names these
 * buffers: the read and write lists of &drm_thames_job_submit are for
 * synchronisation alone.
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
 * struct drm_thames_job_create - Arguments passed to DRM_IOCTL_THAMES_JOB_CREATE
 *
 * Once per Dispatch: the transfers are copied, each checked and translated, a
 * reference taken on the program, the params and every buffer a transfer
 * resolves to so the translation holds for the Job's life, and a handle
 * returned.  The buffers the Kernel reads and writes are named at each
 * submit, in &drm_thames_job_submit.
 *
 * The firmware enters the Kernel at the program's start as a C function
 * taking one argument, the params' address, and returning a status word:
 *
 *	int kernel(void *params);
 *
 * That is the whole of what the kernel and the firmware know.  The Kernel finds
 * everything else, its inputs, outputs, constants, grid and status buffer,
 * through params, whose layout is private to the userspace driver that emitted
 * the Kernel.  The program must have been created DRM_THAMES_BO_EXECUTABLE.
 * The program and the params must be bound in the Context.
 * The Job keeps the two addresses they are bound at when it is created, and
 * every submission runs the Kernel at them.
 *
 * A Kernel asks for its Job's next transfer group with system call 2 (the
 * SYSCALL instruction with 2, no argument).  The call returns to the
 * instruction after it with every register kept but A0-A3 and RP.  The firmware
 * submits the group only if the Job has one left and every channel the group
 * uses has no transfer queued or running; otherwise it fails the Job, writing
 * none of the group's transfers.  A Kernel waits for the tile event of its
 * channels' DRU records with system call 3.
 */
struct drm_thames_job_create {
	/** @type: One of &enum drm_thames_job_type. */
	__u32 type;

	/** @flags: MBZ. */
	__u32 flags;

	/** @program: Handle of the buffer holding the Kernel. */
	__u32 program;

	/** @params: Handle of the params buffer. */
	__u32 params;

	/**
	 * @transfers: Array of &struct drm_thames_transfer, the DRU records
	 * the compiler scheduled for this Kernel; may be empty.
	 */
	struct drm_thames_obj_array transfers;

	/** @handle: Returned handle of the Job.  Job handles are nonzero. */
	__u32 handle;

	/** @pad: MBZ. */
	__u32 pad;
};

/**
 * DOC: Sync operation flags
 *
 * The low byte of &drm_thames_sync_op.flags is the handle type, bit 31 the
 * direction; every other bit is MBZ.
 *
 * The one op accepted is a timeline sync object signalled,
 * %DRM_THAMES_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ |
 * %DRM_THAMES_SYNC_OP_SIGNAL.  Handle type 0 and a clear bit 31, a binary sync
 * object and a wait, are left for the client that will use them.
 *
 * - %DRM_THAMES_SYNC_OP_HANDLE_TYPE_MASK: The bits of the handle type.
 * - %DRM_THAMES_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ: A timeline sync
 *   object, at the point &drm_thames_sync_op.timeline_value.
 * - %DRM_THAMES_SYNC_OP_SIGNAL: The call's last Job's finished fence is
 *   added to the timeline at the point.
 */
#define DRM_THAMES_SYNC_OP_HANDLE_TYPE_MASK		0xff
#define DRM_THAMES_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ	1
#define DRM_THAMES_SYNC_OP_SIGNAL			(1u << 31)

/**
 * struct drm_thames_sync_op - One signal of a submit call
 */
struct drm_thames_sync_op {
	/**
	 * @flags: %DRM_THAMES_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ |
	 * %DRM_THAMES_SYNC_OP_SIGNAL.
	 */
	__u32 flags;

	/** @handle: A timeline sync object of the client. */
	__u32 handle;

	/**
	 * @timeline_value: The point on the timeline sync object, nonzero.
	 */
	__u64 timeline_value;
};

/**
 * struct drm_thames_job_submit - Arguments passed to DRM_IOCTL_THAMES_JOB_SUBMIT
 *
 * A submission is an ordered array of Jobs, one Ring entry each, so a sequence
 * of Dispatches is one call.  Per run the kernel re-checks only the Context's
 * current state, waits on the implicit fences of the buffers the call names and
 * pushes the Ring entries.  A submission of a Job while an earlier
 * submission of the same Job is in flight waits for it, which the Ring's order
 * gives on its own.  One Ring completes its Jobs in submission order; there is
 * no order between the two cores' Rings, but the Jobs of one call run in the
 * order named.
 *
 * The buffers the call's Jobs read and write are named here, one pair of lists
 * per call.  They are for synchronisation alone: the first Job waits on the
 * fences already on them, and the last Job's fence is set on them once the Jobs
 * are pushed, for read usage on @read_handles and write usage on
 * @write_handles, so DRM_IOCTL_THAMES_BO_PREP on a written buffer waits for the
 * call's Jobs.  No flag turns either side off.  The call holds a reference on
 * each buffer named until its last Job completes.  A buffer may be named once
 * in the two lists together.
 *
 * The sync objects the call signals are named in @syncs.  Every op receives the
 * call's last Job's finished fence, the same fence the listed buffers get; the
 * call waits on no sync object.  The call is all or nothing: every Job handle
 * is looked up and every sync op resolved before the first Job is pushed, so a
 * call that fails has submitted nothing and signals nothing.  An opt-out of the
 * implicit synchronisation would be a bit of @flags, appended under a minor
 * bump.
 *
 * Every Job the call submits has its fault record cleared; a refused call
 * clears none.
 *
 * A Job of the call that fails does not stop the ones after it: each later Job
 * runs, and completes or fails on its own merits.  Only a Context banned after
 * its faults has its Jobs not yet run cancelled, their fences signalled with
 * -ECANCELED, and its later submit calls refused with -ECANCELED.
 */
struct drm_thames_job_submit {
	/** @flags: MBZ. */
	__u32 flags;

	/** @pad: MBZ. */
	__u32 pad;

	/**
	 * @jobs: Array of __u32 Job handles, run in order.
	 *
	 * At least 1 and at most 256 Jobs.
	 */
	struct drm_thames_obj_array jobs;

	/**
	 * @read_handles: Array of __u32 handles of the buffers the Jobs read;
	 * may be empty.
	 *
	 * At most 4096 handles in @read_handles and @write_handles together.
	 */
	struct drm_thames_obj_array read_handles;

	/**
	 * @write_handles: Array of __u32 handles of the buffers the Jobs write;
	 * may be empty.  Counted with @read_handles.
	 */
	struct drm_thames_obj_array write_handles;

	/**
	 * @syncs: Array of &struct drm_thames_sync_op; may be empty.
	 *
	 * At most 64 ops.
	 */
	struct drm_thames_obj_array syncs;
};

/**
 * struct drm_thames_job_destroy - Arguments passed to DRM_IOCTL_THAMES_JOB_DESTROY
 *
 * Releases the handle and returns at once; it does not wait for the Job's
 * submissions.  A submission still in flight keeps the Job, its validated copy
 * and the references on its buffers until it completes, and its fence signals
 * as it would have.  The handle names nothing afterwards.
 */
struct drm_thames_job_destroy {
	/** @handle: The Job. */
	__u32 handle;

	/** @pad: MBZ. */
	__u32 pad;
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
	DRM_IOCTL_THAMES_BO_PREP =
		DRM_IOCTL_THAMES(WR, BO_PREP, bo_prep),
	DRM_IOCTL_THAMES_BO_FINI =
		DRM_IOCTL_THAMES(WR, BO_FINI, bo_fini),
	DRM_IOCTL_THAMES_DEV_QUERY =
		DRM_IOCTL_THAMES(WR, DEV_QUERY, dev_query),
	DRM_IOCTL_THAMES_JOB_CREATE =
		DRM_IOCTL_THAMES(WR, JOB_CREATE, job_create),
	DRM_IOCTL_THAMES_JOB_SUBMIT =
		DRM_IOCTL_THAMES(WR, JOB_SUBMIT, job_submit),
	DRM_IOCTL_THAMES_JOB_DESTROY =
		DRM_IOCTL_THAMES(WR, JOB_DESTROY, job_destroy),
	DRM_IOCTL_THAMES_BO_BIND =
		DRM_IOCTL_THAMES(WR, BO_BIND, bo_bind),
};

#if defined(__cplusplus)
}
#endif

#endif /* _THAMES_DRM_H_ */
