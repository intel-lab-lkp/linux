/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */

#ifndef __VS_VIRTUAL_H_
#define __VS_VIRTUAL_H_

#include <drm/drm_connector.h>
#include <drm/drm_encoder.h>

struct drm_device;
struct drm_display_mode;
struct work_struct;

/*
 * The physical connector is owned by the BMC firmware. On the host side it
 * is exposed as a virtual connector whose EDID, hotplug state and mode
 * programming are relayed through the BMC mailbox.
 */
struct vs_virtual_display {
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct device *dc;
	u32 bus_format;
};

static inline struct vs_virtual_display *
to_virtual_display_with_connector(struct drm_connector *connector)
{
	return container_of(connector, struct vs_virtual_display, connector);
}

static inline struct vs_virtual_display *
to_virtual_display_with_encoder(struct drm_encoder *encoder)
{
	return container_of(encoder, struct vs_virtual_display, encoder);
}

int vs_vd_pci_init(struct drm_device *drm_dev);
void vs_vd_pci_deinit(struct drm_device *drm_dev);
enum drm_mode_status vs_vd_mode_valid(struct drm_device *dev,
				      const struct drm_display_mode *mode);
void vs_single_node_work(struct work_struct *work);

#endif /* __VS_VIRTUAL_H_ */
