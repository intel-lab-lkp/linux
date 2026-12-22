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

struct drm_atomic_commit;

int meson_crtc_alloc(struct meson_drm *priv);
int meson_crtc_create(struct meson_drm *priv);

void meson_crtc_commit_tail(struct drm_atomic_commit *state);
void meson_crtc_irq(struct meson_drm *priv);
bool meson_crtc_is_removed(struct drm_crtc *crtc);
void meson_crtc_free_irq(void *data);

#endif /* __MESON_CRTC_H */
