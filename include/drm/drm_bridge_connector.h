/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright (C) 2019 Laurent Pinchart <laurent.pinchart@ideasonboard.com>
 */

#ifndef __DRM_BRIDGE_CONNECTOR_H__
#define __DRM_BRIDGE_CONNECTOR_H__

struct drm_connector;
struct drm_device;
struct drm_encoder;
struct drm_bridge_connector;

struct drm_connector *drm_bridge_connector_init(struct drm_device *drm,
						struct drm_encoder *encoder);
struct drm_connector *drm_bridge_connector_dynamic_add(struct drm_device *drm,
						       struct drm_encoder *encoder);
void drm_bridge_connector_dynamic_remove(struct drm_connector *connector);

#endif /* __DRM_BRIDGE_CONNECTOR_H__ */
