// SPDX-License-Identifier: GPL-2.0
/*
 * Internal event notifier of events about DRM bridge hotplug
 *
 * Copyright (C) 2026 GE HealthCare
 * Author: Luca Ceresoli <luca.ceresoli@bootlin.com>
 */

#include <linux/module.h>
#include <linux/notifier.h>

#include <drm/drm_hotplug_event_notifier.h>

static BLOCKING_NOTIFIER_HEAD(drm_hotplug_event_notifier);

/**
 * drm_hotplug_event_notifier_register - Register to be notified of DRM
 *                                       hotplug events
 * @nb: the notifier block to be registered
 *
 * @nb will be notified of events defined in
 * &drm_hotplug_event_notifier_event
 *
 * Returns 0 on success, %-EEXIST on error.
 */
int drm_hotplug_event_notifier_register(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&drm_hotplug_event_notifier, nb);
}
EXPORT_SYMBOL_GPL(drm_hotplug_event_notifier_register);

/**
 * drm_hotplug_event_notifier_unregister - Unregister from being notified
 *                                         of DRM hotplug events
 * @nb: the notifier block to be unregistered
 *
 * @nb will stop being notified of events defined in
 * &drm_hotplug_event_notifier_event
 *
 * Returns zero on success or %-ENOENT on failure.
 */
int drm_hotplug_event_notifier_unregister(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&drm_hotplug_event_notifier, nb);
}
EXPORT_SYMBOL_GPL(drm_hotplug_event_notifier_unregister);

/**
 * drm_hotplug_event_notifier_notify - Emit an event to be notified to
 *                                     registered entities
 * @event: event ID as defined in &drm_hotplug_event_notifier_event
 * @data: metadata associated to the event
 */
void drm_hotplug_event_notifier_notify(unsigned long event, void *data)
{
	blocking_notifier_call_chain(&drm_hotplug_event_notifier, event, data);
}
EXPORT_SYMBOL_GPL(drm_hotplug_event_notifier_notify);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Luca Ceresoli <luca.ceresoli@bootlin.com>");
MODULE_DESCRIPTION("Notifier for DRM components addition/removal and attach/detach");
