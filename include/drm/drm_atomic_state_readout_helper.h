/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef DRM_ATOMIC_SRO_HELPER_H_
#define DRM_ATOMIC_SRO_HELPER_H_

struct drm_atomic_commit;
struct drm_atomic_sro_state;
struct drm_device;
struct drm_gem_dma_object;

struct drm_gem_dma_object *
drm_atomic_helper_sro_create_gem_dma_object(struct drm_device *dev,
					    dma_addr_t dma_addr, size_t size);

int
drm_atomic_helper_sro_readout_planes_state(struct drm_device *dev,
					   struct drm_atomic_sro_state *state,
					   struct drm_atomic_commit *commit);
int
drm_atomic_helper_sro_readout_crtcs_state(struct drm_device *dev,
					  struct drm_atomic_sro_state *state,
					  struct drm_atomic_commit *commit);
int
drm_atomic_helper_sro_readout_connectors_state(struct drm_device *dev,
					       struct drm_atomic_sro_state *state,
					       struct drm_atomic_commit *commit);
int
drm_atomic_helper_sro_readout_bridges_state(struct drm_device *dev,
					    struct drm_atomic_sro_state *state,
					    struct drm_atomic_commit *commit);
int
drm_atomic_helper_sro_readout_private_objs_state(struct drm_device *dev,
						 struct drm_atomic_sro_state *state,
						 struct drm_atomic_commit *commit);
struct drm_atomic_sro_state *
drm_atomic_helper_sro_build_state(struct drm_device *dev,
				  struct drm_atomic_commit *commit);
int drm_atomic_helper_sro_readout_state(struct drm_device *dev);
void drm_atomic_helper_sro_install_state(struct drm_atomic_sro_state *state);

#endif /* DRM_ATOMIC_SRO_HELPER_H_ */
