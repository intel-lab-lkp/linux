/* SPDX-License-Identifier: GPL-2.0+ */

#ifndef _VKMS_CONNECTOR_H_
#define _VKMS_CONNECTOR_H_

#include <linux/err.h>
#include <linux/slab.h>

#include "vkms_drv.h"
#include "vkms_config.h"

#define drm_connector_to_vkms_connector(target) \
	container_of(target, struct vkms_connector, base)

/**
 * struct vkms_connector - VKMS custom type wrapping around the DRM connector
 *
 * @base: Base DRM connector
 * @cfg: Configuration of the connector. A reference on it is taken at
 *	 creation and released by a drmm action on device cleanup
 */
struct vkms_connector {
	struct drm_connector base;

	struct vkms_config_connector *cfg;
};

/**
 * vkms_connector_init_static() - Initialize a connector
 * @vkmsdev: VKMS device containing the connector
 * @connector_cfg: Connector's configuration
 *
 * Returns:
 * The connector or an error on failure.
 */
struct vkms_connector *vkms_connector_init_static(struct vkms_device *vkmsdev,
						  struct vkms_config_connector *connector_cfg);

/**
 * vkms_trigger_connector_hotplug() - Update the device's connectors status
 * @vkmsdev: VKMS device to update
 */
void vkms_trigger_connector_hotplug(struct vkms_device *vkmsdev);

/**
 * vkms_connector_snapshot_possible_encoders() - Snapshot the possible encoders of a connector
 * @connector_cfg: Connector's configuration
 * @num_encoders: Output parameter for the number of entries in the snapshot
 *
 * The possible_encoders xarray of @connector_cfg is mutated (xa_alloc/xa_erase)
 * by the configfs link callbacks under the config lock, so it must not be
 * walked without holding that lock. This helper copies the encoder pointers
 * into a freshly allocated array; the caller must hold the config lock and
 * must kfree() the returned array.
 *
 * Returns:
 * A kcalloc'ed array of @num_encoders encoder configs, or an ERR_PTR on
 * failure.
 */
static inline struct vkms_config_encoder **
vkms_connector_snapshot_possible_encoders(struct vkms_config_connector *connector_cfg,
					   unsigned int *num_encoders)
{
	struct vkms_config_encoder *encoder_cfg;
	struct vkms_config_encoder **snapshot;
	unsigned long idx = 0;
	unsigned int n = 0;

	vkms_config_connector_for_each_possible_encoder(connector_cfg, idx, encoder_cfg)
		n++;

	snapshot = kcalloc(n, sizeof(*snapshot), GFP_KERNEL);
	if (!snapshot)
		return ERR_PTR(-ENOMEM);

	n = 0;
	vkms_config_connector_for_each_possible_encoder(connector_cfg, idx, encoder_cfg)
		snapshot[n++] = encoder_cfg;

	*num_encoders = n;
	return snapshot;
}

/**
 * vkms_connector_hot_add() - Create a connector after the device is created
 * @vkmsdev: Device to hot-add the connector to
 * @connector_cfg: Connector's configuration
 * @encoder_cfgs: Snapshot of the connector's possible encoders, taken under
 *		    the config lock with vkms_connector_snapshot_possible_encoders()
 * @num_encoders: Number of entries in @encoder_cfgs
 *
 * The caller must hold dev_lock (to pin the device and the configuration
 * against destruction) but not the config lock; this function takes
 * mode_config.mutex itself around the drm_connector_attach_encoder() calls
 * and the registration. vkms_output_init() calls this at device creation
 * time with the config lock held, which is safe: the device is not
 * registered yet, so no modeset can be in flight and dev_lock serializes
 * configfs against this path.
 *
 * Returns:
 * A pointer to the newly created connector or a PTR_ERR on failure.
 */
struct vkms_connector *vkms_connector_hot_add(struct vkms_device *vkmsdev,
					      struct vkms_config_connector *connector_cfg,
					      struct vkms_config_encoder **encoder_cfgs,
					      unsigned int num_encoders);

/**
 * vkms_connector_hot_remove() - Remove a connector after a device is created
 * @connector: The connector to hot-remove
 */
void vkms_connector_hot_remove(struct vkms_connector *connector);

/**
 * vkms_connector_hot_attach_encoder() - Attach a connector to a encoder after
 * the device is created.
 * @connector: Connector to attach to @encoder
 * @encoder: Target encoder
 *
 * Takes mode_config.mutex internally so that connector->encoder and
 * possible_encoders are accessed under the same lock as the atomic path.
 * The caller must hold dev_lock (to pin the connector against hot-remove)
 * and must not hold the vkms config lock (lock order: dev_lock ->
 * mode_config.mutex -> config->lock).
 *
 * Returns:
 * 0 on success, -EBUSY if a modeset currently owns the connector, or another
 * error on failure.
 */
int vkms_connector_hot_attach_encoder(struct vkms_connector *connector,
				      struct drm_encoder *encoder);

/**
 * vkms_connector_hot_detach_encoder() - Detach an encoder from a connector
 * after the device is created.
 * @connector: Connector to detach from @encoder
 * @encoder: Target encoder
 *
 * Takes mode_config.mutex internally so that connector->encoder and
 * possible_encoders are accessed under the same lock as the atomic path.
 * The caller must hold dev_lock (to pin the connector against hot-remove)
 * and must not hold the vkms config lock (lock order: dev_lock ->
 * mode_config.mutex -> config->lock).
 *
 * Returns: 0 on success, negative errno on failure.
 */
int vkms_connector_hot_detach_encoder(struct vkms_connector *connector,
				      struct drm_encoder *encoder);

/**
 * vkms_connector_update_path_properties() - Update PATH properties for all connectors
 * @vkmsdev: VKMS device
 *
 * This should be called after all connectors are created to ensure parent connectors
 * have valid DRM object IDs.
 */
void vkms_connector_update_path_properties(struct vkms_device *vkmsdev);

#endif /* _VKMS_CONNECTOR_H_ */
