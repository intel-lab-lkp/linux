// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2026 GE HealthCare
 * Author: Luca Ceresoli <luca.ceresoli@bootlin.com>
 */

#include <linux/of.h>
#include <linux/of_graph.h>

#include <drm/drm_bridge.h>
#include <drm/drm_bridge_connector.h>
#include <drm/drm_hotplug_event_notifier.h>
#include <drm/drm_hotplug_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>

struct drm_hotplug_helper {
	/**
	 * @encoder: The encoder at the start of the bridges chain
	 */
	struct drm_encoder *encoder;
	/**
	 * @event_cb: Callback to report connector addition/removal
	 */
	drm_hotplug_helper_event_cb event_cb;
	/**
	 * @drm_event_nb: Notifier to receive DRM hotplug-related events
	 */
	struct notifier_block drm_event_nb;
	/**
	 * @connector: The drm_connector added/removed on plug/unplug
	 */
	struct drm_connector *connector;
	/**
	 * @event_mutex: Protect entry points (init, fini, event notifier)
	 * from concurrent attach and connector creation or destruction
	 */
	struct mutex event_mutex;
	/**
	 * @first_bridge_ep: Device tree node of the encoder endpoint
	 * connected to the first bridge
	 */
	struct device_node *first_bridge_ep;
};

/*
 * True if the encoder bridge chain is complete, i.e. the last bridge in
 * the chain is the last bridge expected in the hardware (e.g. a panel).
 */
static bool drm_hotplug_helper_bridge_chain_is_complete(struct drm_hotplug_helper *hotplug_helper)
{
	struct drm_bridge *last_bridge __free(drm_bridge_put) =
		drm_bridge_chain_get_last_bridge(hotplug_helper->encoder);
	struct drm_device *drm = hotplug_helper->encoder->dev;

	/* We expect at least one bridge */
	if (!last_bridge) {
		drm_dbg_driver(drm, "no bridges in pipeline (yet)\n");
		return false;
	}

	struct drm_bridge *next_bridge __free(drm_bridge_put) =
		drm_bridge_get_next(last_bridge);

	/* No next bridge expected, pipeline is complete */
	if (!next_bridge) {
		drm_dbg_driver(drm, "pipeline complete\n");
		return true;
	}

	/* Next bridge expected but not there now, pipeline incomplete */
	if (next_bridge == ERR_PTR(-ENODEV)) {
		drm_dbg_driver(drm, "pipeline not (yet) complete\n");
		return false;
	}

	/* Unexpected error */
	if (IS_ERR(next_bridge))
		drm_warn(drm, "%s error %pe\n", __func__, next_bridge);

	/* next_bridge is valid, but not (yet|anymore) in chain */
	return false;
}

/**
 * drm_hotplug_helper_connector_add - add the drm_connector
 * @hotplug_helper: drm_hotplug_helper to add the drm_connector to
 *
 * Returns 0 on success or a negative error otherwise.
 */
static int drm_hotplug_helper_connector_add(struct drm_hotplug_helper *hotplug_helper)
{
	struct drm_device *drm = hotplug_helper->encoder->dev;
	struct drm_connector *connector;

	if (drm_WARN_ON(drm, hotplug_helper->connector))
		return -EBUSY;

	connector = drm_bridge_connector_dynamic_add(drm, hotplug_helper->encoder);
	if (IS_ERR(connector))
		return PTR_ERR(connector);

	hotplug_helper->connector = connector;
	hotplug_helper->event_cb(DRM_HOTPLUG_HELPER_CONNECTOR_ADDED, connector);

	dev_dbg(drm->dev, "added bridge connector\n");

	return 0;
}

/*
 * Removes the connector, which must be present.
 *
 * Must be called with the hotplug_helper->event_mutex locked.
 */
static void drm_hotplug_helper_connector_remove(struct drm_hotplug_helper *hotplug_helper)
{
	struct drm_device *drm = hotplug_helper->encoder->dev;

	if (drm_WARN_ON(drm, !hotplug_helper->connector))
		return;

	dev_dbg(drm->dev, "removing bridge connector\n");

	hotplug_helper->event_cb(DRM_HOTPLUG_HELPER_CONNECTOR_REMOVING, hotplug_helper->connector);
	drm_bridge_connector_dynamic_remove(hotplug_helper->connector);
	hotplug_helper->connector = NULL;
}

/*
 * Propagate the attach chain and possibly add a drm_bridge_connector after
 * a new drm_bridge is hot-plugged.
 *
 * The connector is added only if the pipeline is now complete. This could
 * not be the case for various reasons:
 *
 * - the new bridge is just unrelated to our encoder
 * - the new bridge is not the next one in the pipeline
 * - the new bridge is the next in the pipeline but the pipeline is not yet
 *   complete
 *
 * All these cases are normal, not an error.
 *
 * Must be called with the hotplug_helper->event_mutex locked.
 */
static void drm_hotplug_helper_try_complete(struct drm_hotplug_helper *hotplug_helper)
{
	struct device *dev = hotplug_helper->encoder->dev->dev;
	int err;

	WARN_ON(!mutex_is_locked(&hotplug_helper->event_mutex));

	/*
	 * drm_connector already present, the new bridge must be for
	 * another card
	 */
	if (hotplug_helper->connector)
		return;

	struct drm_bridge *last_bridge __free(drm_bridge_put) =
		drm_bridge_chain_get_last_bridge(hotplug_helper->encoder);

	if (last_bridge) {
		/*
		 * Some bridge(s) already in the chain, propagate the
		 * attach call chain from the current chain tail to newly
		 * hotplugged bridge(s)
		 */
		dev_dbg(dev, "propagate attach after %ps\n", last_bridge->funcs);

		err = last_bridge->funcs->attach(last_bridge, hotplug_helper->encoder,
						 DRM_BRIDGE_ATTACH_NO_CONNECTOR);
		if (err)
			return;
	} else {
		/* Bridge chain still empty, find first bridge and attach */

		const struct device_node *first_bridge_node __free(device_node) =
			of_graph_get_remote_port_parent(hotplug_helper->first_bridge_ep);
		if (!of_device_is_available(first_bridge_node))
			return;

		struct drm_bridge *first_bridge __free(drm_bridge_put) =
			of_drm_find_and_get_bridge(first_bridge_node);
		if (!first_bridge)
			return;

		dev_dbg(dev, "attach chain starting at %ps\n", first_bridge->funcs);

		err = drm_bridge_attach(hotplug_helper->encoder, first_bridge, NULL,
					DRM_BRIDGE_ATTACH_NO_CONNECTOR);
		if (err)
			return;
	}

	/* Add the connector if the encoder chain is now complete */
	if (drm_hotplug_helper_bridge_chain_is_complete(hotplug_helper))
		drm_hotplug_helper_connector_add(hotplug_helper);
}

static int drm_hotplug_helper_handle_event(struct notifier_block *nb,
					   unsigned long event, void *data)
{
	struct drm_hotplug_helper *hotplug_helper =
		container_of(nb, struct drm_hotplug_helper, drm_event_nb);
	struct device *dev = hotplug_helper->encoder->dev->dev;

	guard(mutex)(&hotplug_helper->event_mutex);

	dev_dbg(dev, "received event %lu\n", event);

	switch (event) {
	case DRM_BRIDGE_ADDED:
	case DRM_MIPI_DSI_ATTACHED:
		/*
		 * A bridges hot-plugged, try adding the
		 * drm_bridge_connector
		 */
		drm_hotplug_helper_try_complete(hotplug_helper);
		break;
	case DRM_BRIDGE_DETACHED:
	{
		/*
		 * A bridge was unplugged, remove the drm_bridge_connector
		 * if it's part of the same pipeline
		 */
		struct drm_bridge *bridge = (struct drm_bridge *)data;

		if (hotplug_helper->connector &&
		    bridge->encoder == hotplug_helper->encoder)
			drm_hotplug_helper_connector_remove(hotplug_helper);
		break;
	}
	default:
	}

	return NOTIFY_DONE;
}

static void drmm_hotplug_helper_fini(struct drm_device *dev, void *res)
{
	struct drm_hotplug_helper *hotplug_helper = (struct drm_hotplug_helper *)res;

	guard(mutex)(&hotplug_helper->event_mutex);

	if (hotplug_helper->connector)
		drm_hotplug_helper_connector_remove(hotplug_helper);

	of_node_put(hotplug_helper->first_bridge_ep);
}

static void drmm_hotplug_helper_notifier_unregister(struct drm_device *dev, void *res)
{
	struct notifier_block *nb = (struct notifier_block *)res;

	drm_hotplug_event_notifier_unregister(nb);
}

/**
 * drmm_hotplug_helper_init - Initialise the hotplug helper for an encoder
 * @encoder: the encoder where the bridge chain starts; must be already
 *           associated to the drm_device (e.g. by drm_encoder_init())
 * @event_cb: callback invoked when a drm_connector is added or removed
 * @first_bridge_ep: device tree node of the encoder endpoint connected to
 *                   the first bridge
 *
 * Register to receive hotplug-related events and react to them:
 * - when a new bridge appears: tries to attach the whole bridge chain,
 *   then checks if the pipeline is now complete, and if it is it adds a
 *   drm_bridge_connector (which in turn will add a drm_connector)
 * - when a bridge disappears, remove the drm_bridge_connector (which in
 *   turn will remove the drm_connector)
 *
 * When a connector is added or removed, the @event_cb will be called.
 *
 * The caller does not need to attach the bridge(s) anymore because the
 * hotplug_helper will do it, including at init time in case all bridges
 * are present already.
 *
 * Returns a pointer to the new &drm_hotplug_helper on success, or a
 * negative error pointer otherwise.
 */
struct drm_hotplug_helper *drmm_hotplug_helper_init(struct drm_encoder *encoder,
						    drm_hotplug_helper_event_cb event_cb,
						    struct device_node *first_bridge_ep)
{
	struct drm_hotplug_helper *hotplug_helper;
	int ret;

	if (!encoder || !event_cb || !first_bridge_ep)
		return ERR_PTR(-EINVAL);

	struct drm_device *drm = encoder->dev;
	if (WARN_ON(IS_ERR_OR_NULL(drm)))
		return ERR_PTR(-EINVAL);

	hotplug_helper = drmm_kzalloc(drm, sizeof(*hotplug_helper), GFP_KERNEL);
	if (!hotplug_helper)
		return ERR_PTR(-ENOMEM);

	mutex_init(&hotplug_helper->event_mutex);
	hotplug_helper->encoder = encoder;
	hotplug_helper->event_cb = event_cb;
	hotplug_helper->drm_event_nb.notifier_call = drm_hotplug_helper_handle_event;
	hotplug_helper->first_bridge_ep = of_node_get(first_bridge_ep);

	ret = drmm_add_action_or_reset(drm, drmm_hotplug_helper_fini, hotplug_helper);
	if (ret)
		return ERR_PTR(ret);

	ret = drm_hotplug_event_notifier_register(&hotplug_helper->drm_event_nb);
	if (ret)
		return ERR_PTR(ret);

	ret = drmm_add_action_or_reset(drm, drmm_hotplug_helper_notifier_unregister,
				       &hotplug_helper->drm_event_nb);
	if (ret)
		return ERR_PTR(ret);

	guard(mutex)(&hotplug_helper->event_mutex);
	drm_hotplug_helper_try_complete(hotplug_helper);

	return 0;
}
EXPORT_SYMBOL_GPL(drmm_hotplug_helper_init);
