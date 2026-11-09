/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2023-2025 Intel Corporation
 */

#ifndef _XE_EUDEBUG_TYPES_H_
#define _XE_EUDEBUG_TYPES_H_

#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/rhashtable.h>
#include <linux/sizes.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include <uapi/drm/xe_drm_eudebug.h>

struct xe_device;
struct xe_eudebug;
struct xe_hw_engine;
struct xe_exec_queue;
struct xe_lrc;

/**
 * enum xe_eudebug_cap_state - eudebug capability state
 *
 * @XE_EUDEBUG_CAP_NOT_SUPPORTED: eudebug feature support off
 * @XE_EUDEBUG_CAP_DISABLED: eudebug feature supported but disabled
 * @XE_EUDEBUG_CAP_ENABLED: eudebug enabled
 */
enum xe_eudebug_cap_state {
	XE_EUDEBUG_CAP_NOT_SUPPORTED = 0,
	XE_EUDEBUG_CAP_DISABLED,
	XE_EUDEBUG_CAP_ENABLED,
};

#define XE_EUDEBUG_MAX_EVENT_TYPE DRM_XE_EUDEBUG_EVENT_VM_BIND_UFENCE

/**
 * struct xe_eudebug_handle - eudebug resource handle
 */
struct xe_eudebug_handle {
	/** @key: key value in rhashtable <key:id> */
	u64 key;

	/** @id: opaque handle id for xarray <id:key> */
	u32 id;

	/** @rh_head: rhashtable head */
	struct rhash_head rh_head;
};

/**
 * struct xe_eudebug_resource - Resource map for one resource
 */
struct xe_eudebug_resource {
	/** @xa: xarrays for <id->key> */
	struct xarray xa;

	/** @next_id: next id to try in @xa, protected by the @xa lock */
	u32 next_id;

	/** @rh: rhashtable for <key->id> */
	struct rhashtable rh;
};

#define XE_EUDEBUG_RES_TYPE_VM		0
#define XE_EUDEBUG_RES_TYPE_EXEC_QUEUE  1
#define XE_EUDEBUG_RES_TYPE_LRC		2
#define XE_EUDEBUG_RES_TYPE_COUNT	(XE_EUDEBUG_RES_TYPE_LRC + 1)

/**
 * struct xe_eudebug_eu_control_ops - interface for eu thread
 * state control backend
 */
struct xe_eudebug_eu_control_ops {
	/** @interrupt_all: interrupts workload active on given hwe */
	int (*interrupt_all)(struct xe_eudebug *e, struct xe_exec_queue *q,
			     struct xe_hw_engine *hwe, struct xe_lrc *lrc);

	/** @resume: resumes threads reflected by bitmask active on given hwe */
	int (*resume)(struct xe_eudebug *e, struct xe_exec_queue *q,
		      struct xe_lrc *lrc, u8 *bitmap, unsigned int bitmap_size);

	/** @stopped: returns bitmap reflecting threads which signal attention */
	int (*stopped)(struct xe_eudebug *e, struct xe_exec_queue *q,
		       struct xe_lrc *lrc, u8 *bitmap, unsigned int bitmap_size);
};

/**
 * struct xe_eudebug - Top level struct for eudebug: the connection
 */
struct xe_eudebug {
	/** @ref: kref counter for this struct */
	struct kref ref;

	/**
	 * @lock: guards all the mutable state of this struct: the target
	 * link and error, the resource maps, the event queue with its
	 * buffers and reader, the ack tree and the async disconnect error.
	 *
	 * Nests inside the vm reservation of a vm bind and inside
	 * xe->eudebug.lock, and outside the user fence and xe_file eudebug
	 * spinlocks. Never touch user memory, disconnect, or drop what may
	 * be the last reference to this struct or to a user fence while
	 * holding it.
	 */
	struct mutex lock;

	/** @target: debug target specifics */
	struct {
		/**
		 * @target.xef: the target xe_file that we are debugging, NULL
		 * once detached. Written under both xe->eudebug.lock and
		 * @lock, so either is enough to read it.
		 */
		struct xe_file *xef;

		/** @target.pid: pid of target */
		pid_t pid;

		/** @target.err: error code on disconnect */
		int err;

		/** @target.res: resource maps for all types */
		struct xe_eudebug_resource res[XE_EUDEBUG_RES_TYPE_COUNT];
	} target;

	/** @xe: the parent device we are serving */
	struct xe_device *xe;

	/** @session: session number for this connection (for logs) */
	u64 session;

	/**
	 * @disconnect_work: detaches the session for a producer that cannot
	 * take xe->eudebug.lock, see xe_eudebug_disconnect_async()
	 */
	struct work_struct disconnect_work;

	/** @disconnect_err: error @disconnect_work detaches with, first one wins */
	int disconnect_err;

	/** @events: kfifo queue of to-be-delivered events */
	struct {
#define XE_EUDEBUG_EVENT_MAX_SIZE SZ_64K
		/**
		 * @events.pending: pending event bounce buffer, preallocated.
		 * Owned by the reader marked by @events.reader_active, which
		 * copies it out without @lock while @events.pending_occupied is
		 * set.
		 */
		struct drm_xe_eudebug_event *pending;

		/**
		 * @events.pending_occupied: @events.pending holds an event
		 * that was popped from the fifo but not yet delivered
		 */
		bool pending_occupied;

		/** @events.reader_active: a read is in progress, only one at a time */
		bool reader_active;

		/** @events.staging: write side staging buffer, preallocated */
		struct drm_xe_eudebug_event *staging;

		/** @events.fifo: queue of events pending */
		struct kfifo fifo;

		/** @events.fifo_buf: memory for the fifo */
		void *fifo_buf;
#define XE_EUDEBUG_FIFO_SIZE SZ_4M

		/** @events.write_done: waitqueue for signalling write to fifo */
		wait_queue_head_t write_done;

		/**
		 * @events.seqno: seqno counter to stamp events for fifo
		 *
		 * Stamped when an event is generated, which is not the same
		 * moment it reaches the fifo, so concurrent producers can
		 * take N and N+1 and then queue them the other way round.
		 *
		 * That is deliberate. The number is the client timeline the
		 * debugger reconstructs, not a delivery order. Making the two
		 * agree would mean holding @lock across event generation,
		 * serialising the producers and losing the very ordering the
		 * debugger is after.
		 *
		 * See drm_xe_eudebug_event.seqno for what this promises
		 * userspace.
		 *
		 * Atomic, so that it can also be read without @lock, as
		 * __eu_print() does for every debug message.
		 */
		atomic64_t seqno;
	} events;

	/** @acks: user fence acks tracked by this debugger */
	struct {
		/** @acks.tree: pending acks by seqnos */
		struct rb_root tree;
	} acks;

	/** @ops: operations for eu_control */
	const struct xe_eudebug_eu_control_ops *ops;
};

#endif /* _XE_EUDEBUG_TYPES_H_ */
