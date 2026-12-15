// SPDX-License-Identifier: MIT
/* Copyright © 2026 Intel Corporation */

#include <linux/spinlock.h>

#include <drm/drm_gem.h>
#include <drm/intel/display_parent_interface.h>

#include "intel_frontbuffer.h"
#include "xe_bo.h"
#include "xe_frontbuffer.h"

struct xe_frontbuffer {
	struct intel_frontbuffer base;
	struct drm_gem_object *obj;
	struct kref ref;
};

static struct intel_frontbuffer *xe_frontbuffer_get(struct drm_gem_object *obj)
{
	struct xe_bo *bo = gem_to_xe_bo(obj);
	struct xe_device *xe = xe_bo_device(bo);
	struct xe_frontbuffer *front, *cur;

	spin_lock(&xe->frontbuffer_lock);
	cur = bo->frontbuffer;
	if (cur)
		kref_get(&cur->ref);
	spin_unlock(&xe->frontbuffer_lock);

	if (cur)
		return &cur->base;

	front = kmalloc_obj(*front);
	if (!front)
		return NULL;

	intel_frontbuffer_init(&front->base, obj->dev);

	kref_init(&front->ref);

	drm_gem_object_get(obj);
	front->obj = obj;

	spin_lock(&xe->frontbuffer_lock);
	cur = bo->frontbuffer;
	if (cur) {
		kref_get(&cur->ref);
	} else {
		cur = front;
		bo->frontbuffer = cur;
	}
	spin_unlock(&xe->frontbuffer_lock);

	if (cur != front) {
		intel_frontbuffer_fini(&front->base);
		drm_gem_object_put(front->obj);
		kfree(front);
	}

	return &cur->base;
}

static void xe_frontbuffer_ref(struct intel_frontbuffer *_front)
{
	struct xe_frontbuffer *front =
		container_of(_front, typeof(*front), base);

	kref_get(&front->ref);
}

static void frontbuffer_release(struct kref *ref)
	__releases(&xe->frontbuffer_lock)
{
	struct xe_frontbuffer *front =
		container_of(ref, typeof(*front), ref);
	struct xe_bo *bo = gem_to_xe_bo(front->obj);
	struct xe_device *xe = xe_bo_device(bo);

	bo->frontbuffer = NULL;
	spin_unlock(&xe->frontbuffer_lock);

	intel_frontbuffer_fini(&front->base);

	drm_gem_object_put(front->obj);

	kfree(front);
}

static void xe_frontbuffer_put(struct intel_frontbuffer *_front)
{
	struct xe_frontbuffer *front =
		container_of(_front, typeof(*front), base);
	struct xe_bo *bo = gem_to_xe_bo(front->obj);
	struct xe_device *xe = xe_bo_device(bo);

	kref_put_lock(&front->ref, frontbuffer_release, &xe->frontbuffer_lock);
}

static void xe_frontbuffer_flush_for_display(struct intel_frontbuffer *front)
{
}

const struct intel_display_frontbuffer_interface xe_display_frontbuffer_interface = {
	.get = xe_frontbuffer_get,
	.ref = xe_frontbuffer_ref,
	.put = xe_frontbuffer_put,
	.flush_for_display = xe_frontbuffer_flush_for_display,
};
