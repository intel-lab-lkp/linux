/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */

#ifndef __VS_DRV_H__
#define __VS_DRV_H__

#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <drm/drm_device.h>
#include <drm/drm_modes.h>

#include "vs_dc.h"

/**
 * struct vs_drm_private - per device state of the PCIe DC8000 driver
 * @base: the DRM device
 * @dc: display controller state
 * @pitch_alignment: buffer pitch alignment required by the DC
 * @flags: host slot this device is plugged into (VS_DC_FLAG_IS_HOST*)
 * @edid_status: result of the last EDID request to the BMC
 * @comm_b2h: BMC to host mailbox
 * @comm_h2b: host to BMC mailbox
 * @scr_addr: address of the memory BAR as seen by the DC DMA engine
 * @bmc_lock: serialises the H2B mailbox transactions and protects @last_mode
 * @last_mode: last mode sent to the BMC, re-sent after a hotplug
 * @irq_lock: protects @vce_fb against the VCE work
 * @single_node_work: re-sends the current mode to the BMC after hotplug
 * @node_type: BMC node type read from the H2B mailbox
 * @vce_work: periodically hands the current frame buffer to the BMC VCE
 * @vce_fb: frame buffer description to hand to the VCE
 */
struct vs_drm_private {
	struct drm_device base;
	struct vs_dc dc;

	unsigned int pitch_alignment;
	unsigned int flags;
	unsigned int edid_status;

	void __iomem *comm_b2h;
	void __iomem *comm_h2b;

	u64 scr_addr;
	struct mutex bmc_lock; /* H2B mailbox transactions and last_mode */
	struct drm_display_mode last_mode;
	spinlock_t irq_lock; /* vce_fb, written by plane updates */
	struct work_struct single_node_work;
	u32 node_type;
#ifdef CONFIG_DRM_VERISILICON_DC8000_VCE
	struct delayed_work vce_work;
	struct video_timing vce_fb;
#endif
};

static inline struct vs_drm_private *to_vs_priv(struct drm_device *drm)
{
	return container_of(drm, struct vs_drm_private, base);
}

static inline struct vs_drm_private *vs_dc_to_priv(struct vs_dc *dc)
{
	return container_of(dc, struct vs_drm_private, dc);
}

/* The PCI device drvdata is the driver private structure */
static inline struct vs_dc *dev_to_vs_dc(struct device *dev)
{
	struct vs_drm_private *priv = dev_get_drvdata(dev);

	return &priv->dc;
}

#endif /* __VS_DRV_H__ */
