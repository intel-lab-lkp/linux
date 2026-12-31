/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GMA500_MSVDX_H
#define GMA500_MSVDX_H

#include <linux/kconfig.h>

struct drm_device;

#if IS_ENABLED(CONFIG_DRM_GMA500_MTX)
int gma500_msvdx_init(struct drm_device *dev);
void gma500_msvdx_fini(struct drm_device *dev);
#else
static inline int gma500_msvdx_init(struct drm_device *dev)
{
	return 0;
}

static inline void gma500_msvdx_fini(struct drm_device *dev)
{
}
#endif
#endif
