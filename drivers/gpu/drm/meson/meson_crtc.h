/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2016 BayLibre, SAS
 * Author: Neil Armstrong <narmstrong@baylibre.com>
 * Copyright (C) 2014 Endless Mobile
 *
 * Written by:
 *     Jasper St. Pierre <jstpierre@mecheye.net>
 */

#ifndef __MESON_CRTC_H
#define __MESON_CRTC_H

#include "meson_drv.h"
#include "meson_pipeline.h"

struct meson_crtc_state {
	struct drm_crtc_state base;
	struct meson_vpu_pipeline_state pipe_st;
};

static inline struct meson_crtc_state *
to_meson_crtc_state(struct drm_crtc_state *state)
{
	return container_of(state, struct meson_crtc_state, base);
}

int meson_crtc_create(struct meson_drm *priv);

void meson_crtc_irq(struct meson_drm *priv);

#endif /* __MESON_CRTC_H */
