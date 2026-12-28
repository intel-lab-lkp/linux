/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * Copyright (c) 2026 KylinSoft Co., Ltd.
 */

#ifndef DRM_PLANE_DAMAGE_WORKER_H_
#define DRM_PLANE_DAMAGE_WORKER_H_

#include <linux/spinlock_types.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <drm/drm_rect.h>

struct drm_device;
struct drm_framebuffer;
struct drm_plane_state;
struct iosys_map;

struct drm_plane_damage_worker;

/**
 * typedef drm_plane_damage_worker_flush_t - flushes a damage rectangle to
 * the device
 * @worker: the plane damage worker
 * @fb: the framebuffer that contains the damage
 * @data: the framebuffer's kernel mapping, one entry per plane; each entry
 *        points at the plane's pixel data with the plane's offset within its
 *        buffer object already applied
 * @clip: the damage rectangle in framebuffer coordinates
 *
 * The callback uploads the given rectangle of @fb to the display device. It
 * runs in the context of %system_long_wq and may block, for example on USB or
 * SPI transfers. The callback must not retain @fb or @data after returning;
 * the worker releases the mapping and the reference on @fb.
 */
typedef void (*drm_plane_damage_worker_flush_t)(struct drm_plane_damage_worker *worker,
						struct drm_framebuffer *fb,
						struct iosys_map *data,
						const struct drm_rect *clip);

/**
 * struct drm_plane_damage_worker - deferred flushing of plane damage
 *
 * A plane damage worker collects the damage of a display plane from atomic
 * plane updates and uploads the damaged area to the display device
 * asynchronously. It is meant for drivers that update the device over
 * slow, serial interfaces (such as USB or SPI), where uploading the damage
 * synchronously from the plane's atomic_update() would stall the commit
 * for a long time.
 *
 * The worker keeps at most one pending flush per display refresh cycle:
 * damage that is recorded while a flush is pending or in progress is
 * accumulated into the pending flush instead of scheduling more work. The
 * pending rectangle is merged with the newly recorded damage, so the device
 * always receives the area that changed, but never more often than about
 * once per refresh cycle. Uploading is bounded in this way even if the
 * user space submits damage at a higher rate than the driver can keep up
 * with; the flush always picks up the most recent damage.
 *
 * The worker holds a reference on the framebuffer while damage is pending.
 * During a flush it enters the DRM device, acquires CPU access to the
 * framebuffer and maps it into kernel address space. Drivers therefore
 * neither have to keep a mapping of the plane state around nor track the
 * lifetime of the framebuffer themselves.
 *
 * The worker operates on GEM framebuffers only; during a flush it maps the
 * framebuffer with drm_gem_fb_vmap(). It is intended for single-plane
 * framebuffers, because the flush callback receives one mapping per plane
 * but not the number of planes. Drivers obtain their private state from
 * the flush callback via container_of() on the embedded worker.
 *
 * Drivers embed an instance of this structure into their device structure
 * and initialize it by calling drm_plane_damage_worker_init(). From the
 * plane's atomic_update() implementation, call
 * drm_plane_damage_worker_update() with the old and new plane state instead
 * of flushing synchronously.
 *
 * Call drm_plane_damage_worker_cleanup() before suspending or when tearing
 * down the device. It synchronizes with a running flush and releases the
 * worker's reference on the framebuffer. After cleanup, the worker can be
 * used again; new calls to drm_plane_damage_worker_update() will re-activate
 * it.
 */
struct drm_plane_damage_worker {
	/**
	 * @dev: the DRM device that the worker flushes to
	 */
	struct drm_device *dev;

	/**
	 * @flush: driver callback that uploads a damage rectangle
	 */
	drm_plane_damage_worker_flush_t flush;

	/* private: */
	spinlock_t lock;
	struct delayed_work work;
	unsigned long period; /* minimum interval between flushes, in jiffies */
	struct drm_framebuffer *fb; /* current framebuffer; referenced while damage is pending */
	struct drm_rect clip; /* accumulated damage */
	bool pending;
	bool scheduled;
};

void drm_plane_damage_worker_init(struct drm_plane_damage_worker *worker,
				  struct drm_device *dev,
				  drm_plane_damage_worker_flush_t flush);
void drm_plane_damage_worker_cleanup(struct drm_plane_damage_worker *worker);
void drm_plane_damage_worker_update(struct drm_plane_damage_worker *worker,
				    const struct drm_plane_state *old_plane_state,
				    const struct drm_plane_state *plane_state);

#endif
