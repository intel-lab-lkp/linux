/* SPDX-License-Identifier: GPL-2.0+ */

#ifndef _VKMS_CONNECTOR_H_
#define _VKMS_CONNECTOR_H_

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
 * vkms_connector_hot_add() - Create a connector after the device is created
 * @vkmsdev: Device to hot-add the connector to
 * @connector_cfg: Connector's configuration
 *
 * Returns:
 * A pointer to the newly created connector or a PTR_ERR on failure.
 */
struct vkms_connector *vkms_connector_hot_add(struct vkms_device *vkmsdev,
					      struct vkms_config_connector *connector_cfg);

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
 * Returns:
 * 0 on success or an error on failure.
 */
int vkms_connector_hot_attach_encoder(struct vkms_connector *connector,
				      struct drm_encoder *encoder);

/**
 * vkms_connector_hot_detach_encoder() - Detach an encoder from a connector
 * after the device is created.
 * @connector: Connector to detach from @encoder
 * @encoder: Target encoder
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
