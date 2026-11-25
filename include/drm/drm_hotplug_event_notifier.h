/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal event notifier of events about DRM bridge hotplug
 *
 * Copyright (C) 2026 GE HealthCare
 * Author: Luca Ceresoli <luca.ceresoli@bootlin.com>
 */

#ifndef _DRM_HOTPLUG_EVENT_NOTIFIER_H_
#define _DRM_HOTPLUG_EVENT_NOTIFIER_H_

#include <linux/notifier.h>

/**
 * enum drm_hotplug_event_notifier_event - DRM bridge hotplug and
 *                                         hotunplug events
 *
 * Describe any event about DRM bridge appearing, disappearing, or getting
 * connected at runtime (hotplug). Any of these events may need to trigger
 * a response in order to start or stop the video pipeline, including
 * creating or destroying a drm_connector.
 *
 * Each of these events is accompanied by a void* argument, whose meaning
 * is event-specific and defined per each event.
 */
enum drm_hotplug_event_notifier_event {
	/**
	 * @DRM_MIPI_DSI_ATTACHED: A MIPI DSI device has just been attached
	 * to its MIPI DSI host. @data is a pointer to the attached &struct
	 * mipi_dsi_device.
	 */
	DRM_MIPI_DSI_ATTACHED,
	/**
	 * @DRM_BRIDGE_ADDED: A bridge has just been added by calling
	 * drm_bridge_add(). As such, it is not yet attached to an encoder
	 * and is not part of any encoder bridge chain. @data is a pointer
	 * to the added &struct drm_bridge.
	 */
	DRM_BRIDGE_ADDED,
	/**
	 * @DRM_BRIDGE_DETACHED: A bridge has just been detached and
	 * removed from the encoder bridge chain. @data is a pointer to the
	 * detached &struct drm_bridge.
	 */
	DRM_BRIDGE_DETACHED,
};

int drm_hotplug_event_notifier_register(struct notifier_block *nb);
int drm_hotplug_event_notifier_unregister(struct notifier_block *nb);
void drm_hotplug_event_notifier_notify(unsigned long event, void *data);

#endif /* _DRM_HOTPLUG_EVENT_NOTIFIER_H_ */
