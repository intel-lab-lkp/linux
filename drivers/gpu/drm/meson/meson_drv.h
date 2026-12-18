/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2016 BayLibre, SAS
 * Author: Neil Armstrong <narmstrong@baylibre.com>
 */

#ifndef __MESON_DRV_H
#define __MESON_DRV_H

#include <linux/device.h>
#include <linux/of.h>
#include <linux/regmap.h>

struct drm_crtc;
struct drm_device;
struct drm_plane;
struct meson_drm;
struct meson_rdma_dev;
struct meson_vpu_data;
struct meson_vpu_pipeline;

enum vpu_compatible {
	VPU_COMPATIBLE_GXBB = 0,
	VPU_COMPATIBLE_GXL  = 1,
	VPU_COMPATIBLE_GXM  = 2,
	VPU_COMPATIBLE_G12A = 3,
};

enum {
	MESON_ENC_CVBS = 0,
	MESON_ENC_HDMI,
	MESON_ENC_DSI,
	MESON_ENC_LAST,
};

struct meson_drm_match_data {
	enum vpu_compatible compat;
	const struct meson_vpu_data *vpu_data;
};

struct meson_drm_soc_limits {
	unsigned long long max_hdmi_phy_freq;
};

/**
 * struct meson_osd_state - RGB plane registers applied at vblank
 * @enabled: Whether the OSD is enabled for scanout
 * @commit: Whether the register cache is ready to be applied
 * @alpha_div: Convert premultiplied RGB to straight RGB before the CSC
 * @ctrl_stat: OSD control and global alpha
 * @ctrl_stat2: Pixel alpha replacement control
 * @blk0_cfg: Format and source/destination rectangles
 * @addr: Framebuffer DMA address, including its plane offset
 * @stride: Framebuffer pitch in bytes
 * @height: Framebuffer height in pixels
 * @width: Framebuffer width in pixels
 * @blend_size: OSD blender input size
 */
struct meson_osd_state {
	bool enabled;
	bool commit;
	bool alpha_div;
	u32 ctrl_stat;
	u32 ctrl_stat2;
	u32 blk0_cfg[5];
	u32 addr;
	u32 stride;
	u32 height;
	u32 width;
	u32 blend_size;
};

struct meson_drm {
	struct device *dev;
	enum vpu_compatible compat;
	const struct meson_drm_match_data *match_data;
	void __iomem *io_base;
	struct regmap *hhi;
	int vsync_irq;

	struct meson_rdma_dev *rdma_dev;
	struct meson_canvas *canvas;

	struct drm_device *drm;
	struct drm_crtc *crtc;
	struct drm_plane *primary_plane;
	struct drm_plane *osd2_plane;
	struct drm_plane *overlay_plane;
	void *encoders[MESON_ENC_LAST];

	const struct meson_drm_soc_limits *limits;

	struct meson_vpu_pipeline *pipelines;
	u32 num_pipelines;

	/* Components Data */
	struct {
		unsigned int current_mode;
		bool hdmi_repeat;
		bool venc_repeat;
		bool hdmi_use_enci;
	} venc;

	struct {
		dma_addr_t addr_dma;
		uint32_t *addr;
		unsigned int offset;
	} rdma;
};

static inline int meson_vpu_is_compatible(struct meson_drm *priv,
					  enum vpu_compatible family)
{
	return priv->compat == family;
}

#endif /* __MESON_DRV_H */
