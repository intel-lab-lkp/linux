/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */

#ifndef __VS_PLANE_H__
#define __VS_PLANE_H__

#include <drm/drm_fourcc.h>
#include <drm/drm_plane.h>

#include "vs_type.h"

#define MAX_NUM_PLANES		3 /* colour format plane */

struct vs_plane;

struct vs_plane_funcs {
	void (*update)(struct device *dev, struct vs_plane *plane,
		       struct drm_plane *drm_plane,
		       struct drm_atomic_commit *state);
	void (*disable)(struct device *dev, struct vs_plane *plane);
	int (*check)(struct device *dev, struct vs_plane *plane,
		     struct drm_atomic_commit *state);
};

struct vs_plane_state {
	struct drm_plane_state base;

	u32 degamma;
	bool degamma_changed;
};

struct vs_plane {
	struct drm_plane base;
	u8 id;
	dma_addr_t dma_addr[MAX_NUM_PLANES];

	struct drm_property *degamma_mode;

	const struct vs_plane_funcs *funcs;
};

void vs_plane_destroy(struct drm_plane *plane);

struct vs_plane *vs_plane_create(struct drm_device *drm_dev,
				 const struct vs_plane_info *info,
				 unsigned int possible_crtcs);

static inline struct vs_plane *to_vs_plane(struct drm_plane *plane)
{
	return container_of(plane, struct vs_plane, base);
}

static inline struct vs_plane_state *
to_vs_plane_state(struct drm_plane_state *state)
{
	return container_of(state, struct vs_plane_state, base);
}

#endif /* __VS_PLANE_H__ */
