// SPDX-License-Identifier: MIT
/*
 * Copyright © 2023-2025 Intel Corporation
 */

#include <linux/anon_inodes.h>
#include <linux/cleanup.h>
#include <linux/dma-resv.h>
#include <linux/poll.h>
#include <linux/sched/mm.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <uapi/drm/xe_drm.h>

#include "xe_assert.h"
#include "xe_debug_data_types.h"
#include "xe_device.h"
#include "xe_eudebug.h"
#include "xe_eudebug_hw.h"
#include "xe_eudebug_types.h"
#include "xe_eudebug_vm.h"
#include "xe_exec_queue.h"
#include "xe_gt.h"
#include "xe_gt_debug.h"
#include "xe_guc_submit.h"
#include "xe_hw_engine.h"
#include "xe_macros.h"
#include "xe_oa.h"
#include "xe_pm.h"
#include "xe_sriov_pf.h"
#include "xe_sync.h"
#include "xe_vm.h"

/**
 * DOC: Connection Establishment
 *
 * To debug a target DRM client, the debugger must first establish
 * a connection with the DRM_IOCTL_XE_EUDEBUG_CONNECT ioctl, issued on a
 * DRM file descriptor of its own for the same device and taking a
 * :c:type:`drm_xe_eudebug_connect`. On success the ioctl returns a new
 * file descriptor, the eudebug file descriptor, on which the debugger
 * reads events and issues the eudebug ioctls. Closing it ends the
 * connection.
 *
 * The interface has to be enabled for the device first, by writing 1 to
 * its enable_eudebug sysfs attribute; until then the connect ioctl fails
 * with -EOPNOTSUPP. See Documentation/ABI/testing/sysfs-driver-intel-xe-eudebug.
 *
 * The debug target's DRM client file descriptor is passed into the
 * connect ioctl via :c:member:`drm_xe_eudebug_connect.fd`.
 * This is the fd that the target process obtained from open('/dev/dri/cardX').
 *
 * This file descriptor must be a valid DRM client fd in the debugger's
 * (calling) process context. For debugging an Xe DRM client in
 * another process, pidfd_getfd() can be used to acquire a duplicate
 * of the file descriptor from the target process. See
 * :ref:`File Descriptor Acquisition Methods <fd_acquisition_methods>` for
 * details on how to obtain the target's fd.
 *
 * All existing resources that the target Xe DRM client already has are
 * sent as events, as if they had been created right after the
 * connection. This is referred to as discovery. The events are queued
 * before the connect ioctl returns, so every eudebug ioctl can be used
 * on the connection right away. To have a stable set of resources, the
 * connect waits for the target's resource ioctls in flight to finish,
 * and holds off new ones until discovery is done.
 *
 */

/**
 * DOC: Security Model
 *
 * If you are inside the same process, you can connect to your own DRM client
 * by simply passing its fd to drm_xe_eudebug_connect.
 *
 * For a remote process, possession of that process's DRM client fd is
 * the capability: the connect ioctl adds no credential check of its own.
 * What sets the bar is therefore how that fd was obtained.
 *
 * Taking an fd from a process that did not offer it goes through
 * pidfd_getfd(), and the kernel enforces credentials there.
 * __pidfd_fget() requires ptrace_may_access() with
 * PTRACE_MODE_ATTACH_REALCREDS, under the target's
 * signal->exec_update_lock. That is the check ptrace(PTRACE_ATTACH)
 * makes, and the one process_vm_readv() makes under the same lock in
 * mm_access(), so for this path the same ptrace_may_access() rules apply
 * as in CPU process debugging with gdb. Most of the File Descriptor
 * Acquisition Methods end up here, including those that only use procfs
 * to discover which fd number to ask for.
 *
 * Two methods do not involve ptrace_may_access(), because nothing is
 * being taken. With SCM_RIGHTS the target sends its own fd over a unix
 * socket, which is the target consenting. With fork() inheritance the fd
 * belonged to the debugger before the fork and the child merely
 * inherited a copy of it.
 *
 * See :ref:`File Descriptor Acquisition Methods <fd_acquisition_methods>`.
 */

/**
 * DOC: File Descriptor Acquisition Methods
 * .. _fd_acquisition_methods:
 *
 * There are multiple ways to get the target DRM client fd for
 * another process:
 *
 * Unix domain socket
 *     The debugger can receive the DRM client fd from the target via a Unix
 *     domain socket using SCM_RIGHTS ancillary data. This is the standard
 *     mechanism for passing file descriptors between processes, but requires
 *     coordination to establish the socket connection.
 *
 * Pipe
 *     The target sends the fd number through a pipe, and the debugger
 *     duplicates it via pidfd_getfd(). This requires coordination between
 *     the processes to establish the pipe and synchronize the transfer.
 *
 * Fork
 *     If the debugger spawns the target process via fork(), a DRM client
 *     fd can be shared across the fork boundary — either inherited by the
 *     child from the debugger, or acquired from the child by the debugger
 *     via pidfd_getfd() after the child opens the device. This is useful
 *     when the debugger launches the target directly, similar to how gdb
 *     spawns inferiors.
 *
 * Ptrace
 *     The debugger can attach to the target process using ptrace. It can
 *     intercept the return value of the target's open() or drmOpen() call
 *     by inspecting registers at syscall exit to catch the fd when it is
 *     created. Alternatively, if the target has already opened the device,
 *     the debugger can read the target's memory using PTRACE_PEEKDATA to
 *     locate the stored fd value in a known variable or data structure.
 *     Once the fd number is known, pidfd_getfd() can be used to acquire a
 *     duplicate in the debugger's process context.
 *
 * Procfs
 *     The debugger can look through /proc/<targetpid>/fd for file descriptors
 *     and inspect /proc/<targetpid>/fdinfo to see which of those
 *     are for an Xe DRM client, then duplicate that fd number with
 *     pidfd_getfd().
 *
 * Brute force
 *     The debugger can duplicate each fd listed in /proc/<targetpid>/fd
 *     with pidfd_getfd() and try to connect with it to see if it succeeds.
 *
 * In both procfs methods the fd has to be taken with pidfd_getfd(). Opening
 * /proc/<targetpid>/fd/<N> instead opens the device node anew and yields a
 * new, empty DRM client of the debugger's own, which connect accepts but
 * which is not the target.
 */

/**
 * DOC: Events
 *
 * Resource creation/destruction and hardware state changes are
 * delivered as events to the debugger.
 *
 * To read an event, ioctl DRM_XE_EUDEBUG_IOCTL_READ_EVENT command
 * can be issued with prefilled :c:type:`drm_xe_eudebug_event` as argument.
 *
 */

#define cast_event(T, event) container_of((event), typeof(*(T)), base)

static const struct rhashtable_params rhash_res = {
	.head_offset = offsetof(struct xe_eudebug_handle, rh_head),
	.key_len = sizeof_field(struct xe_eudebug_handle, key),
	.key_offset = offsetof(struct xe_eudebug_handle, key),
	.automatic_shrinking = true,
};

static struct xe_eudebug_resource *
resource_from_type(struct xe_eudebug *d, int t)
{
	return &d->target.res[t];
}

static int
xe_eudebug_resources_init(struct xe_eudebug *d)
{
	int ret;
	int i;

	ret = 0;
	for (i = 0; i < XE_EUDEBUG_RES_TYPE_COUNT; i++) {
		struct xe_eudebug_resource *r = resource_from_type(d, i);

		xa_init_flags(&r->xa, XA_FLAGS_ALLOC1);
		ret = rhashtable_init(&r->rh, &rhash_res);

		if (ret) {
			xa_destroy(&r->xa);
			break;
		}
	}

	if (!ret)
		return 0;

	while (i--) {
		struct xe_eudebug_resource *r = resource_from_type(d, i);

		xa_destroy(&r->xa);
		rhashtable_destroy(&r->rh);
	}

	return ret;
}

/*
 * Drop every handle, keeping the maps themselves usable.
 *
 * The maps hold raw pointers to the target's resources, and the reference
 * that keeps those alive belongs to the target, not to us. Once the target
 * is detached it is free to destroy them, so the handles go in the same
 * critical section that detaches us. A lookup then either sees a live
 * resource or finds us detached.
 */
static void
xe_eudebug_resources_clear(struct xe_eudebug *d)
{
	unsigned long j;
	int err;
	int i;

	lockdep_assert_held(&d->lock);

	for (i = 0; i < XE_EUDEBUG_RES_TYPE_COUNT; i++) {
		struct xe_eudebug_resource *r = resource_from_type(d, i);
		struct xe_eudebug_handle *h;

		xa_for_each(&r->xa, j, h) {
			struct xe_eudebug_handle *t;

			err = rhashtable_remove_fast(&r->rh,
						     &h->rh_head,
						     rhash_res);
			xe_eudebug_assert(d, !err);
			t = xa_erase(&r->xa, h->id);
			if (XE_WARN_ON(!t))
				continue;

			xe_eudebug_assert(d, t == h);
			kfree(t);
		}
	}
}

static void
xe_eudebug_resources_destroy(struct xe_eudebug *d)
{
	int i;

	scoped_guard(mutex, &d->lock)
		xe_eudebug_resources_clear(d);

	for (i = 0; i < XE_EUDEBUG_RES_TYPE_COUNT; i++) {
		struct xe_eudebug_resource *r = resource_from_type(d, i);

		rhashtable_destroy(&r->rh);
		xe_eudebug_assert(d, xa_empty(&r->xa));
		xa_destroy(&r->xa);
	}
}

static bool __xe_eudebug_is_detached(struct xe_eudebug *d)
{
	lockdep_assert_held(&d->lock);

	return !d->target.xef;
}

bool xe_eudebug_is_detached(struct xe_eudebug *d)
{
	guard(mutex)(&d->lock);

	return __xe_eudebug_is_detached(d);
}

static void xe_eudebug_free(struct kref *ref)
{
	struct xe_eudebug *d = container_of(ref, typeof(*d), ref);

	xe_assert(d->xe, xe_eudebug_is_detached(d));

	xe_eudebug_resources_destroy(d);

	kvfree(d->events.fifo_buf);
	kvfree(d->events.staging);
	kvfree(d->events.pending);
	mutex_destroy(&d->lock);
	kfree(d);
}

void xe_eudebug_put(struct xe_eudebug *d)
{
	kref_put(&d->ref, xe_eudebug_free);
}

struct xe_eudebug_ack {
	struct rb_node rb_node;
	u64 seqno;
	u64 ts_insert;
	struct xe_user_fence *ufence;
};

#define fetch_ack(x) rb_entry(x, struct xe_eudebug_ack, rb_node)

static int compare_ack(const u64 a, const u64 b)
{
	if (a < b)
		return -1;
	else if (a > b)
		return 1;

	return 0;
}

static int ack_insert_cmp(struct rb_node * const node,
			  const struct rb_node * const p)
{
	return compare_ack(fetch_ack(node)->seqno,
			   fetch_ack(p)->seqno);
}

static int ack_lookup_cmp(const void * const key,
			  const struct rb_node * const node)
{
	return compare_ack(*(const u64 *)key,
			   fetch_ack(node)->seqno);
}

static struct xe_eudebug_ack *remove_ack(struct xe_eudebug *d, u64 seqno)
{
	struct rb_root * const root = &d->acks.tree;
	struct rb_node *node;

	scoped_guard(mutex, &d->lock) {
		node = rb_find(&seqno, root, ack_lookup_cmp);
		if (node)
			rb_erase(node, root);
	}

	if (!node)
		return NULL;

	return rb_entry_safe(node, struct xe_eudebug_ack, rb_node);
}

static void ufence_signal_worker(struct work_struct *w)
{
	struct xe_user_fence * const ufence =
		container_of(w, struct xe_user_fence, eudebug.worker);

	xe_sync_ufence_signal(ufence);

	xe_sync_ufence_put(ufence);
}

/*
 * Not on a workqueue of our own: a user_fence_worker() on xe->ordered_wq
 * can still get here through a disconnect while the device is being
 * released. xe_device_destroy() drains ordered_wq only after the drmm
 * actions of xe_eudebug_init() have run, and destroys xe->unordered_wq
 * after it.
 */
static void kick_ufence_worker(struct xe_user_fence *f)
{
	queue_work(f->xe->unordered_wq, &f->eudebug.worker);
}

static void handle_ack(struct xe_eudebug *d, struct xe_eudebug_ack *ack,
		       bool on_disconnect)
{
	struct xe_user_fence *f = ack->ufence;
	struct xe_eudebug *debugger = NULL;
	u64 signalled_by;
	bool signal = false;

	spin_lock(&f->eudebug.lock);
	if (!f->eudebug.signalled_seqno) {
		f->eudebug.signalled_seqno = ack->seqno;
		f->eudebug.bind_ref_seqno = 0;
		debugger = f->eudebug.debugger;
		f->eudebug.debugger = NULL;
		signal = true;
	}
	signalled_by = f->eudebug.signalled_seqno;
	spin_unlock(&f->eudebug.lock);

	if (signal)
		kick_ufence_worker(f);
	else
		xe_sync_ufence_put(f);

	eu_dbg(d, "ACK: seqno=%llu: signalled by %llu (%s) (held %lluus)",
	       ack->seqno, signalled_by,
	       on_disconnect ? "disconnect" : "debugger",
	       ktime_us_delta(ktime_get(), ack->ts_insert));

	kfree(ack);

	if (debugger)
		xe_eudebug_put(debugger);
}

/*
 * handle_ack() can drop a user fence reference, so the tree is taken out
 * under the lock and released after it is dropped.
 */
static void release_acks(struct xe_eudebug *d, struct rb_root *root)
{
	struct xe_eudebug_ack *ack, *n;

	rbtree_postorder_for_each_entry_safe(ack, n, root, rb_node)
		handle_ack(d, ack, true);
}

static bool xe_eudebug_detach(struct xe_eudebug *d,
			      const int err)
{
	struct xe_file *target = NULL;
	struct rb_root acks;

	XE_WARN_ON(err > 0);

	mutex_lock(&d->xe->eudebug.lock);

	/*
	 * The target may start tearing its resources down the moment it has
	 * been detached, and the fd close path does exactly that. Drop the
	 * handles in the same critical section, so nothing can be resolved
	 * afterwards.
	 *
	 * Take the acks out even if already detached: an ack inserted after
	 * the detach is released by the disconnect its failed event causes.
	 */
	scoped_guard(mutex, &d->lock) {
		if (d->target.xef) {
			target = d->target.xef;
			d->target.err = err;
			d->target.xef = NULL;
			xe_eudebug_resources_clear(d);
		}

		acks = d->acks.tree;
		d->acks.tree = RB_ROOT;
	}

	if (target) {
		XE_WARN_ON(target->eudebug.debugger != d);
		scoped_guard(spinlock, &target->eudebug.lock)
			target->eudebug.debugger = NULL;

		d->xe->eudebug.attached--;

		eu_dbg(d, "session %llu detached with %d", d->session, err);
	}
	mutex_unlock(&d->xe->eudebug.lock);

	wake_up_all(&d->events.write_done);

	release_acks(d, &acks);

	if (target) {
		xe_eudebug_put(d);
		xe_file_put(target);
	}

	return !!target;
}

#define xe_eudebug_disconnect(_d, _err) ({ \
	struct xe_eudebug *__disc_d = (_d); \
	int __disc_err = (_err); \
	if (xe_eudebug_detach(__disc_d, __disc_err)) \
		eu_dbg(__disc_d, "Session disconnected, err = %d (%s:%d)", \
		       __disc_err, __func__, __LINE__); \
})

static void disconnect_work_fn(struct work_struct *work)
{
	struct xe_eudebug *d = container_of(work, typeof(*d), disconnect_work);
	int err;

	scoped_guard(mutex, &d->lock)
		err = d->disconnect_err;

	xe_eudebug_disconnect(d, err);
	xe_eudebug_put(d);
}

/*
 * xe_eudebug_detach() takes xe->eudebug.lock, which must not be taken
 * under a vm reservation, see @eudebug.lock of struct xe_file. A producer
 * that holds one, the vm bind, hands the detach to a worker instead. The
 * first error is the one that broke the session, so only that is kept.
 *
 * Until the worker runs, the session still reads as attached: the
 * debugger can read what was queued, and producers can still queue. That
 * leaves nothing behind. The debugger discards the session on -ENOTCONN
 * anyway, and a bind that fails here never hands its user fence over to
 * wait for an ack.
 */
static void xe_eudebug_disconnect_async(struct xe_eudebug *d, int err)
{
	XE_WARN_ON(err >= 0);

	scoped_guard(mutex, &d->lock) {
		if (d->disconnect_err)
			return;

		d->disconnect_err = err;
	}

	kref_get(&d->ref);
	queue_work(d->xe->eudebug.wq, &d->disconnect_work);
}

static int event_fifo_pending(struct xe_eudebug *d,
			      struct drm_xe_eudebug_event **pending)
{
	struct drm_xe_eudebug_event *e = d->events.pending;
	unsigned int len, copied;

	lockdep_assert_held(&d->lock);

	*pending = NULL;

	if (__xe_eudebug_is_detached(d))
		return -ENOTCONN;

	if (d->events.pending_occupied) {
		*pending = e;
		return 0;
	}

	if (kfifo_out_peek(&d->events.fifo, e, sizeof(*e)) < sizeof(*e))
		return -ENOENT;

	len = e->len;
	if (len <= sizeof(*e) || len > XE_EUDEBUG_EVENT_MAX_SIZE) {
		eu_dbg(d, "bad event len %u", len);
		return -EIO;
	}

	copied = kfifo_out(&d->events.fifo, e, len);
	if (copied != len) {
		eu_dbg(d, "fifo inconsistency");
		return -EIO;
	}

	d->events.pending_occupied = true;
	*pending = e;

	return 0;
}

/*
 * xe_oa_stream_open_ioctl_locked() checks the state under the OA gt_lock,
 * where it cannot take xe->eudebug.lock: __xe_eudebug_enable() calls into
 * OA with that held. So write it under both, and either is enough to read
 * it.
 */
static void set_cap_state(struct xe_device *xe, enum xe_eudebug_cap_state state)
{
	struct xe_gt *gt;
	u8 id;

	lockdep_assert_held(&xe->eudebug.lock);

	/* Without OA the gt_locks are not even initialized */
	if (!xe->oa.xe) {
		xe->eudebug.cap_state = state;
		return;
	}

	for_each_gt(gt, xe, id)
		mutex_lock_nested(&gt->oa.gt_lock, id);

	xe->eudebug.cap_state = state;

	for_each_gt(gt, xe, id)
		mutex_unlock(&gt->oa.gt_lock);
}

static bool __xe_eudebug_is_enabled(struct xe_device *xe)
{
	lockdep_assert_held(&xe->eudebug.lock);

	return xe->eudebug.cap_state == XE_EUDEBUG_CAP_ENABLED;
}

bool xe_eudebug_is_enabled(struct xe_device *xe)
{
	guard(mutex)(&xe->eudebug.lock);

	return __xe_eudebug_is_enabled(xe);
}

/**
 * xe_eudebug_is_enabled_oa - xe_eudebug_is_enabled() for OA
 * @gt: the gt whose OA gt_lock the caller holds
 *
 * Return: true if eudebug is enabled, see set_cap_state()
 */
bool xe_eudebug_is_enabled_oa(struct xe_gt *gt)
{
	lockdep_assert_held(&gt->oa.gt_lock);

	return gt_to_xe(gt)->eudebug.cap_state == XE_EUDEBUG_CAP_ENABLED;
}

static struct xe_eudebug *
__xe_eudebug_get(struct xe_file *xef)
{
	struct xe_eudebug *d;

	spin_lock(&xef->eudebug.lock);
	d = xef->eudebug.debugger;
	if (d && !kref_get_unless_zero(&d->ref))
		d = NULL;
	spin_unlock(&xef->eudebug.lock);

	if (d && xe_eudebug_is_detached(d)) {
		xe_eudebug_put(d);
		d = NULL;
	}

	return d;
}

/*
 * The connect ioctl publishes the debugger and runs discovery under the
 * target's ioctl_lock held for write, so a caller holding it for read
 * only ever sees a debugger that discovery is done with.
 */
static struct xe_eudebug *
xe_eudebug_get(struct xe_file *xef)
{
	lockdep_assert_held(&xef->eudebug.ioctl_lock);

	return __xe_eudebug_get(xef);
}

/*
 * Without the ioctl_lock, the debugger can be seen while discovery is
 * still relaying the target's resources, so a resource may not have a
 * handle yet.
 */
struct xe_eudebug *
xe_eudebug_get_nolock(struct xe_file *xef)
{
	return __xe_eudebug_get(xef);
}

static int xe_eudebug_queue_event(struct xe_eudebug *d,
				  struct drm_xe_eudebug_event *event)
{
	unsigned int copied;

	lockdep_assert_held(&d->lock);

	xe_eudebug_assert(d, event->len > sizeof(struct drm_xe_eudebug_event));
	xe_eudebug_assert(d, event->type);
	xe_eudebug_assert(d, event->type != DRM_XE_EUDEBUG_EVENT_READ);
	xe_eudebug_assert(d, event->len <= XE_EUDEBUG_EVENT_MAX_SIZE);
	xe_eudebug_assert(d, event == d->events.staging);

	if (__xe_eudebug_is_detached(d))
		return -ENOTCONN;

	if (kfifo_avail(&d->events.fifo) < event->len)
		return -ENOSPC;

	copied = kfifo_in(&d->events.fifo, event, event->len);
	if (XE_WARN_ON(copied != event->len))
		return -EIO;

	wake_up_all(&d->events.write_done);

	return 0;
}

static struct xe_eudebug_handle *
alloc_handle(const u64 key)
{
	struct xe_eudebug_handle *h;

	h = kzalloc_obj(*h, GFP_KERNEL);
	if (!h)
		return NULL;

	h->key = key;

	return h;
}

static struct xe_eudebug_handle *
__find_handle(struct xe_eudebug_resource *r,
	      const u64 key)
{
	struct xe_eudebug_handle *h;

	h = rhashtable_lookup_fast(&r->rh,
				   &key,
				   rhash_res);
	return h;
}

static int find_handle(struct xe_eudebug *d,
		       const int type,
		       const void *p)
{
	const u64 key = (uintptr_t)p;
	struct xe_eudebug_resource *r;
	struct xe_eudebug_handle *h;
	int id;

	if (XE_WARN_ON(!key))
		return -EINVAL;

	r = resource_from_type(d, type);

	mutex_lock(&d->lock);
	h = __find_handle(r, key);
	id = h ? h->id : -ENOENT;
	mutex_unlock(&d->lock);

	return id;
}

/*
 * Adding a handle is split around d->lock: handle_prepare() allocates the
 * handle and reserves its id, __handle_insert() publishes it and stamps
 * @seqno under the lock, and handle_abort() undoes a prepare that did not
 * get inserted. _xe_eudebug_add_handle() does all three. A caller with
 * more to do in the same critical section calls them itself.
 */
static struct xe_eudebug_handle *
handle_prepare(struct xe_eudebug *d, int type, void *p)
{
	struct xe_eudebug_resource *r;
	struct xe_eudebug_handle *h;
	int err;

	if (XE_WARN_ON(!p))
		return ERR_PTR(-EINVAL);

	h = alloc_handle((uintptr_t)p);
	if (!h)
		return ERR_PTR(-ENOMEM);

	r = resource_from_type(d, type);

	/*
	 * Reserve the id, and the nodes backing it, before taking the lock.
	 * A reserved entry reads back as NULL, so nothing can observe the id
	 * until __handle_insert() stores the handle, and that store is
	 * guaranteed to find the slot already there and so never has to
	 * allocate.
	 *
	 * Allocate cyclically so a freed id is not handed out again while
	 * the DESTROY event that freed it may still be on its way to the
	 * fifo. A debugger applying events in read order would otherwise see
	 * a CREATE for an id it still considers live.
	 */
	err = xa_alloc_cyclic(&r->xa, &h->id, XA_ZERO_ENTRY, xa_limit_31b,
			      &r->next_id, GFP_KERNEL);
	if (err < 0) {
		kfree(h);
		return ERR_PTR(err);
	}

	return h;
}

static void handle_abort(struct xe_eudebug *d, int type,
			 struct xe_eudebug_handle *h)
{
	xa_erase(&resource_from_type(d, type)->xa, h->id);
	kfree(h);
}

/* Return: the handle id, or a negative error after which the caller aborts */
static int __handle_insert(struct xe_eudebug *d, int type,
			   struct xe_eudebug_handle *h, u64 *seqno)
{
	struct xe_eudebug_resource *r = resource_from_type(d, type);
	int err;

	lockdep_assert_held(&d->lock);

	if (__find_handle(r, h->key))
		return -EEXIST;

	/*
	 * A detach marks us detached and clears the map in one critical
	 * section, so a handle either goes in before it and is dropped by it,
	 * or not at all.
	 */
	if (__xe_eudebug_is_detached(d))
		return -ENOTCONN;

	err = rhashtable_insert_fast(&r->rh, &h->rh_head, rhash_res);
	if (err)
		return err;

	xa_store(&r->xa, h->id, h, GFP_ATOMIC);

	/*
	 * Stamped at generation, not at queueing, so concurrent producers can
	 * take N and N+1 and then queue them the other way round. That is by
	 * design: the number is the debugger's timeline, not the delivery
	 * order. See drm_xe_eudebug_event.seqno.
	 */
	if (seqno)
		*seqno = atomic64_inc_return(&d->events.seqno);

	xe_eudebug_assert(d, h->id);

	return h->id;
}

static int _xe_eudebug_add_handle(struct xe_eudebug *d,
				  int type,
				  void *p,
				  u64 *seqno)
{
	struct xe_eudebug_handle *h;
	int id;

	h = handle_prepare(d, type, p);
	if (IS_ERR(h))
		return PTR_ERR(h);

	scoped_guard(mutex, &d->lock)
		id = __handle_insert(d, type, h, seqno);

	if (id < 0)
		handle_abort(d, type, h);

	return id;
}

static int xe_eudebug_add_handle(struct xe_eudebug *d,
				 int type,
				 void *p,
				 u64 *seqno)
{
	int ret;

	ret = _xe_eudebug_add_handle(d, type, p, seqno);

	eu_dbg(d, "handle type %d handle %p added: %d\n", type, p, ret);

	return ret;
}

/* Return: the removed handle's id, or a negative error */
static int __xe_eudebug_remove_handle(struct xe_eudebug *d, int type, void *p,
				      u64 *seqno)
{
	const u64 key = (uintptr_t)p;
	struct xe_eudebug_resource *r;
	struct xe_eudebug_handle *h, *xa_h;
	int ret;

	lockdep_assert_held(&d->lock);

	if (XE_WARN_ON(!key))
		return -EINVAL;

	r = resource_from_type(d, type);

	h = __find_handle(r, key);
	if (!h)
		return -ENOENT;

	xa_h = xa_load(&r->xa, h->id);
	if (XE_WARN_ON(!xa_h || xa_h != h))
		return -EIO;

	ret = rhashtable_remove_fast(&r->rh,
				     &h->rh_head,
				     rhash_res);
	if (XE_WARN_ON(ret))
		return -EIO;

	xa_h = xa_erase(&r->xa, h->id);
	if (XE_WARN_ON(xa_h != h))
		return -EIO;

	ret = h->id;
	if (seqno)
		*seqno = atomic64_inc_return(&d->events.seqno);

	kfree(h);

	return ret;
}

static int _xe_eudebug_remove_handle(struct xe_eudebug *d, int type, void *p,
				     u64 *seqno)
{
	guard(mutex)(&d->lock);

	return __xe_eudebug_remove_handle(d, type, p, seqno);
}

static int xe_eudebug_remove_handle(struct xe_eudebug *d, int type, void *p,
				    u64 *seqno)
{
	int ret;

	ret = _xe_eudebug_remove_handle(d, type, p, seqno);

	eu_dbg(d, "handle type %d handle %p removed: %d\n", type, p, ret);

	return ret;
}

static void *find_resource__unlocked(struct xe_eudebug_resource *r,
				     u32 id)
{
	struct xe_eudebug_handle *h;

	h = xa_load(&r->xa, id);

	return h ? (void *)(uintptr_t)h->key : NULL;
}

struct xe_vm *xe_eudebug_vm_get(struct xe_eudebug *d, u32 id)
{
	struct xe_eudebug_resource *r =
		resource_from_type(d, XE_EUDEBUG_RES_TYPE_VM);
	struct xe_vm *vm;

	mutex_lock(&d->lock);
	vm = find_resource__unlocked(r, id);
	if (vm)
		xe_vm_get(vm);
	mutex_unlock(&d->lock);

	return vm;
}

/*
 * The map keys queues by pointer without holding a reference. While
 * attached, a destroy removes the handle ahead of the final put, and a
 * detach clears the map in the same critical section that detaches us, so
 * a handle found under the lock is never stale.
 */
struct xe_exec_queue *xe_eudebug_exec_queue_get(struct xe_eudebug *d, u32 id)
{
	struct xe_eudebug_resource *r =
		resource_from_type(d, XE_EUDEBUG_RES_TYPE_EXEC_QUEUE);
	struct xe_exec_queue *eq;

	guard(mutex)(&d->lock);

	if (__xe_eudebug_is_detached(d))
		return ERR_PTR(-ENOTCONN);

	eq = find_resource__unlocked(r, id);
	if (eq)
		xe_exec_queue_get(eq);

	return eq ?: ERR_PTR(-EINVAL);
}

struct xe_lrc *xe_eudebug_find_lrc(struct xe_eudebug *d, u32 id)
{
	struct xe_eudebug_resource *r = resource_from_type(d, XE_EUDEBUG_RES_TYPE_LRC);
	struct xe_lrc *lrc;

	mutex_lock(&d->lock);
	lrc = find_resource__unlocked(r, id);
	mutex_unlock(&d->lock);

	return lrc;
}

static struct drm_xe_eudebug_event *
xe_eudebug_prepare_event(struct xe_eudebug *d, u16 type, u64 seqno, u16 flags,
			 u32 len)
{
	const u16 known_flags =
		DRM_XE_EUDEBUG_EVENT_CREATE |
		DRM_XE_EUDEBUG_EVENT_DESTROY |
		DRM_XE_EUDEBUG_EVENT_STATE_CHANGE |
		DRM_XE_EUDEBUG_EVENT_NEED_ACK;
	struct drm_xe_eudebug_event *event = d->events.staging;

	lockdep_assert_held(&d->lock);

	xe_eudebug_assert(d, type <= XE_EUDEBUG_MAX_EVENT_TYPE);
	xe_eudebug_assert(d, !(~known_flags & flags));
	xe_eudebug_assert(d, len > sizeof(*event));
	xe_eudebug_assert(d, len <= XE_EUDEBUG_EVENT_MAX_SIZE);

	memset(event, 0, len);

	event->len = len;
	event->type = type;
	event->flags = flags;
	event->seqno = seqno;

	return event;
}

static int send_vm_event(struct xe_eudebug *d, u32 flags,
			 const u64 vm_handle,
			 const u64 seqno)
{
	struct drm_xe_eudebug_event *event;
	struct drm_xe_eudebug_event_vm *e;
	int err;

	scoped_guard(mutex, &d->lock) {
		event = xe_eudebug_prepare_event(d, DRM_XE_EUDEBUG_EVENT_VM,
						 seqno, flags, sizeof(*e));
		e = cast_event(e, event);
		e->vm_handle = vm_handle;

		err = xe_eudebug_queue_event(d, event);
	}

	return err;
}

static int vm_create_event(struct xe_eudebug *d, struct xe_vm *vm)
{
	int vm_id;
	u64 seqno;
	int ret;

	vm_id = xe_eudebug_add_handle(d, XE_EUDEBUG_RES_TYPE_VM, vm, &seqno);
	if (vm_id < 0)
		return vm_id;

	ret = send_vm_event(d, DRM_XE_EUDEBUG_EVENT_CREATE, vm_id, seqno);
	if (ret)
		eu_dbg(d, "send_vm_event create error %d\n", ret);

	return ret;
}

static int vm_destroy_event(struct xe_eudebug *d, struct xe_vm *vm)
{
	int vm_id;
	u64 seqno;
	int ret;

	vm_id = xe_eudebug_remove_handle(d, XE_EUDEBUG_RES_TYPE_VM, vm, &seqno);
	if (vm_id < 0)
		return vm_id;

	ret = send_vm_event(d, DRM_XE_EUDEBUG_EVENT_DESTROY, vm_id, seqno);
	if (ret)
		eu_dbg(d, "send_vm_event destroy error %d\n", ret);

	return ret;
}

void xe_eudebug_vm_create(struct xe_file *xef, struct xe_vm *vm)
{
	struct xe_eudebug *d;
	int err;

	/* Debuggable queues run on fault mode vms only, see exec_queue_set_eudebug() */
	if (!xe_vm_in_fault_mode(vm))
		return;

	d = xe_eudebug_get(xef);
	if (!d)
		return;

	err = vm_create_event(d, vm);
	if (err)
		xe_eudebug_disconnect(d, err);

	xe_eudebug_put(d);
}

void xe_eudebug_vm_destroy(struct xe_file *xef, struct xe_vm *vm)
{
	struct xe_eudebug *d;
	int err;

	if (!xe_vm_in_fault_mode(vm))
		return;

	d = xe_eudebug_get(xef);
	if (!d)
		return;

	/*
	 * A vm we never handed out to the debugger needs no destroy event.
	 * Only a genuine bookkeeping inconsistency should drop the session.
	 */
	err = vm_destroy_event(d, vm);
	if (err && err != -ENOENT)
		xe_eudebug_disconnect(d, err);

	xe_eudebug_put(d);
}

static const u16 xe_to_user_engine_class[] = {
	[XE_ENGINE_CLASS_RENDER] = DRM_XE_ENGINE_CLASS_RENDER,
	[XE_ENGINE_CLASS_COPY] = DRM_XE_ENGINE_CLASS_COPY,
	[XE_ENGINE_CLASS_VIDEO_DECODE] = DRM_XE_ENGINE_CLASS_VIDEO_DECODE,
	[XE_ENGINE_CLASS_VIDEO_ENHANCE] = DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE,
	[XE_ENGINE_CLASS_COMPUTE] = DRM_XE_ENGINE_CLASS_COMPUTE,
};

static int send_exec_queue_event(struct xe_eudebug *d, u32 flags,
				 u64 vm_handle, u64 exec_queue_handle,
				 enum xe_engine_class class,
				 u32 width, u64 *lrc_handles, u64 seqno)
{
	struct drm_xe_eudebug_event *event;
	struct drm_xe_eudebug_event_exec_queue *e;
	const u32 sz = struct_size(e, lrc_handle, width);
	u32 xe_engine_class;
	int err;

	if (!xe_engine_supports_eudebug(class))
		return -EINVAL;

	xe_engine_class = xe_to_user_engine_class[class];

	mutex_lock(&d->lock);
	event = xe_eudebug_prepare_event(d, DRM_XE_EUDEBUG_EVENT_EXEC_QUEUE,
					 seqno, flags, sz);
	e = cast_event(e, event);

	e->vm_handle = vm_handle;
	e->exec_queue_handle = exec_queue_handle;
	e->engine_class = xe_engine_class;
	e->width = width;

	memcpy(e->lrc_handle, lrc_handles, width * sizeof(u64));

	err = xe_eudebug_queue_event(d, event);
	mutex_unlock(&d->lock);

	return err;
}

/*
 * A debuggable queue needs only an LR vm, and a fault mode vm can be
 * destroyed while its queues live on: xe_vm_destroy_ioctl() only refuses
 * a vm with preempt fence mode queues. The debugger has then already seen
 * the vm go, so report such a queue against vm handle 0 rather than
 * treating the missing handle as a diverged resource map.
 *
 * Looked up in the critical section that stamps the queue event's seqno.
 * A vm destroy removes the handle and stamps its own seqno under the same
 * lock, so the handle is gone exactly when the vm destroy came first in
 * seqno order, and a debugger replaying the events never sees a queue
 * event on a vm it has dropped, or vm 0 for one it has not.
 */
static int __exec_queue_vm_handle(struct xe_eudebug *d, struct xe_exec_queue *q)
{
	struct xe_eudebug_handle *h;

	lockdep_assert_held(&d->lock);

	h = __find_handle(resource_from_type(d, XE_EUDEBUG_RES_TYPE_VM),
			  (uintptr_t)q->vm);

	return h ? h->id : 0;
}

static int exec_queue_create_event(struct xe_eudebug *d,
				   struct xe_file *xef, struct xe_exec_queue *q)
{
	struct xe_eudebug_handle *h;
	int h_vm, h_queue;
	u64 h_lrc[XE_HW_ENGINE_MAX_INSTANCE], seqno;
	int i;
	int ret;

	if (!xe_exec_queue_is_debuggable(q))
		return 0;

	if (XE_WARN_ON(q->width > XE_HW_ENGINE_MAX_INSTANCE))
		return -EINVAL;

	ret = 0;
	for (i = 0; i < q->width; i++) {
		ret = _xe_eudebug_add_handle(d,
					     XE_EUDEBUG_RES_TYPE_LRC,
					     q->lrc[i],
					     NULL);

		if (ret < 0)
			break;

		XE_WARN_ON(!ret);

		h_lrc[i] = ret;
	}

	if (ret < 0)
		return ret;

	h = handle_prepare(d, XE_EUDEBUG_RES_TYPE_EXEC_QUEUE, q);
	if (IS_ERR(h))
		return PTR_ERR(h);

	scoped_guard(mutex, &d->lock) {
		h_queue = __handle_insert(d, XE_EUDEBUG_RES_TYPE_EXEC_QUEUE, h,
					  &seqno);
		h_vm = __exec_queue_vm_handle(d, q);
	}

	eu_dbg(d, "exec queue %p added: %d, vm %d\n", q, h_queue, h_vm);

	if (h_queue < 0) {
		handle_abort(d, XE_EUDEBUG_RES_TYPE_EXEC_QUEUE, h);
		return h_queue;
	}

	/* No need to cleanup for added handles on error as if we fail
	 * we disconnect
	 */

	ret = send_exec_queue_event(d, DRM_XE_EUDEBUG_EVENT_CREATE,
				    h_vm, h_queue, q->class,
				    q->width, h_lrc, seqno);

	if (ret)
		eu_dbg(d, "send_exec_queue_event create error %d", ret);

	return ret;
}

static int exec_queue_destroy_event(struct xe_eudebug *d,
				    struct xe_file *xef,
				    struct xe_exec_queue *q)
{
	int h_vm, h_queue;
	u64 h_lrc[XE_HW_ENGINE_MAX_INSTANCE], seqno;
	int i;
	int ret, err = 0;

	if (!xe_exec_queue_is_debuggable(q))
		return 0;

	/*
	 * A queue we never handed out to the debugger needs no destroy event.
	 * The queue handle is added last on create, so its presence implies
	 * the lrc handles are there too. Past this point a missing handle
	 * means our resource map and the client have diverged, and that has
	 * to drop the session. The exception is a concurrent detach, which
	 * empties the maps without the ioctl_lock, but only after marking us
	 * detached.
	 */
	if (find_handle(d, XE_EUDEBUG_RES_TYPE_EXEC_QUEUE, q) == -ENOENT)
		return 0;

	if (XE_WARN_ON(q->width > XE_HW_ENGINE_MAX_INSTANCE))
		return -EINVAL;

	for (i = 0; i < q->width; i++) {
		ret = _xe_eudebug_remove_handle(d,
						XE_EUDEBUG_RES_TYPE_LRC,
						q->lrc[i],
						NULL);
		if (ret < 0) {
			XE_WARN_ON(!xe_eudebug_is_detached(d));
			if (!err)
				err = ret;
			h_lrc[i] = 0;
			continue;
		}

		XE_WARN_ON(!ret);
		h_lrc[i] = ret;
	}

	if (err)
		return err;

	scoped_guard(mutex, &d->lock) {
		h_queue = __xe_eudebug_remove_handle(d,
						     XE_EUDEBUG_RES_TYPE_EXEC_QUEUE,
						     q, &seqno);
		h_vm = __exec_queue_vm_handle(d, q);
	}

	eu_dbg(d, "exec queue %p removed: %d, vm %d\n", q, h_queue, h_vm);

	if (h_queue < 0)
		return h_queue;

	ret = send_exec_queue_event(d, DRM_XE_EUDEBUG_EVENT_DESTROY,
				    h_vm, h_queue, q->class,
				    q->width, h_lrc, seqno);

	if (ret)
		eu_dbg(d, "send_exec_queue_event destroy error %d\n", ret);

	return ret;
}

void xe_eudebug_exec_queue_create(struct xe_file *xef, struct xe_exec_queue *q)
{
	struct xe_eudebug *d;
	int err;

	if (!xe_engine_supports_eudebug(q->class))
		return;

	d = xe_eudebug_get(xef);
	if (!d)
		return;

	err = exec_queue_create_event(d, xef, q);
	if (err)
		xe_eudebug_disconnect(d, err);

	xe_eudebug_put(d);
}

void xe_eudebug_exec_queue_destroy(struct xe_file *xef, struct xe_exec_queue *q)
{
	struct xe_eudebug *d;
	int err;

	if (!xe_engine_supports_eudebug(q->class))
		return;

	d = xe_eudebug_get(xef);
	if (!d)
		return;

	err = exec_queue_destroy_event(d, xef, q);
	if (err)
		xe_eudebug_disconnect(d, err);

	xe_eudebug_put(d);
}

static int send_vm_bind_event(struct xe_eudebug *d,
			      u64 vm_handle,
			      u32 bind_flags,
			      u32 num_ops, u64 seqno)
{
	struct drm_xe_eudebug_event_vm_bind *e;
	struct drm_xe_eudebug_event *event;
	const u32 sz = sizeof(*e);
	const u32 base_flags = DRM_XE_EUDEBUG_EVENT_STATE_CHANGE;
	int err;

	mutex_lock(&d->lock);
	event = xe_eudebug_prepare_event(d, DRM_XE_EUDEBUG_EVENT_VM_BIND,
					 seqno, base_flags, sz);
	e = cast_event(e, event);

	e->vm_handle = vm_handle;
	e->flags = bind_flags;
	e->num_bind_ops = num_ops;

	err = xe_eudebug_queue_event(d, event);
	mutex_unlock(&d->lock);

	return err;
}

static int vm_bind_event(struct xe_eudebug *d,
			 struct xe_vm *vm,
			 u32 flags,
			 u32 num_ops,
			 u64 *seqno)
{
	int h_vm;

	/*
	 * Stamped at generation, see @events.seqno in xe_eudebug_types.h,
	 * and before the vm lookup: a vm handle still found here is destroyed
	 * with a later seqno than this bind. One already gone drops the bind
	 * with -ENOENT, see xe_eudebug_vm_bind_execute().
	 */
	*seqno = atomic64_inc_return(&d->events.seqno);

	h_vm = find_handle(d, XE_EUDEBUG_RES_TYPE_VM, vm);
	if (h_vm < 0)
		return h_vm;

	return send_vm_bind_event(d, h_vm, flags, num_ops, *seqno);
}

static int vm_bind_op_event(struct xe_eudebug *d,
			    const u32 flags,
			    const u64 bind_ref_seqno,
			    const struct xe_debug_data *debug_data)
{
	struct drm_xe_eudebug_event_vm_bind_op_debug_data *e;
	struct drm_xe_eudebug_event *event;
	const bool pseudo = debug_data->flags & DRM_XE_VM_BIND_DEBUG_DATA_FLAG_PSEUDO;
	/* NUL included, so that the debugger can read the tail as a string */
	const size_t path_sz = pseudo ? 0 : strlen(debug_data->pathname) + 1;
	const u32 sz = round_up(struct_size(e, pathname, path_sz), 8);
	u64 seqno;
	int err;

	/* A path of the size the bind extension accepts has to fit an event */
	BUILD_BUG_ON(sizeof(*e) +
		     sizeof_field(struct drm_xe_vm_bind_op_ext_debug_data, pathname) >
		     XE_EUDEBUG_EVENT_MAX_SIZE);

	seqno = atomic64_inc_return(&d->events.seqno);

	mutex_lock(&d->lock);
	event = xe_eudebug_prepare_event(d, DRM_XE_EUDEBUG_EVENT_VM_BIND_OP_DEBUG_DATA,
					 seqno, flags, sz);
	e = cast_event(e, event);

	e->vm_bind_ref_seqno = bind_ref_seqno;
	e->addr = debug_data->addr;
	e->range = debug_data->range;
	e->flags = debug_data->flags;
	e->offset = debug_data->offset;

	/*
	 * The event is sized to the path, and xe_eudebug_prepare_event() has
	 * zeroed it, so the terminator and any alignment padding are there
	 * without writing them.
	 */
	if (pseudo)
		e->pseudopath = debug_data->pseudopath;
	else
		memcpy(e->pathname, debug_data->pathname, path_sz - 1);

	err = xe_eudebug_queue_event(d, event);
	mutex_unlock(&d->lock);

	return err;
}

void xe_eudebug_ufence_init(struct xe_user_fence *ufence)
{
	spin_lock_init(&ufence->eudebug.lock);
	ufence->eudebug.debugger = NULL;
	ufence->eudebug.bind_ref_seqno = 0;
	ufence->eudebug.signalled_seqno = 0;
	INIT_WORK(&ufence->eudebug.worker, ufence_signal_worker);
}

void xe_eudebug_ufence_fini(struct xe_user_fence *ufence)
{
	struct xe_eudebug *d;

	/*
	 * A fence can die still holding its bind reference. A bind of debug
	 * data ops only has no page table work, and its fences are signalled
	 * by xe_vm_bind_ioctl() after xe_eudebug_vm_bind_execute() attached
	 * this one. In-fences are rejected up front for such a bind, so only
	 * an allocation failure in xe_sync_in_fence_get() can make that
	 * signalling fail, and then the fence is never signalled and nothing
	 * will ever track or ack it. There is no event to send for a fence
	 * that never signals, so just drop the reference.
	 *
	 * This is the release of the last fence reference, so nothing else
	 * can be looking at the fence any more.
	 */
	d = ufence->eudebug.debugger;
	if (!d)
		return;

	ufence->eudebug.debugger = NULL;

	xe_eudebug_put(d);
}

static int track_ufence(struct xe_eudebug *d,
			struct xe_user_fence *ufence,
			u64 bind_ref_seqno,
			bool *tracked)
{
	struct drm_xe_eudebug_event *event;
	struct drm_xe_eudebug_event_vm_bind_ufence *e;
	const u32 sz = sizeof(*e);
	const u32 flags = DRM_XE_EUDEBUG_EVENT_CREATE |
		DRM_XE_EUDEBUG_EVENT_NEED_ACK;
	struct xe_eudebug_ack *ack;
	struct rb_node *old;
	u64 seqno;
	int ret;

	*tracked = false;

	if (XE_WARN_ON(!bind_ref_seqno))
		return -EINVAL;

	seqno = atomic64_inc_return(&d->events.seqno);

	/*
	 * No __GFP_ACCOUNT: this runs in the fence worker, where it would not
	 * be charged to the debugger or the target anyway.
	 */
	ack = kzalloc_obj(*ack, GFP_KERNEL);
	if (!ack) {
		eu_dbg(d, "ack allocation fail");
		return -ENOMEM;
	}

	ack->seqno = seqno;
	ack->ts_insert = ktime_get();
	ack->ufence = ufence;

	__xe_sync_ufence_get(ufence);

	/*
	 * The ack and the event asking for it go in under one lock, so the
	 * debugger cannot ack a fence it has not been told about. Once the
	 * lock is dropped the ack may already be gone, so it is not touched
	 * after that.
	 */
	mutex_lock(&d->lock);
	old = rb_find_add(&ack->rb_node, &d->acks.tree, ack_insert_cmp);
	if (old) {
		mutex_unlock(&d->lock);
		xe_sync_ufence_put(ufence);
		kfree(ack);
		return -EEXIST;
	}

	*tracked = true;

	event = xe_eudebug_prepare_event(d, DRM_XE_EUDEBUG_EVENT_VM_BIND_UFENCE,
					 seqno, flags, sz);

	e = cast_event(e, event);
	e->vm_bind_ref_seqno = bind_ref_seqno;

	ret = xe_eudebug_queue_event(d, event);
	mutex_unlock(&d->lock);

	return ret;
}

/*
 * Signalling without an ack: the fence will not be tracked, so it must not
 * keep the debugger either. Drop the reference taken in
 * xe_eudebug_vm_bind_execute() now, as handle_ack() does for a tracked
 * fence, instead of leaving it to the fence destructor, which can be as
 * late as the vma the fence is attached to going away.
 */
static void ufence_drop_debugger(struct xe_user_fence *ufence)
{
	struct xe_eudebug *d;

	scoped_guard(spinlock, &ufence->eudebug.lock) {
		d = ufence->eudebug.debugger;
		ufence->eudebug.debugger = NULL;
		ufence->eudebug.bind_ref_seqno = 0;
		ufence->eudebug.signalled_seqno = 0;
	}

	if (d)
		xe_eudebug_put(d);
}

/**
 * xe_eudebug_ufence_track - Track the ufence for eudebug
 * @ufence : user fence that might be applicable to tracking
 *
 * If this user fence was part of bind sequence, we need
 * to track it so that we can hold the client signalling on behalf
 * of debugger and thus deliver event to debugger.
 *
 * Return: true debugger will track, false debugger not interested
 *
 */
bool xe_eudebug_ufence_track(struct xe_user_fence *ufence)
{
	struct xe_eudebug *d;
	u64 bind_ref_seqno;
	bool tracked = false;
	int ret;

	spin_lock(&ufence->eudebug.lock);
	d = ufence->eudebug.debugger;
	if (d && !kref_get_unless_zero(&d->ref))
		d = NULL;

	if (!d) {
		ufence->eudebug.bind_ref_seqno = 0;
		ufence->eudebug.signalled_seqno = 0;
	}
	/*
	 * Taken now: once the fence is in the ack tree, an ack or a
	 * disconnect clears this.
	 */
	bind_ref_seqno = ufence->eudebug.bind_ref_seqno;
	spin_unlock(&ufence->eudebug.lock);

	if (!d)
		return false;

	if (xe_eudebug_is_detached(d)) {
		/* Nothing will ack this fence any more */
		ufence_drop_debugger(ufence);
		xe_eudebug_put(d);
		return false;
	}

	ret = track_ufence(d, ufence, bind_ref_seqno, &tracked);
	if (ret) {
		/*
		 * If we failed before the ack made it into the tree, the
		 * disconnect below has nothing to release for this fence.
		 */
		if (!tracked)
			ufence_drop_debugger(ufence);

		xe_eudebug_disconnect(d, ret);
	}

	xe_eudebug_put(d);

	return tracked;
}

/*
 * The debug data entry a bind op adds or removes, and the event flag for
 * it, or NULL if the op is not a debug data op. vm_bind_ioctl_check_args()
 * requires the extension, so a debug data op always has its entry here.
 * Counting and sending both go through this, so that num_bind_ops always
 * matches the op events that follow.
 */
static const struct xe_debug_data *bind_op_debug_data(struct xe_vma_op *op,
						      u32 *flags)
{
	if (op->base.op != DRM_GPUVA_OP_DRIVER)
		return NULL;

	if (op->subop == XE_VMA_SUBOP_ADD_DEBUG_DATA) {
		*flags = DRM_XE_EUDEBUG_EVENT_CREATE;
		return op->modify_debug_data.added;
	}

	if (op->subop == XE_VMA_SUBOP_REMOVE_DEBUG_DATA) {
		*flags = DRM_XE_EUDEBUG_EVENT_DESTROY;
		return op->modify_debug_data.removed;
	}

	return NULL;
}

void xe_eudebug_vm_bind_execute(struct xe_vm *vm,
				struct xe_vma_ops *ops)
{
	struct xe_user_fence *ufence = NULL;
	struct xe_eudebug *d;
	struct xe_vma_op *op;
	unsigned int i;
	u64 bind_seqno = 0;
	u32 num_ops;
	int err;

	if (!xe_vm_in_fault_mode(vm))
		return;

	d = xe_eudebug_get(vm->xef);
	if (!d)
		return;

	for (i = 0; i < ops->num_syncs; i++) {
		struct xe_sync_entry *se = &ops->syncs[i];

		if (xe_sync_is_ufence(se)) {
			xe_assert(vm->xe, !ufence);
			ufence = se->ufence;
		}
	}

	num_ops = 0;
	list_for_each_entry(op, &ops->list, link) {
		u32 flags;

		if (bind_op_debug_data(op, &flags))
			num_ops++;
	}

	lockdep_assert_held(&vm->lock);

	if (!num_ops) {
		xe_eudebug_put(d);
		return;
	}

	err = vm_bind_event(d, vm,
			    ufence ? DRM_XE_EUDEBUG_EVENT_VM_BIND_FLAG_UFENCE : 0,
			    num_ops, &bind_seqno);
	if (err)
		goto out_err;

	list_for_each_entry(op, &ops->list, link) {
		const struct xe_debug_data *dd;
		u32 flags;

		dd = bind_op_debug_data(op, &flags);
		if (!dd)
			continue;

		err = vm_bind_op_event(d, flags, bind_seqno, dd);
		if (err)
			goto out_err;
	}

	/*
	 * Safe after the events: the bind's out-syncs, this user fence among
	 * them, are attached to its fence only in vm_bind_ioctl_ops_fini() or
	 * vm_bind_ioctl_signal_fences(), after this returns.
	 */
	if (ufence) {
		spin_lock(&ufence->eudebug.lock);
		kref_get(&d->ref);
		ufence->eudebug.debugger = d;
		ufence->eudebug.bind_ref_seqno = bind_seqno;
		spin_unlock(&ufence->eudebug.lock);
	}

out_err:
	/*
	 * -ENOENT is vm_bind_event() not finding the vm: a racing
	 * DRM_XE_VM_DESTROY has already removed it and told the debugger, so
	 * there is nothing left to report the bind against.
	 */
	if (err && err != -ENOENT)
		xe_eudebug_disconnect_async(d, err);

	xe_eudebug_put(d);
}

static int vm_discover_binds(struct xe_eudebug *d, struct xe_vm *vm,
			     unsigned int *ops_count)
{
	struct xe_debug_data *dd;
	struct list_head *pos;
	unsigned int count;
	u64 ref_seqno;
	int err;

	/*
	 * Only fault mode vms are announced to the debugger, so only those
	 * have a handle to reference here. Nothing stops a client adding
	 * debug data to another vm, and without this the bind event below
	 * would fail to resolve the vm and take down the whole discovery.
	 * Matches xe_eudebug_vm_bind_execute().
	 */
	if (!xe_vm_in_fault_mode(vm))
		return 0;

	/*
	 * Walked without vm->debug_data.lock. The caller holds the target's
	 * eudebug.ioctl_lock for write, and everything that adds to or
	 * removes from this list runs under DRM_XE_VM_BIND, which takes that
	 * same rwsem for read, so the list cannot change under us here.
	 */
	if (list_empty(&vm->debug_data.list))
		return 0;

	count = 0;
	list_for_each(pos, &vm->debug_data.list)
		count++;

	ref_seqno = 0;
	err = vm_bind_event(d, vm, 0, count, &ref_seqno);
	if (err) {
		eu_dbg(d, "vm_bind_event error %d\n", err);
		goto out_err;
	}

	list_for_each_entry(dd, &vm->debug_data.list, link) {
		err = vm_bind_op_event(d, DRM_XE_EUDEBUG_EVENT_CREATE, ref_seqno, dd);
		if (err) {
			eu_dbg(d, "vm_bind_op_event error %d\n", err);
			goto out_err;
		}
	}

	*ops_count += count;

	return 0;

out_err:
	/*
	 * The event helpers leave the disconnect to their caller. Do it before
	 * discovery lets the target's ioctls in again, as the other discovery
	 * events do.
	 */
	xe_eudebug_disconnect(d, err);

	return err;
}

/*
 * All the relevant ioctls that manipulate the xe_file resources eudebug
 * cares about are gated behind down_read(&xef->eudebug.ioctl_lock). The
 * caller holds it for write, which excludes all those ioctls and lets us
 * peek into the resource lists without taking their individual locks.
 */
static int discover_client(struct xe_eudebug *d, struct xe_file *xef)
{
	struct xe_exec_queue *q;
	struct xe_vm *vm;
	unsigned long i;
	unsigned int vm_count = 0, eq_count = 0, ops_count = 0;
	int err = 0;

	lockdep_assert_held_write(&xef->eudebug.ioctl_lock);

	eu_dbg(d, "Discovery start for %llu", d->session);

	/* vm lifetime guaranteed by the ioctl_lock */
	xa_for_each(&xef->vm.xa, i, vm) {
		/* Only fault mode vms are announced, see xe_eudebug_vm_create() */
		if (!xe_vm_in_fault_mode(vm))
			continue;

		err = vm_create_event(d, vm);
		if (err)
			goto out;
		vm_count++;

		err = vm_discover_binds(d, vm, &ops_count);
		if (err)
			goto out;
	}

	xa_for_each(&xef->exec_queue.xa, i, q) {
		if (!xe_engine_supports_eudebug(q->class))
			continue;

		err = exec_queue_create_event(d, xef, q);
		if (err)
			goto out;

		eq_count++;
	}

out:
	if (vm_count || eq_count || ops_count)
		eu_dbg(d, "Discovery found %u vms, %u exec_queues, %u bind_ops",
		       vm_count, eq_count, ops_count);

	eu_dbg(d, "Discovery end for %llu: %d", d->session, err);

	if (err < 0)
		xe_eudebug_disconnect(d, err);

	return err;
}

static int add_debugger(struct xe_device *xe, struct xe_eudebug *d,
			struct drm_file *target)
{
	struct xe_file *xef = target->driver_priv;

	guard(mutex)(&xe->eudebug.lock);

	if (!__xe_eudebug_is_enabled(xe))
		return -EOPNOTSUPP;

	if (xef->eudebug.debugger)
		return -EBUSY;

	scoped_guard(mutex, &d->lock)
		d->target.xef = xe_file_get(xef);
	d->target.pid = xef->pid;
	kref_get(&d->ref);
	scoped_guard(spinlock, &xef->eudebug.lock)
		xef->eudebug.debugger = d;

	xe->eudebug.attached++;

	do {
		d->session = ++xe->eudebug.session_count;
	} while (!d->session);

	return 0;
}

static int
xe_eudebug_attach(struct xe_device *xe, struct drm_file *parent_file,
		  struct xe_eudebug *d, u64 target_fd)
{
	struct drm_file *drm_file;
	struct xe_file *target_xef;
	int ret;

	if (XE_IOCTL_DBG(xe, target_fd > INT_MAX))
		return -EBADF;

	struct file *file __free(fput) = fget(target_fd);
	if (XE_IOCTL_DBG(xe, !file))
		return -EBADF;

	drm_file = file->private_data;
	if (XE_IOCTL_DBG(xe, !drm_file))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, parent_file->filp->f_op != file->f_op))
		return -EINVAL;

	target_xef = drm_file->driver_priv;
	if (XE_IOCTL_DBG(xe, !target_xef))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, xe != target_xef->xe))
		return -EINVAL;

	/*
	 * Keep the target's resource ioctls out from before the debugger is
	 * published until discovery has queued what already exists, so that
	 * each resource is reported exactly once: either here, or by the
	 * ioctl that creates it. Discovery relies on this to walk the
	 * resource lists unlocked, see discover_client(). The file reference
	 * keeps target_xef alive until we are done with it.
	 *
	 * This waits for the gated ioctls already in flight, which can stall
	 * in their user copies. Killable, so that the debugger can give up.
	 */
	ACQUIRE(rwsem_write_kill, ioctl_lock)(&target_xef->eudebug.ioctl_lock);
	ret = ACQUIRE_ERR(rwsem_write_kill, &ioctl_lock);
	if (ret)
		return ret;

	ret = add_debugger(xe, d, drm_file);
	if (XE_IOCTL_DBG(xe, ret))
		return ret;

	eu_dbg(d, "session %llu attached to %s", d->session,
	       parent_file == drm_file ? "self" : "remote");

	/* On failure, discovery has disconnected us already */
	return discover_client(d, target_xef);
}

static int xe_eudebug_release(struct inode *inode, struct file *file)
{
	struct xe_eudebug *d = file->private_data;
	struct drm_device *drm = &d->xe->drm;

	/*
	 * Let a pending disconnect record the error that broke the session.
	 * One queued after this flush finds the session already detached; it
	 * holds its own reference on d, and the final drm_dev_put() drains
	 * eudebug.wq before eudebug.lock is destroyed or xe is freed.
	 */
	flush_work(&d->disconnect_work);

	xe_eudebug_disconnect(d, 0);
	xe_eudebug_put(d);

	drm_dev_put(drm);

	return 0;
}

static bool __event_fifo_has_events(struct xe_eudebug *d)
{
	lockdep_assert_held(&d->lock);

	if (d->events.pending_occupied)
		return true;

	return kfifo_len(&d->events.fifo) > sizeof(struct drm_xe_eudebug_event);
}

static bool event_fifo_has_events(struct xe_eudebug *d)
{
	guard(mutex)(&d->lock);

	/* Allow all waiters to proceed to check their state */
	return __xe_eudebug_is_detached(d) || __event_fifo_has_events(d);
}

/*
 * wait_event_*() evaluates its condition with the task already marked as
 * sleeping, where the lock cannot be taken. wait_woken() lets us check
 * the condition while running, without losing a wakeup in between.
 *
 * Return: as wait_event_interruptible_timeout()
 */
static long wait_for_events(struct xe_eudebug *d, long timeout)
{
	DEFINE_WAIT_FUNC(wait, woken_wake_function);

	add_wait_queue(&d->events.write_done, &wait);
	while (!event_fifo_has_events(d)) {
		if (signal_pending(current)) {
			timeout = -ERESTARTSYS;
			break;
		}

		if (!timeout)
			break;

		timeout = wait_woken(&wait, TASK_INTERRUPTIBLE, timeout);
	}
	remove_wait_queue(&d->events.write_done, &wait);

	return timeout;
}

static __poll_t xe_eudebug_poll(struct file *file, poll_table *wait)
{
	struct xe_eudebug * const d = file->private_data;
	__poll_t ret = 0;

	poll_wait(file, &d->events.write_done, wait);

	guard(mutex)(&d->lock);

	if (__xe_eudebug_is_detached(d)) {
		/* Queued events went with the detach, READ_EVENT only fails */
		ret = EPOLLHUP;
		if (d->target.err)
			ret |= EPOLLERR;
	} else if (__event_fifo_has_events(d)) {
		ret = EPOLLIN;
	}

	return ret;
}

static void xe_eudebug_reader_clear(struct xe_eudebug *d)
{
	if (!d)
		return;

	guard(mutex)(&d->lock);
	d->events.reader_active = false;
}

DEFINE_FREE(reader_active, struct xe_eudebug *, xe_eudebug_reader_clear(_T))

static long xe_eudebug_read_event(struct xe_eudebug *d,
				  const u64 arg,
				  const bool wait)
{
	struct xe_device *xe = d->xe;
	struct drm_xe_eudebug_event __user * const user_orig =
		u64_to_user_ptr(arg);
	struct drm_xe_eudebug_event user_event;
	struct drm_xe_eudebug_event *pending;
	long ret = 0;
	int pending_len = 0;
	int fifo_ret;

	if (XE_IOCTL_DBG(xe, copy_from_user(&user_event, user_orig, sizeof(user_event))))
		return -EFAULT;

	if (XE_IOCTL_DBG(xe, user_event.type != DRM_XE_EUDEBUG_EVENT_READ))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, user_event.len < sizeof(*user_orig)))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, user_event.flags))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, user_event.seqno))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, user_event.reserved))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, xe_eudebug_is_detached(d)))
		return -ENOTCONN;

	scoped_guard(mutex, &d->lock) {
		if (d->events.reader_active)
			return -EBUSY;

		d->events.reader_active = true;
	}

	struct xe_eudebug *reader __free(reader_active) = d;

	/* XXX: define wait time in connect arguments ? */
	if (wait) {
		ret = wait_for_events(d, secs_to_jiffies(5));

		if (XE_IOCTL_DBG(xe, ret < 0))
			return ret;
	}

	mutex_lock(&d->lock);
	fifo_ret = event_fifo_pending(d, &pending);
	if (fifo_ret == 0) {
		if (user_event.len < pending->len) {
			pending_len = pending->len;
			ret = -EMSGSIZE;
		} else if (!access_ok(user_orig, pending->len)) {
			ret = -EFAULT;
		} else {
			eu_dbg(d, "event read: type=%u, flags=0x%x, seqno=%llu",
			       pending->type, pending->flags, pending->seqno);
			ret = 0;
		}
	} else if (fifo_ret == -ENOENT) {
		ret = wait ? -ETIMEDOUT : -EAGAIN;
	} else {
		ret = fifo_ret;		/* -ENOTCONN or -EIO */
	}
	mutex_unlock(&d->lock);

	/* disconnect takes xe->eudebug.lock, so do it only after dropping ours */
	if (fifo_ret == -EIO)
		xe_eudebug_disconnect(d, -EIO);

	if (ret == -EMSGSIZE) {
		if (XE_IOCTL_DBG(xe, put_user(pending_len, &user_orig->len)))
			ret = -EFAULT;
	}

	/*
	 * Copied without d->lock, so that faulting on the user pointer does not
	 * happen under it. Nothing else touches @events.pending meanwhile: only
	 * event_fifo_pending() writes it, only the reader marked by
	 * @events.reader_active calls that, and the event stays occupied until
	 * the copy has succeeded.
	 */
	if (!ret && __copy_to_user(user_orig, pending, pending->len))
		ret = -EFAULT;

	if (!ret) {
		mutex_lock(&d->lock);
		d->events.pending_occupied = false;
		mutex_unlock(&d->lock);
	}
	if (ret)
		eu_dbg(d, "event read=%ld", ret);

	return ret;
}

static long
xe_eudebug_ack_event_ioctl(struct xe_eudebug *d,
			   const u64 arg)
{
	struct drm_xe_eudebug_ack __user * const user_ptr =
		u64_to_user_ptr(arg);
	struct drm_xe_eudebug_ack user_arg;
	struct xe_eudebug_ack *ack;
	struct xe_device *xe = d->xe;

	if (XE_IOCTL_DBG(xe, copy_from_user(&user_arg,
					    user_ptr,
					    sizeof(user_arg))))
		return -EFAULT;

	if (XE_IOCTL_DBG(xe, user_arg.type))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, user_arg.flags))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, user_arg.reserved))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, xe_eudebug_is_detached(d)))
		return -ENOTCONN;

	ack = remove_ack(d, user_arg.seqno);
	if (XE_IOCTL_DBG(xe, !ack))
		return -EINVAL;

	handle_ack(d, ack, false);

	return 0;
}

/**
 * xe_eudebug_ioctl - Issue a command to eudebug interface
 *
 * @file : eudebug file (returned from connect)
 * @cmd : cmd
 * @arg : arguments depending on cmd
 *
 * Issue a eudebug command
 *
 * Return: 0 on success, negative error code on failure. -ENOTTY for an
 * unknown command.
 */
static long xe_eudebug_ioctl(struct file *file,
			     unsigned int cmd,
			     unsigned long arg)
{
	struct xe_eudebug * const d = file->private_data;
	long ret;

	switch (cmd) {
	case DRM_XE_EUDEBUG_IOCTL_READ_EVENT:
		ret = xe_eudebug_read_event(d, arg,
					    !(file->f_flags & O_NONBLOCK));
		break;
	case DRM_XE_EUDEBUG_IOCTL_ACK_EVENT:
		ret = xe_eudebug_ack_event_ioctl(d, arg);
		eu_dbg(d, "ioctl cmd=EVENT_ACK ret=%ld\n", ret);
		break;
	case DRM_XE_EUDEBUG_IOCTL_VM_OPEN:
		ret = xe_eudebug_vm_open_ioctl(d, arg);
		eu_dbg(d, "ioctl cmd=VM_OPEN ret=%ld\n", ret);
		break;
	case DRM_XE_EUDEBUG_IOCTL_EU_CONTROL:
		ret = xe_eudebug_eu_control(d, arg);
		eu_dbg(d, "ioctl cmd=EU_CONTROL ret=%ld\n", ret);
		break;
	default:
		ret = -ENOTTY;
	}

	return ret;
}

static const struct file_operations fops = {
	.owner		= THIS_MODULE,
	.release	= xe_eudebug_release,
	.poll		= xe_eudebug_poll,
	.unlocked_ioctl	= xe_eudebug_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

/*
 * The uapi tells userspace the attention bitmask sits 8 byte aligned within
 * the event, so it may be scanned as u32 or u64 words. That holds today
 * because the preceding members are u64, but a field added ahead of the
 * array could quietly break it, so pin it down here. Only the offset can
 * be: plain __u64 members are 4 byte aligned on i386.
 */
static_assert(offsetof(struct drm_xe_eudebug_event_eu_attention, bitmask) %
	      sizeof(__u64) == 0);

static int send_attention_event(struct xe_eudebug *d, struct xe_exec_queue *q,
				int lrc_idx, void *bitmap, unsigned int size,
				u64 seqno)
{
	struct drm_xe_eudebug_event_eu_attention *e;
	struct drm_xe_eudebug_event *event;
	const u32 sz = struct_size(e, bitmask, size);
	int h_queue, h_lrc;
	int ret;

	if (lrc_idx < 0 || lrc_idx >= q->width)
		return -EINVAL;

	h_queue = find_handle(d, XE_EUDEBUG_RES_TYPE_EXEC_QUEUE, q);
	if (h_queue < 0)
		return h_queue;

	h_lrc = find_handle(d, XE_EUDEBUG_RES_TYPE_LRC, q->lrc[lrc_idx]);
	if (h_lrc < 0)
		return h_lrc;

	mutex_lock(&d->lock);
	event = xe_eudebug_prepare_event(d, DRM_XE_EUDEBUG_EVENT_EU_ATTENTION,
					 seqno, DRM_XE_EUDEBUG_EVENT_STATE_CHANGE,
					 sz);

	e = cast_event(e, event);
	e->exec_queue_handle = h_queue;
	e->lrc_handle = h_lrc;
	e->bitmask_size = size;

	memcpy(e->bitmask, bitmap, size);
	ret = xe_eudebug_queue_event(d, event);
	mutex_unlock(&d->lock);

	return ret;
}

static int relay_gt_attention(struct xe_eudebug *d, struct xe_exec_queue *q,
			      struct xe_hw_engine *hwe, int lrc_idx)
{
	const u32 size = xe_gt_eu_attention_bitmap_size(q->gt);
	void *bitmask;
	u64 seqno;
	int ret;

	/* If we fail at this time, assume we manage to send eventually */
	bitmask = kvzalloc(size, GFP_KERNEL);
	if (!bitmask)
		return 0;

	/*
	 * Attention is state, so the event is stamped where that state is
	 * observed: as the bits are read. That is also before the handle
	 * lookups in send_attention_event(), so a handle still found there is
	 * destroyed with a later seqno. A round that ends up sending nothing
	 * leaves a gap in the numbering, which the uapi allows.
	 */
	seqno = atomic64_inc_return(&d->events.seqno);

	ret = xe_gt_eu_attention_bitmap(q->gt, bitmask, size);

	/*
	 * EU_ATT is gt wide, and q was looked up before reading it. Only if
	 * q is still the active context after the read are the bits its
	 * own. Otherwise drop the round, rather than relay attention of some
	 * other context under q's handles.
	 */
	if (!ret) {
		ret = xe_eudebug_check_lrc_active(hwe, q->lrc[lrc_idx]);
		if (ret == -EBUSY || ret == -ENOENT) {
			eu_dbg(d, "context switched while reading attention, skipped");
			ret = 0;
			goto out;
		}
	}

	if (!ret && !mem_is_zero(bitmask, size)) {
		ret = send_attention_event(d, q, lrc_idx, bitmask, size, seqno);

		if (ret == -ENOENT) {
			eu_dbg(d, "attention on a queue without handles, skipped");
			ret = 0;
		}

		/*
		 * Unlike the other events, attention is state, and it is sent
		 * again every round for as long as it lasts. A full fifo
		 * already holds unread copies of it, so drop this one rather
		 * than the debugger, and with it the target.
		 */
		if (ret == -ENOSPC) {
			eu_dbg(d, "event fifo full, attention skipped");
			ret = 0;
		}

		if (ret && !xe_eudebug_is_detached(d))
			xe_eudebug_disconnect(d, ret);
	}

out:
	kvfree(bitmask);

	return ret;
}

static void handle_attention_fail(struct xe_gt *gt, int gt_id, int ret)
{
	/*
	 * The owner of the attention cannot be resolved, but that covers two
	 * different things. The context may have switched out between reading
	 * the bits and looking it up, for instance after a debugger resumed
	 * its threads, and then there is nothing left to service. Or the
	 * threads are still waiting, in a workload that is not in debug mode,
	 * and nobody is ever going to answer them.
	 *
	 * The error tells the two apart no better than the bits do: a
	 * workload not in debug mode is not runalone either, so it fails the
	 * same lookup. Read the attention again instead. If it is gone, the
	 * scan raced something that serviced it; if it is still there, it is
	 * stuck and the gt has to be reset to get the engine back.
	 */
	if (!xe_gt_eu_threads_needing_attention(gt))
		return;

	/* TODO: error capture */
	drm_err_ratelimited(&gt_to_xe(gt)->drm,
			    "gt:%d unable to handle eu attention ret = %d\n",
			    gt_id, ret);

	xe_gt_reset_async(gt);
}

/*
 * Attention on a debuggable queue that nobody is going to service: its
 * client has no debugger, it was never attached or it detached while
 * threads were halted, or the queue is already dead. The gt still has to
 * be reset to get the engine back. But userspace did this on its own, so
 * it is not an error, and the reset logs itself already.
 *
 * TODO: recover orphaned threads without a full gt reset.
 */
static void handle_attention_no_debugger(struct xe_gt *gt, int gt_id)
{
	/* Same race as in handle_attention_fail() */
	if (!xe_gt_eu_threads_needing_attention(gt))
		return;

	drm_dbg(&gt_to_xe(gt)->drm,
		"gt:%d eu attention with no debugger attached, resetting\n",
		gt_id);

	xe_gt_reset_async(gt);
}

/*
 * Forcewake not acking, or a read that did not land because the device is
 * suspending or mid-reset, says nothing about the attention itself. A gt
 * reset over it would throw away threads a debugger is holding, so look
 * again next round instead.
 */
static bool attention_error_is_transient(int err)
{
	return err == -ETIMEDOUT || err == -EIO;
}

/*
 * Resolve the queue that raised attention on @gt and the debugger of its
 * client, once, and relay the attention to it. The debugger being absent
 * is decided here, before anything is sent, and not inferred afterwards
 * from how sending failed.
 */
static void handle_gt_attention(struct xe_gt *gt, int gt_id)
{
	struct xe_exec_queue *q;
	struct xe_hw_engine *hwe;
	struct xe_eudebug *d;
	int ret, lrc_idx;

	q = xe_gt_runalone_active_queue_get(gt, &hwe, &lrc_idx);
	if (IS_ERR(q)) {
		if (!attention_error_is_transient(PTR_ERR(q)))
			handle_attention_fail(gt, gt_id, PTR_ERR(q));
		return;
	}

	/*
	 * A killed, banned or reset queue can stay resident with halted
	 * threads. It is going away and nothing can be resumed on it, so do
	 * not relay its attention to a debugger, just get the engine back.
	 */
	if (q->ops->reset_status(q)) {
		xe_exec_queue_put(q);
		handle_attention_no_debugger(gt, gt_id);
		return;
	}

	d = xe_eudebug_get_nolock(q->vm->xef);
	if (!d) {
		xe_exec_queue_put(q);
		handle_attention_no_debugger(gt, gt_id);
		return;
	}

	/*
	 * A queue discovery has not reached yet has no handle, and
	 * relay_gt_attention() skips it until the next round.
	 */
	ret = relay_gt_attention(d, q, hwe, lrc_idx);

	/* Detached under us: sending failing is a consequence, not a cause */
	if (ret && xe_eudebug_is_detached(d)) {
		xe_eudebug_put(d);
		xe_exec_queue_put(q);
		handle_attention_no_debugger(gt, gt_id);
		return;
	}

	xe_eudebug_put(d);
	xe_exec_queue_put(q);

	if (ret && !attention_error_is_transient(ret))
		handle_attention_fail(gt, gt_id, ret);
}

/*
 * A gt reset is in flight from the moment xe_gt_reset_async() marks GuC
 * submission stopped until the restart at the end of gt_reset_worker()
 * starts it again. The attention poll takes forcewake and does steered
 * reads on every dss, none of which may race a reset of any gt on the
 * device, so it has to stay out for that whole window.
 */
static bool attention_poll_reset_in_flight(struct xe_device *xe)
{
	struct xe_gt *gt;
	u8 id;

	if (xe_device_is_in_reset(xe))
		return true;

	for_each_gt(gt, xe, id) {
		if (xe_guc_read_stopped(&gt->uc.guc))
			return true;

		if (work_busy(&gt->reset.worker))
			return true;
	}

	return false;
}

static void attention_poll_work(struct work_struct *work)
{
	struct xe_device *xe = container_of(work, typeof(*xe),
					    eudebug.attention_dwork.work);
	const unsigned int poll_interval_ms = 100;
	long delay = msecs_to_jiffies(poll_interval_ms);
	bool polled = false;
	struct xe_gt *gt;
	u8 gt_id;

	scoped_guard(mutex, &xe->eudebug.lock) {
		if (!xe->eudebug.send_attentions)
			return;
	}

	/* Skip this round and look again at the poll interval */
	if (attention_poll_reset_in_flight(xe))
		goto requeue;

	if (xe_pm_runtime_get_if_active(xe)) {
		for_each_gt(gt, xe, gt_id) {
			if (gt->info.type != XE_GT_TYPE_MAIN)
				continue;

			if (!xe_gt_eu_threads_needing_attention(gt))
				continue;

			handle_gt_attention(gt, gt_id);
		}

		xe_pm_runtime_put(xe);
	}

	polled = true;

requeue:
	mutex_lock(&xe->eudebug.lock);

	/*
	 * Poll fast while the device carries any debuggable exec queue,
	 * whether or not a debugger is attached to its client. Attention has
	 * to be noticed with low latency to be worth anything, and for an
	 * offline capture there is no debugger to key off at all.
	 *
	 * Poll fast for an attached debugger too, even with no debuggable
	 * queue: attention from a workload that is not in debug mode has to
	 * be spotted and the gt reset, and a debugger is the one waiting for
	 * that to happen.
	 *
	 * Decided under the lock that queues and debuggers are added under,
	 * so one that arrives afterwards wakes the poll, see
	 * xe_eudebug_track_exec_queue().
	 */
	if (polled && list_empty(&xe->eudebug.targets) && !xe->eudebug.attached)
		delay = round_jiffies_up_relative(5 * HZ);

	if (xe->eudebug.send_attentions)
		queue_delayed_work(xe->eudebug.attention_wq,
				   &xe->eudebug.attention_dwork, delay);

	mutex_unlock(&xe->eudebug.lock);
}

/*
 * The cancel is deliberately the async one. This runs under
 * xe->eudebug.lock and attention_poll_work() takes that same lock, so
 * waiting for the worker here would deadlock.
 *
 * Clearing send_attentions is therefore what actually stops the poll: the
 * worker checks it under the lock before each round and before rearming,
 * so the cancel only has to take out a queued run.
 *
 * A round already past that check can still finish after the disable has
 * returned. Disabling requires that no debugger is attached and no
 * debuggable exec queue exists, so the round has nothing to relay, and
 * the most it can do is queue a gt reset, which eudebug_hw_update() does
 * anyway. Only a PF has to wait it out, before VFs may be enabled, and
 * xe_eudebug_enable() does that once the lock is dropped.
 */
static void xe_eudebug_attention_poll_stop(struct xe_device *xe)
{
	lockdep_assert_held(&xe->eudebug.lock);

	xe->eudebug.send_attentions = false;
	cancel_delayed_work(&xe->eudebug.attention_dwork);
}

static void xe_eudebug_attention_poll_start(struct xe_device *xe)
{
	lockdep_assert_held(&xe->eudebug.lock);

	xe->eudebug.send_attentions = true;
	mod_delayed_work(xe->eudebug.attention_wq, &xe->eudebug.attention_dwork, 0);
}

/*
 * Tell lockdep up front where the lock sits, so that a violation is
 * reported on the first run rather than once both paths have been seen.
 * It is taken under the vm reservation of a vm bind, and mmap_lock ranks
 * above dma_resv, so touching user memory under it is caught. Reclaim
 * never takes it, so allocating under it is fine.
 */
static void xe_eudebug_lock_prime(struct xe_eudebug *d)
{
	struct dma_resv resv;

	if (!IS_ENABLED(CONFIG_LOCKDEP))
		return;

	dma_resv_init(&resv);
	dma_resv_lock(&resv, NULL);
	mutex_lock(&d->lock);
	fs_reclaim_acquire(GFP_KERNEL);
	fs_reclaim_release(GFP_KERNEL);
	mutex_unlock(&d->lock);
	dma_resv_unlock(&resv);
	dma_resv_fini(&resv);
}

static int
xe_eudebug_connect(struct xe_device *xe,
		   struct drm_file *drm_file,
		   struct drm_xe_eudebug_connect *param)
{
	const u64 known_open_flags = 0;
	struct xe_eudebug *d;
	struct file *file;
	int fd, err;

	if (XE_IOCTL_DBG(xe, param->extensions))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, param->flags & ~known_open_flags))
		return -EINVAL;

	if (XE_IOCTL_DBG(xe, param->reserved))
		return -EINVAL;

	if (!xe_eudebug_is_enabled(xe))
		return -EOPNOTSUPP;

	d = kzalloc_obj(*d, GFP_KERNEL | __GFP_ACCOUNT);
	if (XE_IOCTL_DBG(xe, !d))
		return -ENOMEM;

	d->xe = xe;

	kref_init(&d->ref);
	mutex_init(&d->lock);
	xe_eudebug_lock_prime(d);
	init_waitqueue_head(&d->events.write_done);

	INIT_WORK(&d->disconnect_work, disconnect_work_fn);

	d->acks.tree = RB_ROOT;

	err = xe_eudebug_resources_init(d);
	if (XE_IOCTL_DBG(xe, err)) {
		mutex_destroy(&d->lock);
		kfree(d);
		return err;
	}

	d->events.pending = kvzalloc(XE_EUDEBUG_EVENT_MAX_SIZE,
				     GFP_KERNEL | __GFP_ACCOUNT);
	if (!d->events.pending) {
		err = -ENOMEM;
		goto err_put;
	}

	d->events.staging = kvzalloc(XE_EUDEBUG_EVENT_MAX_SIZE,
				     GFP_KERNEL | __GFP_ACCOUNT);
	if (!d->events.staging) {
		err = -ENOMEM;
		goto err_put;
	}

	d->events.fifo_buf = kvmalloc(XE_EUDEBUG_FIFO_SIZE,
				      GFP_KERNEL | __GFP_ACCOUNT);
	if (!d->events.fifo_buf) {
		err = -ENOMEM;
		goto err_put;
	}

	err = kfifo_init(&d->events.fifo, d->events.fifo_buf, XE_EUDEBUG_FIFO_SIZE);
	if (XE_IOCTL_DBG(xe, err))
		goto err_put;

	err = xe_eudebug_attach(xe, drm_file, d, param->fd);
	if (XE_IOCTL_DBG(xe, err))
		goto err_put;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		err = fd;
		goto err_detach;
	}

	file = anon_inode_getfile("[xe_eudebug]", &fops, d, 0);
	if (IS_ERR(file)) {
		err = PTR_ERR(file);
		goto err_fd;
	}

	xe_eudebug_hw_init(d);

	/*
	 * add_debugger() dropped eudebug.lock, and the target closing its
	 * fd since then detaches us and lets a disable run to completion,
	 * lockdown release included, or the device got unbound. Starting the
	 * poll regardless would leave it reading gt registers with eudebug
	 * off and VFs allowed, or after they are unmapped.
	 */
	scoped_guard(mutex, &xe->eudebug.lock) {
		if (__xe_eudebug_is_enabled(xe))
			xe_eudebug_attention_poll_start(xe);
	}

	eu_dbg(d, "connected session %llu", d->session);

	drm_dev_get(&xe->drm);

	fd_install(fd, file);

	return fd;

err_fd:
	put_unused_fd(fd);
err_detach:
	xe_eudebug_detach(d, err);
err_put:
	xe_eudebug_put(d);

	return err;
}

void xe_eudebug_file_close(struct xe_file *xef)
{
	struct xe_eudebug *d;

	down_write(&xef->eudebug.ioctl_lock);

	d = __xe_eudebug_get(xef);
	if (d) {
		xe_eudebug_detach(d, 0);
		xe_eudebug_put(d);
	}

	up_write(&xef->eudebug.ioctl_lock);
}

struct eudebug_hw_update {
	struct work_struct work;
	struct xe_gt *gt;
	bool enable;
};

static void eudebug_hw_update_work(struct work_struct *w)
{
	struct eudebug_hw_update *u = container_of(w, typeof(*u), work);
	struct xe_gt *gt = u->gt;
	int i;

	for (i = 0; i < ARRAY_SIZE(gt->hw_engines); i++) {
		if (!(gt->info.engine_mask & BIT(i)))
			continue;

		xe_eudebug_init_hw_engine(&gt->hw_engines[i], u->enable);
	}

	/*
	 * If a reset is already pending this does not queue another one,
	 * but that reset is queued behind us and applies the new state.
	 */
	xe_gt_reset_async(gt);
}

/*
 * The new state only reaches the hardware through a reset applying
 * hwe->reg_sr. Update the lists from gt->ordered_wq, which is where
 * gt_reset_worker() runs, so that no reset can be walking them meanwhile,
 * and so that a reset already in flight, which would make
 * xe_gt_reset_async() a no-op, has either finished before the update or
 * runs after it.
 */
static void eudebug_hw_update(struct xe_gt *gt, bool enable)
{
	struct eudebug_hw_update u = {
		.gt = gt,
		.enable = enable,
	};

	INIT_WORK_ONSTACK(&u.work, eudebug_hw_update_work);
	queue_work(gt->ordered_wq, &u.work);
	flush_work(&u.work);
	destroy_work_on_stack(&u.work);

	flush_work(&gt->reset.worker);
}

static int __xe_eudebug_enable(struct xe_device *xe, bool enable,
			       bool *end_lockdown)
{
	struct xe_gt *gt;
	int ret;
	u8 id;

	guard(mutex)(&xe->eudebug.lock);

	if (xe->eudebug.cap_state == XE_EUDEBUG_CAP_NOT_SUPPORTED)
		return -EPERM;

	if (!enable && xe->eudebug.attached)
		return -EBUSY;

	/*
	 * A debuggable queue keeps its runalone and debug state for as long
	 * as it lives, so do not drop the interface from under it.
	 */
	if (!enable && !list_empty(&xe->eudebug.targets))
		return -EBUSY;

	if (enable == __xe_eudebug_is_enabled(xe))
		return 0;

	/* Lock VFs out first, so that a refusal leaves nothing to take back */
	if (enable && IS_SRIOV_PF(xe)) {
		ret = xe_sriov_pf_lockdown(xe);
		if (ret) {
			drm_dbg(&xe->drm, "Can't enable eudebug: VFs are enabled\n");
			return ret;
		}
	}

	/*
	 * eudebug and OA are mutually exclusive: both own EU state, see
	 * xe_oa_stream_open_ioctl_locked(). Publish the new state before
	 * looking for streams, and take it back if one is found. An OA open
	 * racing this is then either seen here, because it took the gt_lock
	 * first and published its stream, or sees eudebug enabled under that
	 * same lock and is refused.
	 */
	if (enable) {
		set_cap_state(xe, XE_EUDEBUG_CAP_ENABLED);
		if (xe_oa_stream_active(xe)) {
			set_cap_state(xe, XE_EUDEBUG_CAP_DISABLED);
			/* Nothing was started that the lockdown has to outlive */
			if (IS_SRIOV_PF(xe))
				xe_sriov_pf_end_lockdown(xe);
			drm_dbg(&xe->drm, "Can't enable eudebug: OA stream is open\n");
			return -EBUSY;
		}
	}

	xe_pm_runtime_get(xe);
	for_each_gt(gt, xe, id) {
		/* No engine there to program, so no reason to reset it */
		if (xe_gt_is_media_type(gt))
			continue;

		eudebug_hw_update(gt, enable);
	}
	xe_pm_runtime_put(xe);

	set_cap_state(xe, enable ?
		      XE_EUDEBUG_CAP_ENABLED : XE_EUDEBUG_CAP_DISABLED);

	if (enable) {
		xe_eudebug_attention_poll_start(xe);
	} else {
		xe_eudebug_attention_poll_stop(xe);
		/*
		 * The lockdown must outlive the attention worker: it reads GT
		 * mmio, and VFs must not be enabled while it does. Stopping it
		 * for good needs a synchronous cancel, which cannot happen
		 * under eudebug.lock because the worker takes that same lock.
		 * Hand the release to the caller, which runs after we drop it.
		 */
		*end_lockdown = IS_SRIOV_PF(xe);
	}

	return 0;
}

static int xe_eudebug_enable(struct xe_device *xe, bool enable)
{
	bool end_lockdown = false;
	int ret;

	ret = __xe_eudebug_enable(xe, enable, &end_lockdown);
	if (ret || !end_lockdown)
		return ret;

	/*
	 * eudebug.lock is dropped by now, so the worker can finish and this
	 * cannot deadlock against it. Only once it is truly stopped is it
	 * safe to let VFs be enabled again.
	 */
	cancel_delayed_work_sync(&xe->eudebug.attention_dwork);

	/*
	 * A debugger detached before the disable may still be in a vm
	 * fsync() cache flush, writing gt registers. A flush only starts
	 * under flush_lock, after checking for the detach, so taking it once
	 * waits out the last one.
	 */
	mutex_lock(&xe->eudebug.flush_lock);
	mutex_unlock(&xe->eudebug.flush_lock);

	/*
	 * An enable may have got in between dropping eudebug.lock and the
	 * cancel, and the cancel then took out the poll it queued. That
	 * enable holds a lockdown of its own, so only the poll needs putting
	 * back.
	 */
	scoped_guard(mutex, &xe->eudebug.lock) {
		if (__xe_eudebug_is_enabled(xe))
			xe_eudebug_attention_poll_start(xe);
	}

	xe_sriov_pf_end_lockdown(xe);

	return 0;
}

static ssize_t enable_eudebug_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));

	return sysfs_emit(buf, "%u\n", xe_eudebug_is_enabled(xe));
}

static ssize_t enable_eudebug_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct xe_device *xe = pdev_to_xe_device(to_pci_dev(dev));
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	ret = xe_eudebug_enable(xe, enable);
	if (ret)
		return ret;

	return count;
}

static DEVICE_ATTR_RW(enable_eudebug);

static void xe_eudebug_sysfs_fini(void *arg)
{
	struct xe_device *xe = arg;
	struct drm_device *dev = &xe->drm;

	sysfs_remove_file(&dev->dev->kobj,
			  &dev_attr_enable_eudebug.attr);
}

/*
 * xe_eudebug_fini() only runs at the final drm_dev_put(), which an open
 * file, or a debugger connection, can hold off long past unbind. devm
 * teardown unmaps the registers the poll reads well before that, and the
 * device is left runtime active, so stop the poll at unbind.
 *
 * devm actions unwind in reverse, so the sysfs knob is gone by now. But
 * xe ioctls do not hold off unplug, and a connect already past its entry
 * check can still start the poll. It only does so under eudebug.lock with
 * eudebug enabled, so mark it disabled under that lock first.
 */
static void xe_eudebug_attention_fini(void *arg)
{
	struct xe_device *xe = arg;

	scoped_guard(mutex, &xe->eudebug.lock) {
		set_cap_state(xe, XE_EUDEBUG_CAP_DISABLED);
		xe_eudebug_attention_poll_stop(xe);
	}

	cancel_delayed_work_sync(&xe->eudebug.attention_dwork);
}

static void xe_eudebug_fini(struct drm_device *dev, void *__unused)
{
	struct xe_device *xe = to_xe_device(dev);

	xe_assert(xe, !xe->eudebug.attached);
	xe_assert(xe, list_empty(&xe->eudebug.targets));

	scoped_guard(mutex, &xe->eudebug.lock)
		xe_eudebug_attention_poll_stop(xe);
	cancel_delayed_work_sync(&xe->eudebug.attention_dwork);
}

static void xe_eudebug_lock_fini(struct drm_device *dev, void *__unused)
{
	mutex_destroy(&to_xe_device(dev)->eudebug.lock);
}

void xe_eudebug_init_early(struct xe_device *xe)
{
	INIT_LIST_HEAD(&xe->eudebug.targets);
	INIT_DELAYED_WORK(&xe->eudebug.attention_dwork, attention_poll_work);

	/*
	 * Not drmm_mutex_init(), which can fail and leave the lock destroyed:
	 * the state is read under it from here on. Nothing can reach the
	 * device yet, so the state itself is set without it. Without the
	 * release action the lock is merely never destroyed, which only
	 * costs the mutex debug checks.
	 */
	mutex_init(&xe->eudebug.lock);
	if (drmm_add_action(&xe->drm, xe_eudebug_lock_fini, NULL))
		drm_dbg(&xe->drm, "eudebug lock will not be destroyed\n");

	if (GRAPHICS_VER(xe) >= 35) {
		/* debug register layouts are only known up to Xe3 */
		drm_dbg(&xe->drm, "eudebug not supported on graphics version %u\n",
			GRAPHICS_VER(xe));
		xe->eudebug.cap_state = XE_EUDEBUG_CAP_NOT_SUPPORTED;
	} else {
		xe->eudebug.cap_state = XE_EUDEBUG_CAP_DISABLED;
	}
}

void xe_eudebug_init(struct xe_device *xe)
{
	struct drm_device *dev = &xe->drm;
	struct workqueue_struct *wq;
	int err;

	/* early init failed */
	if (xe->eudebug.cap_state == XE_EUDEBUG_CAP_NOT_SUPPORTED)
		return;

	if (IS_SRIOV_VF(xe)) {
		drm_dbg(&xe->drm, "eudebug not available in SR-IOV VF mode\n");
		goto out_not_supported;
	}

	wq = alloc_workqueue("xe-eudebug", WQ_UNBOUND, 0);
	if (!wq) {
		err = -ENOMEM;
		goto out_err;
	}

	err = drmm_add_action_or_reset(dev, __drmm_workqueue_release, wq);
	if (err)
		goto out_err;
	xe->eudebug.wq = wq;

	/*
	 * Freezable, so that system suspend drains the poll before any gt
	 * is suspended, and holds it off until everything has resumed.
	 */
	wq = drmm_alloc_ordered_workqueue(dev, "xe-eudebug-attn", WQ_FREEZABLE);
	if (IS_ERR(wq)) {
		err = PTR_ERR(wq);
		goto out_err;
	}
	xe->eudebug.attention_wq = wq;

	err = drmm_add_action_or_reset(&xe->drm, xe_eudebug_fini, NULL);
	if (err)
		goto out_err;

	err = devm_add_action_or_reset(dev->dev, xe_eudebug_attention_fini, xe);
	if (err)
		goto out_err;

	err = devm_add_action_or_reset(dev->dev, xe_eudebug_sysfs_fini, xe);
	if (err)
		goto out_err;

	err = drmm_mutex_init(dev, &xe->eudebug.flush_lock);
	if (err)
		goto out_err;

	/*
	 * Last: once the attribute exists it can enable us, and nothing may
	 * fail and overwrite cap_state after that. Removing a file that was
	 * never created is a no-op, so the remove action can go first.
	 */
	err = sysfs_create_file(&dev->dev->kobj,
				&dev_attr_enable_eudebug.attr);
	if (err)
		goto out_err;

	return;

out_err:
	drm_warn(&xe->drm, "eudebug disabled, init fail: %d\n", err);

out_not_supported:
	scoped_guard(mutex, &xe->eudebug.lock)
		set_cap_state(xe, XE_EUDEBUG_CAP_NOT_SUPPORTED);
}

/**
 * xe_eudebug_track_exec_queue - Make an exec queue findable on attention
 * @q: The exec queue
 *
 * Adds a debuggable exec queue into the device wide target list, so that
 * the attention handling can resolve the hardware context that raised
 * attention back to the exec queue owning it. Membership does not depend
 * on a debugger being attached to the owning client.
 *
 * Must be called only after the queue is fully initialized, as the lookup
 * dereferences the lrc array of every queue it walks.
 *
 * Return: 0 on success, -EPERM if eudebug got disabled since the queue was
 * made debuggable.
 */
int xe_eudebug_track_exec_queue(struct xe_exec_queue *q)
{
	struct xe_device *xe = gt_to_xe(q->gt);

	if (!xe_exec_queue_is_debuggable(q))
		return 0;

	guard(mutex)(&xe->eudebug.lock);

	/*
	 * The property checked the enabled state, but a disable may have run
	 * since. That refuses while queues are tracked, so look again under
	 * the lock it checks under, or this one would slip in behind it.
	 */
	if (!__xe_eudebug_is_enabled(xe))
		return -EPERM;

	if (list_empty(&q->eudebug.target_link))
		list_add_tail(&q->eudebug.target_link, &xe->eudebug.targets);

	/*
	 * Attention polling falls back to a lazy interval while the device
	 * carries nothing debuggable. A queue that arrives during such a
	 * sleep would have to wait it out before any attention of its own
	 * is noticed, which is long enough for the job timeout to kill the
	 * workload first. Wake the poll instead.
	 *
	 * attention_poll_work() picks its delay and rearms under this lock,
	 * so the wakeup always lands after that decision. A stopped poll
	 * returns at its own guard.
	 *
	 * The worker takes eudebug.lock itself, but mod_delayed_work() only
	 * queues it, so doing this under the lock cannot deadlock.
	 */
	mod_delayed_work(xe->eudebug.attention_wq,
			 &xe->eudebug.attention_dwork, 0);

	return 0;
}

/**
 * xe_eudebug_untrack_exec_queue - Remove an exec queue from the target list
 * @q: The exec queue
 *
 * Reverses xe_eudebug_track_exec_queue(). Safe to call on a queue that was
 * never tracked, and safe to repeat.
 */
void xe_eudebug_untrack_exec_queue(struct xe_exec_queue *q)
{
	struct xe_device *xe = gt_to_xe(q->gt);

	if (!xe_exec_queue_is_debuggable(q))
		return;

	guard(mutex)(&xe->eudebug.lock);

	list_del_init(&q->eudebug.target_link);
}

/**
 * xe_eudebug_connect_ioctl - Connect to eudebug interface
 * @dev : DRM device
 * @data : ioctl data, (struct drm_xe_eudebug_connect)
 * @file : DRM file
 *
 * Connect to the eudebug interface.
 *
 * Return: eudebug filedesriptor on success, negative error code on failure.
 *
 */
int xe_eudebug_connect_ioctl(struct drm_device *dev,
			     void *data,
			     struct drm_file *file)
{
	struct xe_device *xe = to_xe_device(dev);
	struct drm_xe_eudebug_connect * const param = data;

	return xe_eudebug_connect(xe, file, param);
}

#if IS_ENABLED(CONFIG_DRM_XE_KUNIT_TEST)
#include "tests/xe_eudebug_test.c"
#endif
