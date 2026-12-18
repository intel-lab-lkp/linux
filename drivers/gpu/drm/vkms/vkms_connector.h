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

#endif /* _VKMS_CONNECTOR_H_ */
