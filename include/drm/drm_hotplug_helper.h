/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright (C) 2026 GE HealthCare
 * Author: Luca Ceresoli <luca.ceresoli@bootlin.com>
 */

#ifndef __DRM_HOTPLUG_HELPER_H__
#define __DRM_HOTPLUG_HELPER_H__

/**
 * enum drm_hotplug_helper_event - DRM hotplug helper connector events
 */
enum drm_hotplug_helper_event {
	/** @DRM_HOTPLUG_HELPER_CONNECTOR_ADDED: A drm_connector has just been added */
	DRM_HOTPLUG_HELPER_CONNECTOR_ADDED,
	/** @DRM_HOTPLUG_HELPER_CONNECTOR_REMOVING: A drm_connector is about to be removed */
	DRM_HOTPLUG_HELPER_CONNECTOR_REMOVING,
};

/**
 * drm_hotplug_helper_event_cb - Callback to report connector addition and removal.
 */
typedef void (*drm_hotplug_helper_event_cb)(enum drm_hotplug_helper_event event,
					    struct drm_connector *connector);

struct drm_hotplug_helper *drmm_hotplug_helper_init(struct drm_encoder *encoder,
						    drm_hotplug_helper_event_cb event_cb,
						    struct device_node *next_bridge_ep);

#endif /* __DRM_HOTPLUG_HELPER_H__ */
