// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora Ltd */
/* Copyright 2025 Arm ltd. */

#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_managed.h>
#include <drm/panthor_drm.h>
#include <drm/drm_print.h>
#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>

#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_gpu_regs.h"
#include "panthor_perf.h"

/**
 * PANTHOR_PERF_COUNTERS_PER_BLOCK - On CSF architectures pre-11.x, the number of counters
 * per block was hardcoded to be 64. Arch 11.0 onwards supports the PRFCNT_FEATURES GPU register,
 * which indicates the same information.
 */
#define PANTHOR_PERF_COUNTERS_PER_BLOCK (64)

/**
 * PANTHOR_HW_COUNTER_SIZE - The size of a hardware counter in the FW ring buffer.
 */
#define PANTHOR_HW_COUNTER_SIZE (sizeof(u32))

#define MAX_SESSIONS_PER_FILE 1

#define SESSION_REGISTERED XA_MARK_1

/**
 * PANTHOR_PERF_EM_BITS - Number of bits in a user-facing enable mask. This must correspond
 *                        to the maximum number of counters available for selection on the newest
 *                        Mali GPUs (128 as of the Mali-Gx15).
 */
#define PANTHOR_PERF_EM_BITS (2 * BITS_PER_TYPE(u64))

enum panthor_perf_session_state {
	/** @PANTHOR_PERF_SESSION_STOPPED: The session cannot sample. It starts out stopped. */
	PANTHOR_PERF_SESSION_STOPPED = 0,

	/** @PANTHOR_PERF_SESSION_STARTING: The session has not yet been started and is in the
	 *				    process of handling the clearing sample.
	 */
	PANTHOR_PERF_SESSION_STARTING,

	/** @PANTHOR_PERF_SESSION_ACTIVE: The session is active and can be used for sampling. */
	PANTHOR_PERF_SESSION_ACTIVE,

	/** @PANTHOR_PERF_SESSION_STOPPING: The session is currently stopping. After emitting the
	 *				    next sample, it will transition to inactive.
	 */
	PANTHOR_PERF_SESSION_STOPPING,

	/** @PANTHOR_PERF_SESSION_DESTROY: The session is removed from the pool list and its
	 *				   ID can be re-used.
	 */
	PANTHOR_PERF_SESSION_DESTROY,
};

struct panthor_perf_enable_masks {
	/**
	 * @mask: Array of bitmasks indicating the counters userspace requested, where
	 *        one bit represents a single counter. Used to build the firmware configuration
	 *        and ensure that userspace clients obtain only the counters they requested.
	 */
	DECLARE_BITMAP(mask[DRM_PANTHOR_PERF_BLOCK_MAX], PANTHOR_PERF_EM_BITS);
};

struct panthor_perf_counter_block {
	struct drm_panthor_perf_block_header header;
	u64 counters[];
};

struct panthor_perf_bo {
	struct drm_gem_object *obj;
	void *vaddr;
};

struct panthor_perf_session {
	/** @state_lock: Protects session state, sample flags and pending requests. */
	spinlock_t state_lock;

	/** @state: The current state of the session. */
	enum panthor_perf_session_state state;

	/** @overflow: The session is affected by a FW ring buffer overflow. */
	bool overflow;

	/**  @insert_idx: The insert index in the user-visible buffer for the current session. */
	u64 insert_idx;

	/**
	 * @accum_idx: Insert index of the populated slot. When this matches @insert_idx,
	 *             accumulate into that slot; otherwise populate a new slot.
	 */
	u64 accum_idx;

	/** @pending_sample: Whether this session has a sample requested on it. */
	bool pending_sample;

	/** @sample_flags: Accumulated @drm_panthor_perf_sample_flags for the pending sample. */
	u32 sample_flags;

	/** @sample_start_ns: Sample request time, obtained from a monotonic raw clock. */
	u64 sample_start_ns;

	/**
	 * @user_data: Opaque handle passed in when starting a session, requesting a sample (for
	 *             manual sampling sessions only) and when stopping a session. This handle
	 *             allows the disambiguation of a sample in the ringbuffer.
	 */
	u64 user_data;

	/**
	 * @eventfd: Event file descriptor context used to signal userspace of a new sample
	 *           being emitted.
	 */
	struct eventfd_ctx *eventfd;

	/**
	 * @enabled_counters: This session's requested counters. Note that these cannot change
	 *                    for the lifetime of the session.
	 */
	struct panthor_perf_enable_masks enabled_counters;

	/** @ringbuf_slots: Power-of-two slot count in the user-facing ringbuffer. */
	size_t ringbuf_slots;

	/** @ring_buf: BO and mapping for the userspace ringbuffer. */
	struct panthor_perf_bo ring_buf;

	/**
	 * @control_buf: BO and mapping for the insert and extract indices.
	 */
	struct panthor_perf_bo control_buf;

	/** @control: The mapped insert and extract indices. */
	struct drm_panthor_perf_ringbuf_control *control;

	/** @samples: The mapping of the @ring_buf into the kernel's VA space. */
	u8 *samples;

	/**
	 * @sessions: The list node tracking all registered sessions.
	 */
	struct list_head sessions;

	/**
	 * @ref: Session reference count. The sample delivery to userspace is asynchronous, meaning
	 *       the lifetime of the session must extend at least until the sample is exposed to
	 *       userspace.
	 */
	struct kref ref;
};

struct panthor_perf {
	/** @info: Pointer to the previously initialized perf info. */
	struct drm_panthor_perf_info *info;

	/** @op_lock: Serializes high-level session operations. */
	struct mutex op_lock;
};

struct panthor_perf_pool {
	/** @xa: Xarray used to manage session handles. */
	struct xarray xa;

	/** @next: Next handle to allocate. */
	u32 next;
};

static size_t get_annotated_block_size(size_t counters_per_block)
{
	return struct_size_t(struct panthor_perf_counter_block, counters, counters_per_block);
}

static size_t session_get_sample_size(const struct drm_panthor_perf_info *const info)
{
	const size_t block_size = get_annotated_block_size(info->counters_per_block);
	const size_t block_nr = info->cshw_blocks + info->fw_blocks +
		info->tiler_blocks + info->memsys_blocks + info->shader_blocks;

	return info->sample_header_size + (block_size * block_nr);
}

static void panthor_perf_info_init(struct panthor_device *const ptdev)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	struct drm_panthor_perf_info *const perf_info = &ptdev->perf_info;

	if (GPU_ARCH_MAJOR(ptdev->gpu_info.gpu_id) < 11) {
		perf_info->counters_per_block = PANTHOR_PERF_COUNTERS_PER_BLOCK;
	} else {
		u32 features = panthor_gpu_get_prfcnt_features(ptdev);

		perf_info->counters_per_block = PRFCNT_FEATURES_COUNTER_BLOCK_SIZE(features) /
			PANTHOR_HW_COUNTER_SIZE;
	}

	perf_info->sample_header_size = sizeof(struct drm_panthor_perf_sample_header);
	perf_info->block_header_size = sizeof(struct drm_panthor_perf_block_header);

	if (GLB_PERFCNT_FW_SIZE(glb_iface->control->perfcnt_size))
		perf_info->fw_blocks = 1;

	perf_info->cshw_blocks = 1;
	perf_info->tiler_blocks = 1;
	perf_info->memsys_blocks = GPU_MEM_FEATURES_L2_SLICES(ptdev->gpu_info.mem_features);
	perf_info->shader_blocks = hweight64(ptdev->gpu_info.shader_present);

	perf_info->sample_size = session_get_sample_size(perf_info);
}

static void
panthor_perf_init_em(struct panthor_perf_session *session,
		     struct drm_panthor_perf_session_create *const create_args)
{
	bitmap_from_arr64(session->enabled_counters.mask[DRM_PANTHOR_PERF_BLOCK_FW],
			  create_args->fw_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(session->enabled_counters.mask[DRM_PANTHOR_PERF_BLOCK_CSHW],
			  create_args->cshw_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(session->enabled_counters.mask[DRM_PANTHOR_PERF_BLOCK_TILER],
			  create_args->tiler_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(session->enabled_counters.mask[DRM_PANTHOR_PERF_BLOCK_MEMSYS],
			  create_args->memsys_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(session->enabled_counters.mask[DRM_PANTHOR_PERF_BLOCK_SHADER],
			  create_args->shader_enable_mask, PANTHOR_PERF_EM_BITS);
}

static int
panthor_perf_bo_get(struct drm_file *file, u32 handle, size_t min_size,
		    u32 required_flags, struct panthor_perf_bo *bo)
{
	struct drm_device *ddev = file->minor->dev;
	struct drm_gem_object *obj;
	struct iosys_map map;
	int ret;

	if (WARN_ON_ONCE(!bo))
		return -EINVAL;

	obj = drm_gem_object_lookup(file, handle);
	if (!obj) {
		drm_err(ddev, "Could not find handle %d!\n", handle);
		return -EINVAL;
	}

	if (required_flags &&
	    (drm_gem_is_imported(obj) ||
	     (to_panthor_bo(obj)->flags & required_flags) != required_flags)) {
		ret = -EINVAL;
		goto err_put;
	}

	if (obj->size < min_size) {
		drm_err(ddev,
			"Perf BO expected min size %zu, passed BO with size %zu\n",
			min_size, obj->size);
		ret = -ENOMEM;
		goto err_put;
	}

	ret = drm_gem_vmap(obj, &map);
	if (ret)
		goto err_put;

	if (map.is_iomem) {
		drm_gem_vunmap(obj, &map);
		ret = -EINVAL;
		goto err_put;
	}

	bo->obj = obj;
	bo->vaddr = map.vaddr;

	return 0;

err_put:
	drm_gem_object_put(obj);
	return ret;
}

static void panthor_perf_bo_put(struct panthor_perf_bo *bo)
{
	if (!bo->obj)
		return;

	if (bo->vaddr) {
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(bo->vaddr);

		drm_gem_vunmap(bo->obj, &map);
	}

	drm_gem_object_put(bo->obj);

	memset(bo, 0, sizeof(*bo));
}

static void session_free(struct kref *ref)
{
	struct panthor_perf_session *session = container_of(ref, typeof(*session), ref);

	panthor_perf_bo_put(&session->ring_buf);
	panthor_perf_bo_put(&session->control_buf);

	eventfd_ctx_put(session->eventfd);

	kfree(session);
}

static struct panthor_perf_session *
session_get(struct panthor_perf_session *session)
{
	if (session)
		kref_get(&session->ref);

	return session;
}

static void session_put(struct panthor_perf_session *session)
{
	if (!IS_ERR_OR_NULL(session))
		kref_put(&session->ref, session_free);
}

DEFINE_FREE(session_put, struct panthor_perf_session *, session_put(_T));

/**
 * session_from_handle - Find a session associated with the pool and session_handle.
 *
 * @pool: Per-file pool.
 * @handle: Session handle.
 *
 * The reference count of a valid session is increased to ensure it does not disappear
 * in the window between the XA lock being dropped and the internal session functions
 * being called.
 *
 * Return: valid session pointer or NULL.
 */
static struct panthor_perf_session *
session_from_handle(struct panthor_perf_pool *pool, unsigned long handle)
{
	struct panthor_perf_session *session = NULL;

	xa_lock(&pool->xa);
	if (xa_get_mark(&pool->xa, handle, SESSION_REGISTERED))
		session = session_get(xa_load(&pool->xa, handle));
	xa_unlock(&pool->xa);

	return session;
}

#define DEFINE_SESSION_STATE_CHECK(name, _state)			     \
	static bool session_is_## name(struct panthor_perf_session *session) \
	{								     \
		lockdep_assert_held(&session->state_lock);		     \
									     \
		return session->state == (_state);			    \
	}

DEFINE_SESSION_STATE_CHECK(active, PANTHOR_PERF_SESSION_ACTIVE);
DEFINE_SESSION_STATE_CHECK(starting, PANTHOR_PERF_SESSION_STARTING);
DEFINE_SESSION_STATE_CHECK(stopping, PANTHOR_PERF_SESSION_STOPPING);
DEFINE_SESSION_STATE_CHECK(destroy, PANTHOR_PERF_SESSION_DESTROY);

static bool session_has_overflow(struct panthor_perf_session *session)
{
	lockdep_assert_held(&session->state_lock);

	return session->overflow;
}

static void session_set_state(struct panthor_perf_session *session,
			      enum panthor_perf_session_state state)
{
	lockdep_assert_held(&session->state_lock);

	session->state = state;
}

static u64 session_read_extract_idx(struct panthor_perf_session *session)
{
	/* Userspace will update their own extract index to indicate that a sample is consumed
	 * from the ringbuffer, and we must ensure we read the latest value.
	 */
	return atomic64_read_acquire((const atomic64_t *)&session->control->extract_idx);
}

static bool session_has_space(struct panthor_perf_session *session, u32 needed)
{
	const u64 insert = session->insert_idx;
	const u64 extract = session_read_extract_idx(session);

	return needed <= session->ringbuf_slots &&
	       insert - extract <= session->ringbuf_slots - needed;
}

/**
 * panthor_perf_init - Initialize the performance counter subsystem.
 * @ptdev: Panthor device
 *
 * The performance counters require the FW interface to be available to setup the
 * sampling ringbuffers, so this must be called only after FW is initialized.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_init(struct panthor_device *ptdev)
{
	struct panthor_perf *perf;
	int ret;

	if (!ptdev)
		return -EINVAL;

	panthor_perf_info_init(ptdev);

	perf = drmm_kzalloc(&ptdev->base, sizeof(*perf), GFP_KERNEL);
	if (!perf)
		return -ENOMEM;

	ret = drmm_mutex_init(&ptdev->base, &perf->op_lock);
	if (ret)
		return ret;

	drm_info(&ptdev->base, "Performance counter subsystem initialized");

	perf->info = &ptdev->perf_info;
	ptdev->perf = perf;

	return ret;
}

/**
 * panthor_perf_session_create - Create a user-visible session.
 *
 * @file: DRM file associated with the request.
 * @create_args: Creation arguments and output session handle.
 *
 * Creates a new session associated with the session ID returned. When initialized, the
 * session must explicitly request sampling to start with a successive call to PERF_SESSION_START.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_create(struct drm_file *file,
				struct drm_panthor_perf_session_create *create_args)
{
	struct panthor_file *pfile = file->driver_priv;
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_perf_bo ringbuffer = {}, control = {};
	const size_t slots = create_args->sample_slots;
	struct panthor_perf_pool *pool = pfile->sessions;
	struct panthor_perf_session *session;
	size_t user_sample_size;
	u32 session_id;
	int ret;

	if (!ptdev->perf)
		return -EOPNOTSUPP;

	if (!pool)
		return -EINVAL;

	if (!perfmon_capable())
		return -EACCES;

	if (create_args->block_set > DRM_PANTHOR_PERF_SET_TERTIARY)
		return -EINVAL;

	if (slots < 2 || !is_power_of_2(slots))
		return -EINVAL;

	if (check_mul_overflow((size_t)ptdev->perf_info.sample_size, slots, &user_sample_size))
		return -EOVERFLOW;

	ret = xa_alloc_cyclic(&pool->xa, &session_id, NULL, XA_LIMIT(0, MAX_SESSIONS_PER_FILE - 1),
			      &pool->next, GFP_KERNEL);
	if (ret < 0)
		return ret;

	session = kzalloc_obj(*session);
	if (!session) {
		ret = -ENOMEM;
		goto cleanup_session_id;
	}

	ret = panthor_perf_bo_get(file, create_args->ringbuf_handle,
				  user_sample_size, 0, &ringbuffer);
	if (ret)
		goto cleanup_session;

	ret = panthor_perf_bo_get(file, create_args->control_handle,
				  sizeof(struct drm_panthor_perf_ringbuf_control),
				  DRM_PANTHOR_BO_WB_MMAP, &control);
	if (ret)
		goto cleanup_ringbuf;

	session->eventfd = eventfd_ctx_fdget(create_args->fd);
	if (IS_ERR(session->eventfd)) {
		drm_err(&ptdev->base, "Invalid eventfd %d!\n", create_args->fd);
		ret = PTR_ERR_OR_ZERO(session->eventfd) ?: -EINVAL;
		goto cleanup_control;
	}

	kref_init(&session->ref);
	INIT_LIST_HEAD(&session->sessions);
	spin_lock_init(&session->state_lock);
	session->control = control.vaddr;
	*session->control = (struct drm_panthor_perf_ringbuf_control) { 0 };
	session->samples = ringbuffer.vaddr;
	panthor_perf_init_em(session, create_args);
	session->ring_buf = ringbuffer;
	session->ringbuf_slots = slots;
	session->control_buf = control;
	session->accum_idx = U64_MAX;

	xa_lock(&pool->xa);
	__xa_store(&pool->xa, session_id, session, GFP_NOWAIT);
	__xa_set_mark(&pool->xa, session_id, SESSION_REGISTERED);
	xa_unlock(&pool->xa);

	create_args->handle = session_id;
	return 0;

cleanup_control:
	panthor_perf_bo_put(&control);

cleanup_ringbuf:
	panthor_perf_bo_put(&ringbuffer);

cleanup_session:
	kfree(session);

cleanup_session_id:
	xa_release(&pool->xa, session_id);

	return ret;
}

/**
 * session_try_stop - Transition the session to the STOPPING state.
 *
 * @session: Session being stopped.
 * @user_data: User data to set if the STOPPING state is successfully set.
 *
 * Only sessions in a stable ACTIVE state with no pending samples and at least one slot in the user
 * facing ring buffer can be transition to the transitional STOPPING state. The session gets
 * transitioned from STOPPING to STOPPED by the worker after emitting a final sample.
 *
 * Return:
 *  - 0 to request a new sample and wait,
 *  - 1 to skip the re-request and go directly to wait
 *  - negative error code on invalid transitions or state
 */
static int session_try_stop(struct panthor_perf_session *session, u64 user_data)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (session_is_starting(session))
		return -EBUSY;

	if (session_is_stopping(session))
		return 1;

	if (!session_is_active(session))
		return 0;

	if (session->pending_sample)
		return -EBUSY;

	if (!session_has_space(session, 1))
		return -EBUSY;

	session_set_state(session, PANTHOR_PERF_SESSION_STOPPING);
	session->sample_start_ns = ktime_get_raw_ns();
	session->user_data = user_data;

	return 1;
}

static int session_stop(struct panthor_perf *perf, struct panthor_perf_session *session,
			u64 user_data)
{
	int ret;

	guard(mutex)(&perf->op_lock);

	ret = session_try_stop(session, user_data);
	if (ret <= 0)
		return ret;

	/* TODO Calls to the FW interface will go here in later patches. */
	return 0;
}

/**
 * session_try_start - Transition the session to the STARTING state.
 *
 * @session: Session being started.
 * @user_data: User data to set if the STARTING state is successfully set.
 *
 * Only sessions in a stable STOPPED state and at least two slots in the ring buffer can transition
 * to ACTIVE. Trying to transition an ACTIVE session to STARTING is considered a no-op. STARTING
 * gets transitioned to ACTIVE via the worker after a clearing sample.
 *
 * Return:
 *  - 0 to request a new sample and wait,
 *  - 1 to skip the re-request and go directly to wait
 *  - negative error code on invalid transitions or state
 */
static int session_try_start(struct panthor_perf_session *session, u64 user_data)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (session_is_destroy(session))
		return -EBADF;

	if (session_is_active(session))
		return 0;

	if (session_is_stopping(session))
		return -EBUSY;

	if (session_is_starting(session))
		return 1;

	if (!session_has_space(session, 2))
		return -ENOSPC;

	session_set_state(session, PANTHOR_PERF_SESSION_STARTING);
	session->accum_idx = session->insert_idx - 1;
	session->sample_flags = 0;
	session->pending_sample = false;
	session->overflow = false;
	session->sample_start_ns = ktime_get_raw_ns();
	session->user_data = user_data;

	return 1;
}

static int session_start(struct panthor_perf *perf, struct panthor_perf_session *session,
			 u64 user_data)
{
	int ret;

	guard(mutex)(&perf->op_lock);

	ret = session_try_start(session, user_data);
	if (ret <= 0)
		return ret;

	/* TODO Calls to the FW interface will go here in later patches. */
	return 0;
}

/**
 * session_try_sample - Request a manual sample for an ACTIVE session.
 *
 * @session: Session requesting a sample.
 * @user_data: User data to set if the sample request is successful.
 *
 * Only sessions in a stable ACTIVE state can request manual samples. Sessions with an overflow
 * flag will have experienced discontinuities in the counter collection and should instead
 * stop the session and restart sampling.
 *
 * Return:
 *  - 0 to request a new sample and wait,
 *  - 1 to skip the re-request and go directly to wait
 *  - negative error code on invalid transitions or state
 */
static int session_try_sample(struct panthor_perf_session *session, u64 user_data)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (!session_is_active(session))
		return -EINVAL;

	if (session_has_overflow(session))
		return -EACCES;

	if (session->pending_sample)
		return -EBUSY;

	/*
	 * Must have at least two slots remaining in the ringbuffer to sample: one for
	 * the current sample, and one for a stop sample, since a stop command should
	 * always be acknowledged by taking a final sample and stopping the session.
	 */
	if (!session_has_space(session, 2))
		return -ENOSPC;

	session->user_data = user_data;
	session->sample_start_ns = ktime_get_raw_ns();
	session->pending_sample = true;

	return 1;
}

static int session_sample(struct panthor_perf *perf, struct panthor_perf_session *session,
			  u64 user_data)
{
	int ret;

	guard(mutex)(&perf->op_lock);

	ret = session_try_sample(session, user_data);
	if (ret <= 0)
		return ret;

	/* TODO Calls to the FW interface will go here in later patches. */
	return 0;
}

static int session_try_destroy(struct panthor_perf_session *session)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (session_is_active(session))
		return -EINVAL;

	if (session_is_starting(session) || session_is_stopping(session))
		return -EBUSY;

	session_set_state(session, PANTHOR_PERF_SESSION_DESTROY);

	return 0;
}

/**
 * panthor_perf_session_destroy - Destroy the session associated with @handle.
 * @pfile: Open panthor file.
 * @handle: Session identifier.
 *
 * Only stopped sessions can be destroyed. Other session states return an error.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_destroy(struct panthor_file *pfile, u32 handle)
{
	struct panthor_perf *perf = pfile->ptdev->perf;
	struct panthor_perf_pool *pool = pfile->sessions;
	int ret = -EINVAL;

	if (!perf)
		return -EOPNOTSUPP;

	struct panthor_perf_session *session __free(session_put) =
		session_from_handle(pool, handle);
	if (!session)
		return -EINVAL;

	xa_lock(&pool->xa);
	if (xa_load(&pool->xa, handle) == session) {
		ret = session_try_destroy(session);
		if (!ret)
			__xa_erase(&pool->xa, handle);
	}
	xa_unlock(&pool->xa);
	if (ret)
		return ret;

	session_put(session);

	return 0;
}

/**
 * panthor_perf_session_start - Start sampling on a stopped session.
 * @pfile: Open panthor file.
 * @handle: Session identifier for the desired session.
 * @user_data: Opaque value passed in from userspace.
 *
 * A session counts as stopped when it is created or when it is explicitly stopped after being
 * started. Starting an active session is treated as a no-op.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_start(struct panthor_file *pfile, u32 handle, u64 user_data)
{
	struct panthor_perf *perf = pfile->ptdev->perf;

	if (!perf)
		return -EOPNOTSUPP;

	struct panthor_perf_session *session __free(session_put) =
		session_from_handle(pfile->sessions, handle);
	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	return session_start(perf, session, user_data);
}

/**
 * panthor_perf_session_stop - Stop sampling on an active session.
 * @pfile: Open panthor file.
 * @handle: Session identifier for the desired session.
 * @user_data: An opaque value passed in from userspace.
 *
 * A session counts as active when it has been explicitly started via the PERF_SESSION_START
 * ioctl. Stopping a stopped session is treated as a no-op.
 *
 * To ensure data is not lost when sampling is stopping, there must always be at least one slot
 * available for the final automatic sample, and the stop command will be rejected if there is not.
 *
 * The @user_data will always be associated with the final sample.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_stop(struct panthor_file *pfile, unsigned int handle, u64 user_data)
{
	struct panthor_perf *perf = pfile->ptdev->perf;

	if (!perf)
		return -EOPNOTSUPP;

	struct panthor_perf_session *session __free(session_put) =
		session_from_handle(pfile->sessions, handle);
	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	return session_stop(perf, session, user_data);
}

/**
 * panthor_perf_session_sample - Request a sample on a manual sampling session.
 * @pfile: Open panthor file.
 * @handle: Session identifier for the desired session.
 * @user_data: An opaque value passed in from userspace.
 *
 * Only an active manual sampler is permitted to request samples directly. Failing to meet either
 * of these conditions will cause the sampling request to be rejected. Requesting a manual sample
 * with a full ringbuffer will see the request being rejected.
 *
 * The @user_data will always be unambiguously associated one-to-one with the resultant sample.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_sample(struct panthor_file *pfile, u32 handle, u64 user_data)
{
	struct panthor_perf *perf = pfile->ptdev->perf;

	if (!perf)
		return -EOPNOTSUPP;

	struct panthor_perf_session *session __free(session_put) =
		session_from_handle(pfile->sessions, handle);
	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	return session_sample(perf, session, user_data);
}

/**
 * panthor_perf_unplug - Terminate the performance counter subsystem.
 * @ptdev: Panthor device.
 *
 * Release the performance counter hardware resources. The control structure is
 * released with the DRM device.
 */
void panthor_perf_unplug(struct panthor_device *ptdev)
{
	struct panthor_perf *perf = ptdev->perf;

	if (!perf)
		return;

	ptdev->perf = NULL;
}

int panthor_perf_pool_create(struct panthor_file *pfile)
{
	struct panthor_perf_pool *pool;

	pool = kzalloc_obj(*pool);
	if (!pool)
		return -ENOMEM;

	xa_init_flags(&pool->xa, XA_FLAGS_ALLOC);
	pfile->sessions = pool;

	return 0;
}

void panthor_perf_pool_destroy(struct panthor_file *pfile)
{
	struct panthor_perf_pool *pool = pfile->sessions;
	struct panthor_perf_session *session;
	unsigned long handle;

	xa_for_each_marked(&pool->xa, handle, session, SESSION_REGISTERED) {
		scoped_guard(spinlock_irqsave, &session->state_lock)
			session_set_state(session, PANTHOR_PERF_SESSION_DESTROY);
		xa_erase(&pool->xa, handle);
		session_put(session);
	}

	xa_destroy(&pool->xa);
	kfree(pool);

	pfile->sessions = NULL;
}
