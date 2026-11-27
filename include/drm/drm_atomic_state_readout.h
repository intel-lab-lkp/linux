/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef DRM_ATOMIC_SRO_H_
#define DRM_ATOMIC_SRO_H_

#include <linux/types.h>

struct drm_atomic_commit;
struct drm_connector;
struct drm_connector_state;
struct drm_crtc;
struct drm_crtc_state;
struct drm_device;
struct drm_plane;
struct drm_plane_state;
struct drm_printer;
struct drm_private_obj;
struct drm_private_state;

enum drm_atomic_sro_status_values {
	DRM_ATOMIC_SRO_DISABLED = 0,
	DRM_ATOMIC_SRO_ENABLED,
	DRM_ATOMIC_SRO_SKIP_MISSING_COMPARE,
	DRM_ATOMIC_SRO_SKIP_MISSING_READOUT,
};

extern unsigned int drm_atomic_sro_status;

bool drm_atomic_sro_device_can_readout(struct drm_device *dev);

/**
 * struct __drm_atomic_sro_plane - plane entry of a &struct drm_atomic_sro_state
 */
struct __drm_atomic_sro_plane {
	/**
	 * @ptr:
	 *
	 * The plane the entry belongs to, or NULL if no state has been
	 * stored for it. Set by drm_atomic_sro_set_plane_state().
	 */
	struct drm_plane *ptr;

	/**
	 * @state:
	 *
	 * The plane state read out from hardware, or NULL if there is
	 * none. The &struct drm_atomic_sro_state owns it until it
	 * leaves the container in one of two ways: it is installed as
	 * &drm_plane.state, or it is destroyed by
	 * drm_atomic_sro_state_free().
	 */
	struct drm_plane_state *state;
};

/**
 * struct __drm_atomic_sro_crtc - CRTC entry of a &struct drm_atomic_sro_state
 */
struct __drm_atomic_sro_crtc {
	/**
	 * @ptr:
	 *
	 * The CRTC the entry belongs to, or NULL if no state has been
	 * stored for it. Set by drm_atomic_sro_set_crtc_state().
	 */
	struct drm_crtc *ptr;

	/**
	 * @state:
	 *
	 * The CRTC state read out from hardware, or NULL if there is
	 * none. The &struct drm_atomic_sro_state owns it until it
	 * leaves the container in one of two ways: it is installed as
	 * &drm_crtc.state, or it is destroyed by
	 * drm_atomic_sro_state_free().
	 */
	struct drm_crtc_state *state;
};

/**
 * struct __drm_atomic_sro_connector - connector entry of a &struct drm_atomic_sro_state
 */
struct __drm_atomic_sro_connector {
	/**
	 * @ptr:
	 *
	 * The connector the entry belongs to, or NULL if no state has
	 * been stored for it. Set by drm_atomic_sro_set_connector_state(),
	 * which takes a reference on it. The reference is dropped when
	 * @ptr is set back to NULL.
	 */
	struct drm_connector *ptr;

	/**
	 * @state:
	 *
	 * The connector state read out from hardware, or NULL if there
	 * is none. The &struct drm_atomic_sro_state owns it until it
	 * leaves the container in one of two ways: it is installed as
	 * &drm_connector.state, or it is destroyed by
	 * drm_atomic_sro_state_free().
	 */
	struct drm_connector_state *state;
};

/**
 * struct __drm_atomic_sro_private_obj - private object entry of a &struct drm_atomic_sro_state
 */
struct __drm_atomic_sro_private_obj {
	/**
	 * @ptr:
	 *
	 * The private object the entry belongs to. Set by
	 * drm_atomic_sro_set_private_obj_state().
	 */
	struct drm_private_obj *ptr;

	/**
	 * @state:
	 *
	 * The private object state read out from hardware, or NULL if
	 * there is none. The &struct drm_atomic_sro_state owns it until
	 * it leaves the container in one of two ways: it is installed
	 * as &drm_private_obj.state, or it is destroyed by
	 * drm_atomic_sro_state_free().
	 */
	struct drm_private_state *state;
};

/**
 * struct drm_atomic_sro_state - container for the states read out from hardware
 *
 * Holds the state of the KMS objects of a &struct drm_device as read
 * out from the hardware, before they are installed as the current
 * state of those objects. It is the output of
 * &drm_mode_config_helper_funcs.atomic_sro_build_state, and the input
 * of &drm_mode_config_helper_funcs.atomic_sro_install_state.
 *
 * Drivers should use drm_atomic_sro_get_plane_state() and its CRTC,
 * connector and private object counterparts to look up a state, and
 * the matching drm_atomic_sro_set_plane_state() functions to store one.
 *
 * A container is allocated with drm_atomic_sro_state_alloc() and freed
 * with drm_atomic_sro_state_free().
 */
struct drm_atomic_sro_state {
	/**
	 * @dev:
	 *
	 * The DRM device the states belong to. The container holds a
	 * reference on it, taken by drm_atomic_sro_state_alloc() and
	 * released by drm_atomic_sro_state_free().
	 */
	struct drm_device *dev;

	/**
	 * @planes:
	 *
	 * The plane entries, indexed by drm_plane_index().
	 * &drm_mode_config.num_total_plane entries are allocated.
	 */
	struct __drm_atomic_sro_plane *planes;

	/**
	 * @crtcs:
	 *
	 * The CRTC entries, indexed by drm_crtc_index().
	 * &drm_mode_config.num_crtc entries are allocated.
	 */
	struct __drm_atomic_sro_crtc *crtcs;

	/**
	 * @connectors:
	 *
	 * The connector entries, indexed by drm_connector_index().
	 * @max_connector_index + 1 entries are allocated.
	 */
	struct __drm_atomic_sro_connector *connectors;

	/**
	 * @max_connector_index:
	 *
	 * The highest connector index on @dev when the container was
	 * allocated. Connectors registered afterwards have no entry in
	 * @connectors, and thus no state.
	 */
	unsigned int max_connector_index;

	/**
	 * @private_objs:
	 *
	 * The private object entries. Unlike the other arrays, they
	 * aren't indexed by an object index.
	 * drm_atomic_sro_set_private_obj_state() appends each entry in
	 * the order the states are stored, and
	 * drm_atomic_sro_get_private_obj_state() searches for the
	 * object. One entry per private object on @dev is allocated.
	 */
	struct __drm_atomic_sro_private_obj *private_objs;

	/**
	 * @num_private_objs:
	 *
	 * The number of entries of @private_objs in use.
	 */
	unsigned int num_private_objs;
};

struct drm_atomic_sro_state *drm_atomic_sro_state_alloc(struct drm_device *dev);
void drm_atomic_sro_state_free(struct drm_atomic_sro_state *state);
void drm_atomic_sro_state_print(const struct drm_atomic_sro_state *state,
				struct drm_printer *p);

struct drm_device *
drm_atomic_sro_state_get_device(struct drm_atomic_sro_state *state);

struct drm_plane_state *
drm_atomic_sro_get_plane_state(struct drm_atomic_sro_state *state,
			       struct drm_plane *plane);
void drm_atomic_sro_set_plane_state(struct drm_atomic_sro_state *state,
				    struct drm_plane *plane,
				    struct drm_plane_state *plane_state);
struct drm_crtc_state *
drm_atomic_sro_get_crtc_state(struct drm_atomic_sro_state *state,
			      struct drm_crtc *crtc);
void drm_atomic_sro_set_crtc_state(struct drm_atomic_sro_state *state,
				   struct drm_crtc *crtc,
				   struct drm_crtc_state *crtc_state);
struct drm_connector_state *
drm_atomic_sro_get_connector_state(struct drm_atomic_sro_state *state,
				   struct drm_connector *connector);
void drm_atomic_sro_set_connector_state(struct drm_atomic_sro_state *state,
					struct drm_connector *conn,
					struct drm_connector_state *conn_state);
struct drm_private_state *
drm_atomic_sro_get_private_obj_state(struct drm_atomic_sro_state *state,
				     struct drm_private_obj *private_obj);
void drm_atomic_sro_set_private_obj_state(struct drm_atomic_sro_state *state,
					  struct drm_private_obj *obj,
					  struct drm_private_state *obj_state);

bool drm_atomic_sro_readout_and_compare(struct drm_atomic_commit *commit);

#endif /* DRM_ATOMIC_SRO_H_ */
