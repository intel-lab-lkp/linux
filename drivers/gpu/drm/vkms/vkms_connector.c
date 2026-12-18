// SPDX-License-Identifier: GPL-2.0+

#include <drm/drm_atomic_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "vkms_config.h"
#include "vkms_connector.h"

/**
 * vkms_connector_build_path_property() - Build the PATH property string for MST connectors
 * @connector: The connector to build the PATH property for
 * @connector_cfg: The connector configuration
 *
 * The PATH property format is:
 *     mst:<drm object ID of root connector>-<dash-separated list of port_id>
 * For nested MST connectors, this builds the full path like mst:45-2-3-4-2
 */
static void vkms_connector_build_path_property(struct vkms_connector *connector,
						       const struct vkms_config_connector *connector_cfg)
{
	const struct vkms_config_connector *current_cfg = connector_cfg;
	const struct vkms_config_connector *root_cfg = NULL;
	struct vkms_connector *root_connector = NULL;
	char path[128]; /* Increased size for nested MST paths */
	int len = 0;
	u8 port_ids[16]; /* Max 16 levels of nesting */
	int port_count = 0;
	int i;

	if (!vkms_config_connector_get_parent(connector_cfg))
		return;

	while (current_cfg) {
		if (!vkms_config_connector_get_parent(current_cfg)) {
			root_cfg = current_cfg;
			break;
		}

		/*
		 * Hard cap on the chain depth: parent links are validated when
		 * the configuration is checked, but this walk can run while
		 * the parent links are being modified concurrently (hot-add runs
		 * outside config->lock), so a loop would spin forever here.
		 * 16 levels matches the MST nesting limit of port_ids[].
		 */
		if (port_count >= ARRAY_SIZE(port_ids)) {
			DRM_ERROR("vkms: connector parent chain deeper than %zu levels, possible loop\n",
				  ARRAY_SIZE(port_ids));
			return;
		}

		port_ids[port_count++] = current_cfg->port_id;

		current_cfg = vkms_config_connector_get_parent(current_cfg);
	}

	if (!root_cfg || !root_cfg->connector)
		return;

	root_connector = root_cfg->connector;

	len = snprintf(path, sizeof(path), "mst:%d", root_connector->base.base.id);

	for (i = port_count - 1; i >= 0; i--) {
		int added = snprintf(path + len, sizeof(path) - len,
				     "-%u", port_ids[i]);
		if (added < 0 || len + added >= sizeof(path))
			return;
		len += added;
	}

	drm_connector_set_path_property(&connector->base, path);
}

/**
 * vkms_connector_update_path_properties() - Update PATH properties for all connectors
 * @vkmsdev: VKMS device
 *
 * This should be called after all connectors are created to ensure parent connectors
 * have valid DRM object IDs.
 */
void vkms_connector_update_path_properties(struct vkms_device *vkmsdev)
{
	struct vkms_config_connector *connector_cfg;

	vkms_config_for_each_connector(vkmsdev->config, connector_cfg)
		if (connector_cfg->connector)
			vkms_connector_build_path_property(connector_cfg->connector, connector_cfg);
}

static enum drm_connector_status vkms_connector_detect(struct drm_connector *connector,
						       bool force)
{
	struct vkms_connector *vkms_connector;
	struct vkms_config_connector *cfg;
	enum drm_connector_status status;

	if (drm_connector_is_unregistered(connector))
		return connector_status_disconnected;

	vkms_connector = drm_connector_to_vkms_connector(connector);

	/*
	 * The connector configuration might not exist if its configfs directory
	 * was deleted. Therefore, use the configuration if present or keep the
	 * current status if we can not access it anymore.
	 */
	status = connector->status;

	cfg = vkms_connector->cfg;
	if (cfg) {
		cfg = vkms_config_connector_get(cfg);
		scoped_guard(mutex, &cfg->config->lock)
			status = vkms_config_connector_get_status(cfg);
		vkms_config_connector_put(cfg);
	}

	return status;
}

static const struct drm_connector_funcs vkms_connector_funcs = {
	.detect = vkms_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static int vkms_connector_read_block(void *context, u8 *buf, unsigned int block, size_t len)
{
	const struct vkms_config_edid *edid = context;

	if (block * len + len > edid->edid_len)
		return 1;
	memcpy(buf, &edid->edid[block * len], len);
	return 0;
}

static int vkms_conn_get_modes(struct drm_connector *connector)
{
	struct vkms_connector *vkms_connector = drm_connector_to_vkms_connector(connector);
	const struct drm_edid *drm_edid = NULL;
	struct vkms_config_edid *edid_cfg = NULL;
	bool edid_enabled = false;
	int count = 0;
	struct vkms_config_connector *cfg = vkms_connector->cfg;

	if (cfg) {
		cfg = vkms_config_connector_get(cfg);
		scoped_guard(mutex, &cfg->config->lock)
			edid_enabled = vkms_config_connector_get_edid_enabled(cfg);
	}

	if (edid_enabled) {
		/*
		 * Pin the EDID blob: kref_get() is atomic and safe under
		 * rcu_read_lock(), and the blob then stays valid for the whole
		 * (sleepable) EDID parsing, without holding the RCU read-side
		 * critical section.
		 */
		edid_cfg = vkms_config_connector_get_edid(cfg);
		if (edid_cfg)
			drm_edid = drm_edid_read_custom(connector,
							vkms_connector_read_block,
							edid_cfg);

		drm_edid_connector_update(connector, drm_edid);

		count = drm_edid_connector_add_modes(connector);

		drm_edid_free(drm_edid);
		vkms_config_edid_put(edid_cfg);
	} else {
		drm_edid_connector_update(connector, NULL);

		count = drm_add_modes_noedid(connector, XRES_MAX, YRES_MAX);
		drm_set_preferred_mode(connector, XRES_DEF, YRES_DEF);
	}

	if (cfg)
		vkms_config_connector_put(cfg);

	return count;
}

static struct drm_encoder *vkms_conn_best_encoder(struct drm_connector *connector)
{
	struct drm_encoder *encoder;

	drm_connector_for_each_possible_encoder(connector, encoder)
		return encoder;

	return NULL;
}

static const struct drm_connector_helper_funcs vkms_conn_helper_funcs = {
	.get_modes    = vkms_conn_get_modes,
	.best_encoder = vkms_conn_best_encoder,
};

/**
 * vkms_connector_init - Common initialization for all vkms connectors
 * @connector: Already allocated connector
 * @connector_cfg: Configuration to apply
 *
 * Returns: 0 on success, errno on error
 */
static int __must_check vkms_connector_init(struct vkms_connector *connector,
					    struct vkms_config_connector *connector_cfg)
{
	int ret = 0;

	if (vkms_config_connector_get_supported_colorspaces(connector_cfg) &&
	    (connector_cfg->type == DRM_MODE_CONNECTOR_HDMIA ||
	     connector_cfg->type == DRM_MODE_CONNECTOR_HDMIB ||
	     connector_cfg->type == DRM_MODE_CONNECTOR_DisplayPort ||
	     connector_cfg->type == DRM_MODE_CONNECTOR_eDP)) {
		struct vkms_device *vkmsdev = drm_device_to_vkms_device(connector->base.dev);

		bool hdmi = connector_cfg->type == DRM_MODE_CONNECTOR_HDMIA ||
			    connector_cfg->type == DRM_MODE_CONNECTOR_HDMIB;
		connector->base.colorspace_property = hdmi ?
			vkmsdev->hdmi_colorspace_property :
			vkmsdev->dp_colorspace_property;

			ret = drm_connector_attach_colorspace_property(&connector->base);
			if (ret) {
				connector->base.colorspace_property = NULL;
				return ret;
			}
	}
	drm_connector_attach_hdr_output_metadata_property(&connector->base);

	/*
	 * The DRM core skips Virtual connectors when attaching the EDID
	 * property; attach it here so an EDID set later can be stored.
	 */
	if (connector_cfg->type == DRM_MODE_CONNECTOR_VIRTUAL)
		drm_connector_attach_edid_property(&connector->base);

	if (vkms_config_connector_get_parent(connector_cfg))
		drm_object_attach_property(&connector->base.base,
					   connector->base.dev->mode_config.path_property, 0);

	return 0;
}

static void vkms_connector_static_cfg_release(struct drm_device *dev, void *res)
{
	struct vkms_connector *connector = res;

	if (connector->cfg) {
		scoped_guard(mutex, &connector->cfg->config->lock)
			connector->cfg->connector = NULL;
		vkms_config_connector_put(connector->cfg);
		connector->cfg = NULL;
	}
}

struct vkms_connector *vkms_connector_init_static(struct vkms_device *vkmsdev,
						  struct vkms_config_connector *connector_cfg)
{
	struct drm_device *dev = &vkmsdev->drm;
	struct vkms_connector *connector;
	int ret;

	connector = drmm_kzalloc(dev, sizeof(*connector), GFP_KERNEL);
	if (!connector)
		return ERR_PTR(-ENOMEM);

	ret = drmm_connector_init(dev, &connector->base, &vkms_connector_funcs,
				  vkms_config_connector_get_type(connector_cfg), NULL);
	if (ret)
		return ERR_PTR(ret);

	ret = vkms_connector_init(connector, connector_cfg);
	if (ret)
		return ERR_PTR(ret);

	drm_connector_helper_add(&connector->base, &vkms_conn_helper_funcs);

	connector->cfg = connector_cfg;
	vkms_config_connector_get(connector_cfg);
	ret = drmm_add_action_or_reset(dev, vkms_connector_static_cfg_release,
				       connector);
	if (ret) {
		/* The release action was not registered: drop the kref here */
		connector->cfg = NULL;
		vkms_config_connector_put(connector_cfg);
		return ERR_PTR(ret);
	}

	return connector;
}

static void vkms_connector_dynamic_destroy(struct drm_connector *connector)
{
	struct vkms_connector *vkms_connector = drm_connector_to_vkms_connector(connector);

	/*
	 * The colorspace property is shared between all connectors of the
	 * device and owned by it (freed by drm_mode_config_cleanup()), so
	 * only drop this connector's reference instead of destroying it.
	 */
	connector->colorspace_property = NULL;

	drm_connector_cleanup(connector);

	if (vkms_connector->cfg)
		vkms_config_connector_put(vkms_connector->cfg);
	kfree(vkms_connector);
}

static const struct drm_connector_funcs vkms_dynamic_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
	.destroy = vkms_connector_dynamic_destroy,
	.detect = vkms_connector_detect,
};

void vkms_trigger_connector_hotplug(struct vkms_device *vkmsdev)
{
	struct drm_device *dev = &vkmsdev->drm;

	drm_kms_helper_hotplug_event(dev);
}

struct vkms_connector *vkms_connector_hot_add(struct vkms_device *vkmsdev,
					      struct vkms_config_connector *connector_cfg,
					      struct vkms_config_encoder **encoder_cfgs,
					      unsigned int num_encoders)
{
	struct vkms_connector *connector = NULL;
	struct drm_connector_state *conn_state;
	unsigned int i;
	int ret;

	connector = kzalloc_obj(*connector, GFP_KERNEL);
	if (!connector)
		return ERR_PTR(-ENOMEM);

	ret = drm_connector_dynamic_init(&vkmsdev->drm,
					 &connector->base,
					 &vkms_dynamic_connector_funcs,
					 connector_cfg->type,
					 NULL);
	if (ret) {
		kfree(connector);
		return ERR_PTR(ret);
	}

	drm_connector_helper_add(&connector->base, &vkms_conn_helper_funcs);

	ret = 0;
	scoped_guard(mutex, &vkmsdev->drm.mode_config.mutex) {
		for (i = 0; i < num_encoders; i++) {
			ret = drm_connector_attach_encoder(&connector->base,
							   encoder_cfgs[i]->encoder);
			if (ret)
				break;
		}
	}
	if (ret) {
		drm_connector_put(&connector->base);
		return ERR_PTR(ret);
	}

	conn_state = drm_atomic_helper_connector_create_state(&connector->base);
	if (IS_ERR(conn_state)) {
		drm_connector_put(&connector->base);
		return ERR_CAST(conn_state);
	}
	connector->base.state = conn_state;

	ret = vkms_connector_init(connector, connector_cfg);
	if (ret) {
		drm_connector_put(&connector->base);
		return ERR_PTR(ret);
	}

	vkms_connector_build_path_property(connector, connector_cfg);

	/*
	 * Attach the configuration before registration and serialize the
	 * registration with in-flight probes: drm_mode_getconnector() holds
	 * dev->mode_config.mutex for the whole duration of the probe and the
	 * detect()/get_modes() callbacks read connector->cfg. Registering
	 * under the same mutex prevents a probe from observing the new
	 * connector before it is fully set up.
	 */
	vkms_config_connector_get(connector_cfg);
	connector->cfg = connector_cfg;

	scoped_guard(mutex, &connector->base.dev->mode_config.mutex)
		ret = drm_connector_dynamic_register(&connector->base);

	if (ret) {
		drm_connector_put(&connector->base);
		return ERR_PTR(ret);
	}

	return connector;
}

void vkms_connector_hot_remove(struct vkms_connector *connector)
{
	drm_connector_unregister(&connector->base);

	scoped_guard(mutex, &connector->base.dev->mode_config.mutex) {
		if (connector->cfg) {
			scoped_guard(mutex, &connector->cfg->config->lock)
				connector->cfg->connector = NULL;
		}
	}

	drm_connector_put(&connector->base);
}

int vkms_connector_hot_attach_encoder(struct vkms_connector *connector,
				      struct drm_encoder *encoder)
{
	scoped_guard(mutex, &connector->base.dev->mode_config.mutex) {
		if (connector->base.encoder)
			return -EBUSY;

		return drm_connector_attach_encoder(&connector->base, encoder);
	}
}

int vkms_connector_hot_detach_encoder(struct vkms_connector *connector,
				      struct drm_encoder *encoder)
{
	scoped_guard(mutex, &connector->base.dev->mode_config.mutex)
		return drm_connector_detach_encoder(&connector->base, encoder);
}
