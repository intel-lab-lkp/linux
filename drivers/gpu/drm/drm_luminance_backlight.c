// SPDX-License-Identifier: MIT
/*
 * Generic /sys/class/backlight compatibility layer backed by the DRM
 * connector LUMINANCE property.
 */

#include <linux/backlight.h>
#include <linux/cleanup.h>
#include <linux/export.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_print.h>

#include "drm_crtc_internal.h"

static int drm_connector_luminance_bl_get_brightness(struct backlight_device *bd)
{
	struct drm_connector *connector = bl_get_data(bd);
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;
	unsigned int val = READ_ONCE(bl->current_val);

	if (val < bl->min)
		return 0;

	return min_t(unsigned int, val - bl->min,
		     min_t(unsigned int, bl->max - bl->min, INT_MAX));
}

/*
 * Commit sysfs brightness writes from a worker to avoid taking KMS modeset
 * locks inside the backlight device locks, which would invert lock ordering
 * with drivers that call into the backlight subsystem under KMS locks.
 */
static void drm_connector_luminance_bl_work(struct work_struct *work)
{
	struct drm_connector_luminance_backlight *bl =
		container_of(work, struct drm_connector_luminance_backlight, work);
	struct drm_connector *connector =
		container_of(bl, struct drm_connector, luminance_backlight);
	struct drm_device *drm = connector->dev;
	struct drm_connector_state *conn_state;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *state;
	bool have_target = false;
	unsigned int target = 0;
	int idx, ret;

	if (!drm_dev_enter(drm, &idx))
		return;

	state = drm_atomic_commit_alloc(drm);
	if (!state) {
		ret = -ENOMEM;
		goto out_exit;
	}

	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;

retry:
	conn_state = drm_atomic_get_connector_state(state, connector);
	if (IS_ERR(conn_state)) {
		ret = PTR_ERR(conn_state);
		goto out;
	}

	scoped_guard(spinlock, &bl->lock) {
		target = bl->pending_val;
		have_target = true;
	}

	if (conn_state->luminance == target) {
		ret = 0;
		goto out;
	}

	conn_state->luminance = target;
	ret = drm_atomic_commit(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}

	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
out_exit:
	drm_dev_exit(idx);

	if (ret) {
		drm_dbg_kms(drm, "[CONNECTOR:%d:%s] failed to commit luminance: %d\n",
			    connector->base.id, connector->name, ret);
		guard(spinlock)(&bl->lock);
		if (have_target && bl->pending_val == target)
			bl->pending_val = READ_ONCE(bl->current_val);
		if (bl->dev)
			schedule_work(&bl->notify_work);
	}
}

static void drm_connector_luminance_bl_notify_work(struct work_struct *work)
{
	struct drm_connector_luminance_backlight *bl =
		container_of(work, struct drm_connector_luminance_backlight, notify_work);
	struct backlight_device *bd;
	unsigned int brightness;

	scoped_guard(spinlock, &bl->lock)
		bd = bl->dev;
	if (!bd)
		return;

	/*
	 * bd stays registered until drm_connector_luminance_backlight_unregister()
	 * completes cancel_work_sync(&bl->notify_work).
	 */
	scoped_guard(mutex, &bd->ops_lock) {
		brightness = drm_connector_luminance_bl_get_brightness(bd);
		if (bd->props.brightness == brightness)
			return;
	}

	backlight_force_update(bd, BACKLIGHT_UPDATE_SYSFS);
}

static int drm_connector_luminance_bl_update_status(struct backlight_device *bd)
{
	struct drm_connector *connector = bl_get_data(bd);
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;
	unsigned int target;

	target = bl->min + min_t(unsigned int, bd->props.brightness,
				 bl->max - bl->min);

	guard(spinlock)(&bl->lock);
	if (target == bl->pending_val && target == READ_ONCE(bl->current_val))
		return 0;
	bl->pending_val = target;
	if (bl->dev)
		schedule_work(&bl->work);

	return 0;
}

static const struct backlight_ops drm_connector_luminance_bl_ops = {
	.update_status = drm_connector_luminance_bl_update_status,
	.get_brightness = drm_connector_luminance_bl_get_brightness,
};

void drm_connector_luminance_backlight_init(struct drm_connector *connector)
{
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;

	spin_lock_init(&bl->lock);
	INIT_WORK(&bl->work, drm_connector_luminance_bl_work);
	INIT_WORK(&bl->notify_work, drm_connector_luminance_bl_notify_work);
}

void drm_connector_luminance_backlight_set_range(struct drm_connector *connector,
						 unsigned int min,
						 unsigned int max,
						 unsigned int value)
{
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;

	guard(spinlock)(&bl->lock);
	bl->min = min;
	bl->max = max;
	bl->pending_val = value;
	WRITE_ONCE(bl->current_val, value);
}

void drm_connector_luminance_backlight_register(struct drm_connector *connector)
{
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
	};
	struct backlight_device *bd;
	unsigned int max_brightness;
	unsigned int current_val;

	if (!connector->luminance_property || bl->suppress || !connector->kdev ||
	    !drm_drv_uses_atomic_modeset(connector->dev))
		return;

	current_val = READ_ONCE(bl->current_val);
	max_brightness = min_t(unsigned int, bl->max - bl->min, INT_MAX);
	props.max_brightness = max_brightness;
	props.brightness = current_val > bl->min ?
		min(current_val - bl->min, max_brightness) : 0;

	char *name __free(kfree) = kasprintf(GFP_KERNEL, "%s-backlight",
					     dev_name(connector->kdev));
	if (!name)
		return;

	bd = backlight_device_register(name, connector->kdev, connector,
				       &drm_connector_luminance_bl_ops, &props);
	if (IS_ERR(bd)) {
		drm_err(connector->dev,
			"[CONNECTOR:%d:%s] failed to register backlight device: %pe\n",
			connector->base.id, connector->name, bd);
		return;
	}

	guard(spinlock)(&bl->lock);
	bl->dev = bd;
	if (bl->pending_val != READ_ONCE(bl->current_val))
		schedule_work(&bl->work);
	else if (READ_ONCE(bl->current_val) != current_val)
		schedule_work(&bl->notify_work);
}

void drm_connector_luminance_backlight_unregister(struct drm_connector *connector)
{
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;
	struct backlight_device *bd;

	scoped_guard(spinlock, &bl->lock) {
		bd = bl->dev;
		bl->dev = NULL;
	}

	if (!bd)
		return;

	/*
	 * Stop notify_work before unregistering bd so it cannot call
	 * backlight_force_update() after unregister. No new notify_work can
	 * be queued once bl->dev is NULL.
	 */
	cancel_work_sync(&bl->notify_work);
	backlight_device_unregister(bd);
	/* No new update_status() callbacks can run after unregister. */
	cancel_work_sync(&bl->work);
}

/**
 * drm_connector_luminance_backlight_notify - sync atomic luminance to sysfs
 * @connector: connector whose LUMINANCE state changed
 * @luminance: newly committed LUMINANCE value
 *
 * Updates the cached luminance reported by the generic /sys/class/backlight
 * compatibility device and schedules a sysfs notification when the value
 * differs from the current backlight device brightness.
 */
void drm_connector_luminance_backlight_notify(struct drm_connector *connector,
					      unsigned int luminance)
{
	struct drm_connector_luminance_backlight *bl =
		&connector->luminance_backlight;

	WRITE_ONCE(bl->current_val, luminance);

	guard(spinlock)(&bl->lock);
	if (bl->dev)
		schedule_work(&bl->notify_work);
}
EXPORT_SYMBOL(drm_connector_luminance_backlight_notify);
