/*
 * Copyright (c) 2016 Intel Corporation
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that copyright
 * notice and this permission notice appear in supporting documentation, and
 * that the name of the copyright holders not be used in advertising or
 * publicity pertaining to distribution of the software without specific,
 * written prior permission.  The copyright holders make no representations
 * about the suitability of this software for any purpose.  It is provided "as
 * is" without express or implied warranty.
 *
 * THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE
 * OF THIS SOFTWARE.
 */

#ifndef __DRM_BLEND_H__
#define __DRM_BLEND_H__

#include <linux/list.h>
#include <linux/ctype.h>
#include <drm/drm_mode.h>

#define DRM_MODE_BLEND_PREMULTI		0
#define DRM_MODE_BLEND_COVERAGE		1
#define DRM_MODE_BLEND_PIXEL_NONE	2

struct drm_atomic_commit;
struct drm_crtc;
struct drm_device;
struct drm_plane;

static inline bool drm_rotation_90_or_270(unsigned int rotation)
{
	return rotation & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270);
}

#define DRM_BLEND_ALPHA_OPAQUE		0xffff

/**
 * DRM_ROTATION_FMT - printf format string describing a rotation bitmask
 *
 * To be used together with DRM_ROTATION_FMT_ARGS(), e.g.:
 *
 *	seq_printf(m, "rotation=" DRM_ROTATION_FMT "\n",
 *		   DRM_ROTATION_FMT_ARGS(state->rotation));
 *
 * The result names every set bit, separated by single spaces, and ends
 * with the raw value in parentheses, e.g.:
 *
 *	rotate-90 reflect-x (0x00000012)
 *
 * The trailing raw value ensures the output is never empty and never
 * ends with a space, even when no bit is set.
 */
#define DRM_ROTATION_FMT "%s%s%s%s%s%s(0x%08x)"

/**
 * DRM_ROTATION_FMT_ARGS - printf arguments for DRM_ROTATION_FMT
 * @rot: rotation bitmask (DRM_MODE_ROTATE_* | DRM_MODE_REFLECT_*)
 *
 * Evaluates @rot several times: only pass a variable or an expression
 * without side effects.
 */
#define DRM_ROTATION_FMT_ARGS(rot) \
	((rot) & DRM_MODE_ROTATE_0)   ? "rotate-0 "   : "", \
	((rot) & DRM_MODE_ROTATE_90)  ? "rotate-90 "  : "", \
	((rot) & DRM_MODE_ROTATE_180) ? "rotate-180 " : "", \
	((rot) & DRM_MODE_ROTATE_270) ? "rotate-270 " : "", \
	((rot) & DRM_MODE_REFLECT_X)  ? "reflect-x "  : "", \
	((rot) & DRM_MODE_REFLECT_Y)  ? "reflect-y "  : "", \
	(rot)

int drm_plane_create_alpha_property(struct drm_plane *plane);
int drm_plane_create_rotation_property(struct drm_plane *plane,
				       unsigned int rotation,
				       unsigned int supported_rotations);
unsigned int drm_rotation_simplify(unsigned int rotation,
				   unsigned int supported_rotations);

int drm_plane_create_zpos_property(struct drm_plane *plane,
				   unsigned int zpos,
				   unsigned int min, unsigned int max);
int drm_plane_create_zpos_immutable_property(struct drm_plane *plane,
					     unsigned int zpos);
int drm_atomic_normalize_zpos(struct drm_device *dev,
			      struct drm_atomic_commit *state);
int drm_plane_create_blend_mode_property(struct drm_plane *plane,
					 unsigned int supported_modes);
void drm_crtc_attach_background_color_property(struct drm_crtc *crtc);
#endif
