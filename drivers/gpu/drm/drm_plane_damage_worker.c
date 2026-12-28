// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * Copyright (c) 2026 KylinSoft Co., Ltd.
 */

#include <linux/container_of.h>
#include <linux/dma-direction.h>
#include <linux/iosys-map.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <drm/drm_crtc.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_plane.h>
#include <drm/drm_plane_damage_worker.h>

/* Fallback pacing interval for display modes without a pixel clock */
#define DRM_PLANE_DAMAGE_WORKER_DEFAULT_PERIOD	msecs_to_jiffies(16)

static void drm_plane_damage_worker_accumulate(struct drm_plane_damage_worker *worker,
					       const struct drm_rect *clip)
{
	worker->clip.x1 = min(worker->clip.x1, clip->x1);
	worker->clip.y1 = min(worker->clip.y1, clip->y1);
	worker->clip.x2 = max(worker->clip.x2, clip->x2);
	worker->clip.y2 = max(worker->clip.y2, clip->y2);
}

/*
 * The worker never flushes more often than about once per display refresh
 * cycle. Track the refresh period from the CRTC's adjusted mode and use it
 * as the delay for the delayed work.
 */
static void drm_plane_damage_worker_update_period(struct drm_plane_damage_worker *worker,
						  const struct drm_plane_state *plane_state)
{
	const struct drm_display_mode *mode;
	u64 period_us;

	if (!plane_state->crtc || !plane_state->crtc->state)
		return;

	mode = &plane_state->crtc->state->adjusted_mode;
	if (!mode->clock || !mode->htotal || !mode->vtotal)
		return;

	/* period = htotal * vtotal / pixel-clock, in microseconds */
	period_us = (u64)mode->htotal * mode->vtotal * 1000;
	do_div(period_us, mode->clock);

	WRITE_ONCE(worker->period,
		   max_t(unsigned long, usecs_to_jiffies(period_us), 1));
}

/*
 * Determine the visible area of the plane in framebuffer coordinates. This
 * mirrors the geometry that drm_atomic_helper_damage_iter_init() reports
 * for full-plane updates, so the two never disagree on what a full update
 * covers.
 */
static void drm_plane_damage_worker_full_clip(const struct drm_plane_state *plane_state,
					      struct drm_rect *clip)
{
	struct drm_rect src = drm_plane_state_src(plane_state);

	clip->x1 = src.x1 >> 16;
	clip->y1 = src.y1 >> 16;
	clip->x2 = (src.x2 >> 16) + !!(src.x2 & 0xFFFF);
	clip->y2 = (src.y2 >> 16) + !!(src.y2 & 0xFFFF);
}

static void drm_plane_damage_worker_flush_work(struct work_struct *work)
{
	struct drm_plane_damage_worker *worker =
		container_of(work, struct drm_plane_damage_worker, work.work);
	struct iosys_map map[DRM_FORMAT_MAX_PLANES];
	struct iosys_map data[DRM_FORMAT_MAX_PLANES];
	struct drm_framebuffer *fb;
	struct drm_rect clip;
	unsigned long flags;
	int idx, ret;

	spin_lock_irqsave(&worker->lock, flags);
	worker->scheduled = false;
	if (!worker->pending) {
		spin_unlock_irqrestore(&worker->lock, flags);
		return;
	}
	fb = worker->fb;
	clip = worker->clip;
	worker->pending = false;
	worker->fb = NULL;
	spin_unlock_irqrestore(&worker->lock, flags);

	if (!drm_dev_enter(worker->dev, &idx))
		goto out_put_fb;

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		goto out_dev_exit;

	ret = drm_gem_fb_vmap(fb, map, data);
	if (ret)
		goto out_end_cpu_access;

	worker->flush(worker, fb, data, &clip);

	drm_gem_fb_vunmap(fb, map);
out_end_cpu_access:
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
out_dev_exit:
	drm_dev_exit(idx);
out_put_fb:
	drm_framebuffer_put(fb);
}

/**
 * drm_plane_damage_worker_init - Initialize a plane damage worker
 * @worker: The worker to initialize
 * @dev: The DRM device that the worker flushes to
 * @flush: Callback that uploads the given damage area of a framebuffer
 *
 * Initializes @worker for use with the plane's atomic_update()
 * implementation. The pacing interval is set to a default that is updated
 * from the current display mode by drm_plane_damage_worker_update().
 */
void drm_plane_damage_worker_init(struct drm_plane_damage_worker *worker,
				  struct drm_device *dev,
				  drm_plane_damage_worker_flush_t flush)
{
	spin_lock_init(&worker->lock);
	INIT_DELAYED_WORK(&worker->work, drm_plane_damage_worker_flush_work);
	worker->dev = dev;
	worker->flush = flush;
	worker->period = DRM_PLANE_DAMAGE_WORKER_DEFAULT_PERIOD;
	worker->fb = NULL;
	worker->pending = false;
	worker->scheduled = false;
}
EXPORT_SYMBOL(drm_plane_damage_worker_init);

/**
 * drm_plane_damage_worker_cleanup - Stop a plane damage worker
 * @worker: The worker to clean up
 *
 * Cancels a pending flush and waits for an ongoing flush to finish. Any
 * damage that has not been flushed yet is dropped and the worker's
 * reference on the framebuffer is released.
 *
 * Call this function from the driver's suspend and teardown paths. After
 * cleanup, the worker can be used again; drm_plane_damage_worker_update()
 * re-activates it on the next plane update.
 */
void drm_plane_damage_worker_cleanup(struct drm_plane_damage_worker *worker)
{
	struct drm_framebuffer *fb = NULL;
	unsigned long flags;

	cancel_delayed_work_sync(&worker->work);

	spin_lock_irqsave(&worker->lock, flags);
	if (worker->pending) {
		fb = worker->fb;
		worker->pending = false;
		worker->fb = NULL;
	}
	worker->scheduled = false;
	spin_unlock_irqrestore(&worker->lock, flags);

	if (fb)
		drm_framebuffer_put(fb);
}
EXPORT_SYMBOL(drm_plane_damage_worker_cleanup);

/**
 * drm_plane_damage_worker_update - Record plane damage for asynchronous flushing
 * @worker: The plane damage worker
 * @old_plane_state: Old plane state of the atomic update
 * @plane_state: New plane state of the atomic update
 *
 * Call this function from the plane's atomic_update() implementation
 * instead of uploading the damaged area synchronously. The worker
 * accumulates the damage of the plane's current framebuffer and uploads it
 * asynchronously, at most once per display refresh cycle.
 *
 * If the atomic update switches to a new framebuffer, the whole visible
 * area is marked as damaged and any damage pending for the old framebuffer
 * is dropped.
 *
 * This function must be called in a context that can schedule a worker.
 * The refresh period for pacing the flushes is taken from the adjusted mode
 * of the new CRTC state (plane_state->crtc->state), so callers must pass
 * plane state whose CRTC state has already been updated. With
 * drm_atomic_helper_commit(), this is the case inside atomic_update().
 */
void drm_plane_damage_worker_update(struct drm_plane_damage_worker *worker,
				    const struct drm_plane_state *old_plane_state,
				    const struct drm_plane_state *plane_state)
{
	struct drm_framebuffer *fb = plane_state->fb;
	struct drm_framebuffer *old_fb = NULL;
	struct drm_rect clip;
	bool full_update = false;
	bool schedule = false;
	unsigned long period = 0;
	unsigned long flags;

	if (!fb || !plane_state->visible) {
		spin_lock_irqsave(&worker->lock, flags);
		if (worker->pending) {
			old_fb = worker->fb;
			worker->pending = false;
			worker->fb = NULL;
		}
		worker->scheduled = false;
		spin_unlock_irqrestore(&worker->lock, flags);
		cancel_delayed_work(&worker->work);
		if (old_fb)
			drm_framebuffer_put(old_fb);
		return;
	}

	drm_plane_damage_worker_update_period(worker, plane_state);

	if (!old_plane_state || old_plane_state->fb != fb) {
		full_update = true;
		drm_plane_damage_worker_full_clip(plane_state, &clip);
	} else if (!drm_atomic_helper_damage_merged(old_plane_state,
						    plane_state, &clip)) {
		return;
	}

	spin_lock_irqsave(&worker->lock, flags);
	if (worker->pending && worker->fb == fb && !full_update) {
		drm_plane_damage_worker_accumulate(worker, &clip);
	} else {
		if (worker->pending) {
			old_fb = worker->fb;
			worker->pending = false;
			worker->fb = NULL;
		}
		drm_framebuffer_get(fb);
		worker->fb = fb;
		worker->clip = clip;
		worker->pending = true;
	}
	if (!worker->scheduled) {
		worker->scheduled = true;
		schedule = true;
		period = READ_ONCE(worker->period);
	}
	spin_unlock_irqrestore(&worker->lock, flags);

	if (schedule)
		queue_delayed_work(system_long_wq, &worker->work, period);
	if (old_fb)
		drm_framebuffer_put(old_fb);
}
EXPORT_SYMBOL(drm_plane_damage_worker_update);
