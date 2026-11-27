// SPDX-License-Identifier: GPL-2.0-or-later

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_readout.h>
#include <drm/drm_atomic_state_readout_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_colorop.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_rect.h>
#include <drm/drm_vblank.h>

#include <linux/clk.h>
#include <linux/gfp.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>

static void drm_atomic_helper_sro_gem_dma_free(struct drm_gem_object *gem_obj)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(gem_obj);

	drm_dbg_kms(gem_obj->dev,
		    "Freed read out buffer at %pad, size %zu\n",
		    &dma_obj->dma_addr, gem_obj->size);

	/*
	 * The backing memory was allocated outside of the kernel memory
	 * allocators, and isn't ours to free.
	 */
	drm_gem_object_release(gem_obj);

	kfree(dma_obj);
}

static int drm_atomic_helper_sro_gem_dma_open(struct drm_gem_object *gem_obj,
					      struct drm_file *file)
{
	return -ENODEV;
}

static void drm_atomic_helper_sro_gem_dma_print_info(struct drm_printer *p,
						     unsigned int indent,
						     const struct drm_gem_object *gem_obj)
{
	const struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(gem_obj);

	drm_printf_indent(p, indent, "dma_addr=%pad\n", &dma_obj->dma_addr);
}

/*
 * The backing memory has neither pages, nor a DMA mapping, nor a CPU
 * mapping we created, so the objects can't be mapped in the kernel.
 * Userspace couldn't do anything useful with them either, so creating
 * a handle, through GETFB2 for example, fails.
 *
 * The GEM DMA helpers depend on the KMS helpers, so the functions can't
 * use the drm_gem_dma_object_*() helpers.
 */
static const struct drm_gem_object_funcs drm_atomic_helper_sro_gem_dma_funcs = {
	.free = drm_atomic_helper_sro_gem_dma_free,
	.open = drm_atomic_helper_sro_gem_dma_open,
	.print_info = drm_atomic_helper_sro_gem_dma_print_info,
};

/**
 * drm_atomic_helper_sro_create_gem_dma_object - create a DMA GEM object for a read out buffer
 * @dev: DRM device
 * @dma_addr: DMA address of the buffer, as seen by the device
 * @size: size of the buffer
 *
 * Creates a DMA GEM object backed by a buffer that was allocated
 * outside of the kernel memory allocators, typically the framebuffer
 * the firmware left the hardware scanning out. Drivers using the GEM
 * DMA helpers can attach it to the framebuffer they reconstruct in
 * their &drm_plane_funcs.atomic_sro_readout_state implementation, so
 * that the framebuffer helpers, and drm_fb_dma_get_gem_addr() in
 * particular, work as usual.
 *
 * The object never frees its backing memory. It is a bare
 * &struct drm_gem_dma_object, so drivers providing their own GEM
 * object type through &drm_driver.gem_create_object can't use this
 * function.
 *
 * Such a buffer might not be accessible from the CPU at all: it can be
 * part of a reserved memory region or a carveout, or be protected from
 * the CPU accesses at the kernel exception level, and there is no way
 * to tell. The buffer is thus never mapped: the
 * &drm_gem_dma_object.vaddr field of the object is NULL, and vmap()
 * fails. Userspace can't create a handle to the object either, so it
 * can't be exported or mapped to userspace.
 *
 * Returns:
 * A struct drm_gem_dma_object * on success or an ERR_PTR()-encoded negative
 * error code on failure.
 */
struct drm_gem_dma_object *
drm_atomic_helper_sro_create_gem_dma_object(struct drm_device *dev,
					    dma_addr_t dma_addr, size_t size)
{
	struct drm_gem_dma_object *dma_obj;
	struct drm_gem_object *gem_obj;

	if (!size)
		return ERR_PTR(-EINVAL);

	/*
	 * The driver code would cast the object to its own GEM object
	 * type, and access memory past the end of our allocation.
	 */
	if (drm_WARN_ON(dev, dev->driver->gem_create_object))
		return ERR_PTR(-EOPNOTSUPP);

	dma_obj = kzalloc_obj(*dma_obj);
	if (!dma_obj)
		return ERR_PTR(-ENOMEM);

	gem_obj = &dma_obj->base;
	gem_obj->funcs = &drm_atomic_helper_sro_gem_dma_funcs;

	drm_gem_private_object_init(dev, gem_obj, round_up(size, PAGE_SIZE));

	dma_obj->dma_addr = dma_addr;

	drm_dbg_kms(dev, "Read out buffer at %pad, size %zu\n",
		    &dma_addr, size);

	return dma_obj;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_create_gem_dma_object);

static unsigned long calc_pixel_clock_hz(unsigned int htotal,
					 unsigned int vtotal,
					 unsigned int refresh,
					 unsigned int freq_div)
{
	u64 rate = (u64)htotal * vtotal * refresh;

	return div_u64(rate * 1000, freq_div);
}

static bool pixel_clock_within_tolerance(unsigned long expected,
					 unsigned long actual,
					 unsigned int tolerance)
{
	unsigned long long lowest = (unsigned long long)expected * (1000 - tolerance);
	unsigned long long highest = (unsigned long long)expected * (1000 + tolerance);

	do_div(lowest, 1000);
	do_div(highest, 1000);

	return actual >= lowest && actual <= highest;
}

static const unsigned int refresh_tries[] = {30, 50, 60};
static const unsigned int refresh_factors_tries[] = {1000, 1001};

/**
 * drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance - match a clock to a refresh rate
 * @dev: DRM device
 * @clk: pixel clock driving the display
 * @htotal: total horizontal size of the mode, blanking included
 * @vtotal: total vertical size of the mode, blanking included
 * @tolerance: maximum difference between the rate of @clk and the pixel
 *             clock of a standard mode, in per mille. Must be lower
 *             than 1000.
 * @pixel_clock_hz: optional location to store the pixel clock rate of
 *                  the matching standard mode, in Hz
 *
 * The timings a driver reads out of the hardware don't hold the refresh
 * rate, which a &struct drm_display_mode needs. The driver can derive it
 * from the rate of the pixel clock instead, assuming that the mode uses
 * one of the 30, 50 and 60 Hz standard refresh rates, with or without
 * the 1000/1001 factor of the NTSC compatible ones (29.97 and 59.94 Hz,
 * for example).
 *
 * This function computes the pixel clock rate each of those refresh
 * rates would require for @htotal and @vtotal, and picks the one
 * closest to the rate of @clk.
 *
 * The refresh rate it returns is the nominal one, 60 for 59.94 Hz. The
 * 1000/1001 factor is only visible in @pixel_clock_hz, which is set to
 * the pixel clock rate of the standard mode, not to the actual rate of
 * @clk. It is left untouched if no standard mode matches.
 *
 * Returns:
 * The refresh rate in Hz, which is either 30, 50 or 60, or 0 if the
 * rate of @clk is further than @tolerance from the pixel clock of every
 * standard mode, or if @tolerance is invalid.
 */
unsigned int
drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance(struct drm_device *dev,
							   struct clk *clk,
							   unsigned int htotal,
							   unsigned int vtotal,
							   unsigned int tolerance,
							   unsigned long *pixel_clock_hz)
{
	unsigned long actual_clk_rate = clk_get_rate(clk);
	unsigned long best_clk_rate = 0;
	unsigned long best_rate_diff = ULONG_MAX;
	unsigned int best_refresh = 0;
	unsigned int i, j;

	if (tolerance >= 1000)
		return 0;

	drm_dbg(dev, "Actual clock rate is %lu\n", actual_clk_rate);

	for (i = 0; i < ARRAY_SIZE(refresh_tries); i++) {
		for (j = 0; j < ARRAY_SIZE(refresh_factors_tries); j++) {
			unsigned int try_refresh = refresh_tries[i];
			unsigned int try_factor = refresh_factors_tries[j];
			unsigned long try_clk_rate = calc_pixel_clock_hz(htotal,
									 vtotal,
									 try_refresh,
									 try_factor);
			unsigned long diff;

			drm_dbg(dev, "Evaluating refresh %u, factor %u, rate %lu\n",
				try_refresh, try_factor, try_clk_rate);

			if (try_clk_rate == actual_clk_rate) {
				drm_dbg(dev, "Found exact match. Stopping.\n");
				best_refresh = try_refresh;
				best_clk_rate = try_clk_rate;
				goto out;
			}

			diff = abs_diff(actual_clk_rate, try_clk_rate);
			if (diff < best_rate_diff) {
				drm_dbg(dev, "Found new candidate. Difference is %lu\n", diff);
				best_refresh = try_refresh;
				best_clk_rate = try_clk_rate;
				best_rate_diff = diff;
			}
		}
	}

	/*
	 * The clock rate doesn't exactly match any standard refresh
	 * rate, but the clock driver might not be able to produce the
	 * exact rate and round it instead. Accept the closest standard
	 * rate if the clock is within the tolerance of its pixel clock.
	 *
	 * Otherwise, the mode we would report would be plain wrong.
	 * Report the configuration as unsupported by returning 0, so
	 * that the caller falls back on the regular initialization
	 * path.
	 */
	if (!pixel_clock_within_tolerance(best_clk_rate, actual_clk_rate, tolerance)) {
		drm_dbg_kms(dev,
			    "Clock rate %lu doesn't match any standard refresh rate\n",
			    actual_clk_rate);
		return 0;
	}

out:
	drm_dbg_kms(dev, "Best candidate is %u Hz, pixel clock rate %lu Hz",
		    best_refresh, best_clk_rate);

	if (pixel_clock_hz)
		*pixel_clock_hz = best_clk_rate;

	return best_refresh;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance);

/**
 * drm_atomic_helper_sro_find_refresh_from_clk - match a clock to a refresh rate
 * @dev: DRM device
 * @clk: pixel clock driving the display
 * @htotal: total horizontal size of the mode, blanking included
 * @vtotal: total vertical size of the mode, blanking included
 * @pixel_clock_hz: optional location to store the pixel clock rate of
 *                  the matching standard mode, in Hz
 *
 * Same as drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance(),
 * with a tolerance of 0.5%, which is the one VESA DMT defines for the
 * pixel clock.
 *
 * Returns:
 * The refresh rate in Hz, which is either 30, 50 or 60, or 0 if the
 * rate of @clk is further than 0.5% from the pixel clock of every
 * standard mode.
 */
unsigned int
drm_atomic_helper_sro_find_refresh_from_clk(struct drm_device *dev,
					    struct clk *clk,
					    unsigned int htotal,
					    unsigned int vtotal,
					    unsigned long *pixel_clock_hz)
{
	/*
	 * VESA DMT defines a tolerance of 0.5% on the pixel clock,
	 * while the CVT spec reuses that tolerance in its examples, so
	 * it looks to be a good default tolerance. Define it to 5 per
	 * mille to avoid floating point operations.
	 */
	return drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance(dev,
									  clk,
									  htotal,
									  vtotal,
									  5,
									  pixel_clock_hz);
}
EXPORT_SYMBOL(drm_atomic_helper_sro_find_refresh_from_clk);

static int
drm_atomic_helper_sro_readout_plane_state(struct drm_device *dev,
					  struct drm_atomic_sro_state *state,
					  struct drm_plane *plane)
{
	const struct drm_plane_funcs *plane_funcs = plane->funcs;
	struct drm_plane_state *plane_state;
	int ret;

	if (!plane_funcs->atomic_sro_readout_state) {
		/*
		 * Missing readout implementations are only allowed
		 * when drm.atomic_readout skips them, but the object
		 * still needs a valid state: fall back to a pristine
		 * state, like drm_mode_config_create_state() would.
		 */
		drm_warn(dev, "No plane readout implementation.");

		plane_state = plane_funcs->atomic_create_state(plane);
		if (drm_WARN_ON(dev, IS_ERR(plane_state)))
			return PTR_ERR(plane_state);

		drm_atomic_sro_set_plane_state(state, plane, plane_state);
		return 0;
	}

	drm_dbg_kms(dev, "Initializing Plane %s state.\n", plane->name);

	plane_state = plane_funcs->atomic_create_state(plane);
	if (drm_WARN_ON(dev, IS_ERR(plane_state)))
		return PTR_ERR(plane_state);

	ret = plane_funcs->atomic_sro_readout_state(plane, state,
						    plane_state);
	if (ret) {
		drm_dbg_kms(dev, "Plane %s readout failed: %pe\n",
			    plane->name, ERR_PTR(ret));
		plane_funcs->atomic_destroy_state(plane, plane_state);
		return ret;
	}

	drm_atomic_sro_set_plane_state(state, plane, plane_state);

	return 0;
}

static int
drm_atomic_helper_sro_readout_commit_planes_state(struct drm_device *dev,
						  struct drm_atomic_sro_state *state,
						  struct drm_atomic_commit *commit)
{
	struct drm_plane_state *new_plane_state;
	struct drm_plane *plane;
	unsigned int i;
	int ret;

	if (!commit)
		return -EINVAL;

	for_each_new_plane_in_state(commit, plane, new_plane_state, i) {
		ret = drm_atomic_helper_sro_readout_plane_state(dev, state, plane);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * drm_atomic_helper_sro_readout_planes_state - read out all plane states from hardware
 * @dev: DRM device
 * @state: SRO state container to fill
 * @commit: optional atomic commit limiting the objects to read out
 *
 * Iterates over the planes that have a state in @commit when it isn't
 * NULL, or over all the planes of @dev otherwise. For each, allocates
 * a state via atomic_create_state, and calls the plane's
 * atomic_sro_readout_state hook to fill it from hardware.
 *
 * RETURNS:
 *
 * 0 on success, a negative error code otherwise.
 */
int
drm_atomic_helper_sro_readout_planes_state(struct drm_device *dev,
					   struct drm_atomic_sro_state *state,
					   struct drm_atomic_commit *commit)
{
	struct drm_plane *plane;
	int ret;

	might_alloc(GFP_KERNEL);

	if (commit)
		return drm_atomic_helper_sro_readout_commit_planes_state(dev, state, commit);

	drm_for_each_plane(plane, dev) {
		ret = drm_atomic_helper_sro_readout_plane_state(dev, state, plane);
		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_readout_planes_state);

static int
drm_atomic_helper_sro_readout_crtc_state(struct drm_device *dev,
					 struct drm_atomic_sro_state *state,
					 struct drm_crtc *crtc)
{
	const struct drm_crtc_funcs *crtc_funcs = crtc->funcs;
	struct drm_crtc_state *crtc_state;
	int ret;

	if (!crtc_funcs->atomic_sro_readout_state) {
		/*
		 * Missing readout implementations are only allowed
		 * when drm.atomic_readout skips them, but the object
		 * still needs a valid state: fall back to a pristine
		 * state, like drm_mode_config_create_state() would.
		 */
		drm_warn(dev, "No CRTC readout implementation.");

		crtc_state = crtc_funcs->atomic_create_state(crtc);
		if (drm_WARN_ON(dev, IS_ERR(crtc_state)))
			return PTR_ERR(crtc_state);

		drm_atomic_sro_set_crtc_state(state, crtc, crtc_state);
		return 0;
	}

	drm_dbg_kms(dev, "Initializing CRTC %s state.\n", crtc->name);

	crtc_state = crtc_funcs->atomic_create_state(crtc);
	if (drm_WARN_ON(dev, IS_ERR(crtc_state)))
		return PTR_ERR(crtc_state);

	ret = crtc_funcs->atomic_sro_readout_state(crtc, state, crtc_state);
	if (ret) {
		drm_dbg_kms(dev, "CRTC %s readout failed: %pe\n",
			    crtc->name, ERR_PTR(ret));
		crtc_funcs->atomic_destroy_state(crtc, crtc_state);
		return ret;
	}

	drm_atomic_sro_set_crtc_state(state, crtc, crtc_state);

	return 0;
}

static int
drm_atomic_helper_sro_readout_commit_crtcs_state(struct drm_device *dev,
						 struct drm_atomic_sro_state *state,
						 struct drm_atomic_commit *commit)
{
	struct drm_crtc_state *new_crtc_state, *readout_crtc_state;
	struct drm_crtc *crtc;
	unsigned int i;
	int ret;

	if (!commit)
		return -EINVAL;

	for_each_new_crtc_in_state(commit, crtc, new_crtc_state, i) {
		ret = drm_atomic_helper_sro_readout_crtc_state(dev, state, crtc);
		if (ret)
			return ret;

		/*
		 * A commit can include a CRTC without including all the
		 * planes and connectors enabled on it, a plane property
		 * update for instance, but the readout CRTC state needs a
		 * complete plane_mask, connector_mask and encoder_mask to
		 * compare against the committed one.
		 *
		 * Only the objects of the commit are read out, as their
		 * locks are the only ones held, so report the objects the
		 * commit doesn't touch as enabled: the commit doesn't
		 * affect them, and the objects it does affect are
		 * verified by their own comparison hooks.
		 */
		readout_crtc_state = drm_atomic_sro_get_crtc_state(state, crtc);
		if (readout_crtc_state) {
			readout_crtc_state->plane_mask |= new_crtc_state->plane_mask;
			readout_crtc_state->connector_mask |= new_crtc_state->connector_mask;
			readout_crtc_state->encoder_mask |= new_crtc_state->encoder_mask;
		}
	}

	return 0;
}

/**
 * drm_atomic_helper_sro_readout_crtcs_state - read out all CRTC states from hardware
 * @dev: DRM device
 * @state: SRO state container to fill
 * @commit: optional atomic commit limiting the objects to read out
 *
 * Iterates over the CRTCs that have a state in @commit when it isn't
 * NULL, or over all the CRTCs of @dev otherwise. For each, allocates a
 * state via atomic_create_state, and calls the CRTC's
 * atomic_sro_readout_state hook to fill it from hardware.
 *
 * RETURNS:
 *
 * 0 on success, a negative error code otherwise.
 */
int
drm_atomic_helper_sro_readout_crtcs_state(struct drm_device *dev,
					  struct drm_atomic_sro_state *state,
					  struct drm_atomic_commit *commit)
{
	struct drm_crtc *crtc;
	int ret;

	might_alloc(GFP_KERNEL);

	if (commit)
		return drm_atomic_helper_sro_readout_commit_crtcs_state(dev, state, commit);

	drm_for_each_crtc(crtc, dev) {
		ret = drm_atomic_helper_sro_readout_crtc_state(dev, state, crtc);
		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_readout_crtcs_state);

static int
drm_atomic_helper_sro_readout_connector_state(struct drm_device *dev,
					      struct drm_atomic_sro_state *state,
					      struct drm_connector *connector)
{
	const struct drm_connector_funcs *conn_funcs = connector->funcs;
	struct drm_connector_state *conn_state;
	int ret;

	/*
	 * The connectors array of the SRO state is sized when the
	 * container is allocated, but the connector list isn't frozen
	 * and a connector, like a DP-MST one, might have been
	 * registered since then. It has no entry to store its state
	 * into, so skip it: drm_atomic_helper_sro_install_state() then
	 * leaves its current state untouched, and the comparison after
	 * a commit reports a mismatch since it has no readout state.
	 */
	if (drm_connector_index(connector) > state->max_connector_index) {
		drm_warn(dev,
			 "[CONNECTOR:%d:%s] Registered after the readout state was allocated, skipping.\n",
			 connector->base.id, connector->name);
		return 0;
	}

	if (!conn_funcs->atomic_sro_readout_state) {
		/*
		 * Missing readout implementations are only allowed
		 * when drm.atomic_readout skips them, but the object
		 * still needs a valid state: fall back to a pristine
		 * state, like drm_mode_config_create_state() would.
		 */
		drm_warn(dev, "No connector readout implementation.");

		conn_state = conn_funcs->atomic_create_state(connector);
		if (drm_WARN_ON(dev, IS_ERR(conn_state)))
			return PTR_ERR(conn_state);

		drm_atomic_sro_set_connector_state(state, connector, conn_state);
		return 0;
	}

	drm_dbg_kms(dev, "Initializing connector %s state.\n",
		    connector->name);

	conn_state = conn_funcs->atomic_create_state(connector);
	if (drm_WARN_ON(dev, IS_ERR(conn_state)))
		return PTR_ERR(conn_state);

	ret = conn_funcs->atomic_sro_readout_state(connector, state,
						   conn_state);
	if (ret) {
		drm_dbg_kms(dev, "Connector %s readout failed: %pe\n",
			    connector->name, ERR_PTR(ret));
		conn_funcs->atomic_destroy_state(connector, conn_state);
		return ret;
	}

	drm_atomic_sro_set_connector_state(state, connector, conn_state);

	return 0;
}

static int
drm_atomic_helper_sro_readout_commit_connectors_state(struct drm_device *dev,
						      struct drm_atomic_sro_state *state,
						      struct drm_atomic_commit *commit)
{
	struct drm_connector_state *new_connector_state;
	struct drm_connector *connector;
	unsigned int i;
	int ret;

	if (!commit)
		return -EINVAL;

	for_each_new_connector_in_state(commit, connector, new_connector_state, i) {
		ret = drm_atomic_helper_sro_readout_connector_state(dev, state, connector);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * drm_atomic_helper_sro_readout_connectors_state - read out all connector states from hardware
 * @dev: DRM device
 * @state: SRO state container to fill
 * @commit: optional atomic commit limiting the objects to read out
 *
 * Iterates over the connectors that have a state in @commit when it
 * isn't NULL, or over all the connectors of @dev otherwise. For each,
 * allocates a state via atomic_create_state, and calls the connector's
 * atomic_sro_readout_state hook to fill it from hardware.
 *
 * RETURNS:
 *
 * 0 on success, a negative error code otherwise.
 */
int
drm_atomic_helper_sro_readout_connectors_state(struct drm_device *dev,
					       struct drm_atomic_sro_state *state,
					       struct drm_atomic_commit *commit)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	int ret;

	might_alloc(GFP_KERNEL);

	if (commit)
		return drm_atomic_helper_sro_readout_commit_connectors_state(dev, state, commit);

	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		ret = drm_atomic_helper_sro_readout_connector_state(dev, state, connector);
		if (ret) {
			drm_connector_list_iter_end(&conn_iter);
			return ret;
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_readout_connectors_state);

static int
drm_atomic_helper_sro_readout_bridge_state(struct drm_device *dev,
					   struct drm_atomic_sro_state *state,
					   struct drm_bridge *bridge)
{
	struct drm_private_obj *bridge_obj = &bridge->base;
	const struct drm_private_state_funcs *bridge_obj_funcs =
		bridge_obj->funcs;
	struct drm_private_state *bridge_obj_state;
	int ret;

	/*
	 * The same bridge chain can be reached through several
	 * connectors of the commit. This happens for instance when a
	 * commit disables a connector and routes another one to its
	 * encoder: the chain is then reached through the old state of
	 * the connector being disabled and through the new state of
	 * the connector taking over. Don't read a bridge out twice.
	 */
	if (drm_atomic_sro_get_private_obj_state(state, bridge_obj))
		return 0;

	if (!bridge_obj_funcs->atomic_sro_readout_state) {
		/*
		 * Missing readout implementations are only allowed
		 * when drm.atomic_readout skips them, but the object
		 * still needs a valid state: fall back to a pristine
		 * state, like drm_mode_config_create_state() would.
		 */
		drm_warn(dev, "No bridge %s readout implementation.",
			 bridge->name);

		bridge_obj_state = bridge_obj_funcs->atomic_create_state(bridge_obj);
		if (drm_WARN_ON(dev, IS_ERR(bridge_obj_state)))
			return PTR_ERR(bridge_obj_state);

		drm_atomic_sro_set_private_obj_state(state, bridge_obj,
						     bridge_obj_state);
		return 0;
	}

	drm_dbg_kms(dev, "Initializing Bridge %s state", bridge->name);

	bridge_obj_state = bridge_obj_funcs->atomic_create_state(bridge_obj);
	if (drm_WARN_ON(dev, IS_ERR(bridge_obj_state)))
		return PTR_ERR(bridge_obj_state);

	ret = bridge_obj_funcs->atomic_sro_readout_state(bridge_obj, state,
						       bridge_obj_state);
	if (ret) {
		drm_dbg_kms(dev, "Bridge %s readout failed: %pe\n",
			    bridge->name, ERR_PTR(ret));
		bridge_obj_funcs->atomic_destroy_state(bridge_obj,
						       bridge_obj_state);
		return ret;
	}

	drm_atomic_sro_set_private_obj_state(state, bridge_obj,
					     bridge_obj_state);

	return 0;
}

static int
drm_atomic_helper_sro_readout_bridge_chain_state(struct drm_device *dev,
						 struct drm_atomic_sro_state *state,
						 struct drm_encoder *encoder)
{
	int ret;

	drm_for_each_bridge_in_chain(encoder, bridge) {
		ret = drm_atomic_helper_sro_readout_bridge_state(dev, state, bridge);
		if (ret)
			return ret;
	}

	return 0;
}

static int
drm_atomic_helper_sro_readout_commit_bridges_state(struct drm_device *dev,
						   struct drm_atomic_sro_state *state,
						   struct drm_atomic_commit *commit)
{
	struct drm_connector_state *old_conn_state, *new_conn_state;
	struct drm_connector *connector;
	unsigned int i;

	if (!commit)
		return -EINVAL;

	/*
	 * Bridges can only be part of a commit through the connector
	 * they are routed to, either the one they were routed to before
	 * the commit or the one they are routed to after. Walking the
	 * chains of the encoders of the committed connectors thus
	 * covers all the bridges the commit can contain.
	 */
	for_each_oldnew_connector_in_state(commit, connector, old_conn_state, new_conn_state, i) {
		struct drm_encoder *old_encoder = old_conn_state->best_encoder;
		struct drm_encoder *new_encoder = new_conn_state->best_encoder;
		int ret;

		if (old_encoder) {
			ret = drm_atomic_helper_sro_readout_bridge_chain_state(dev,
									       state,
									       old_encoder);
			if (ret)
				return ret;
		}

		if (new_encoder && new_encoder != old_encoder) {
			ret = drm_atomic_helper_sro_readout_bridge_chain_state(dev,
									       state,
									       new_encoder);
			if (ret)
				return ret;
		}
	}

	return 0;
}

/**
 * drm_atomic_helper_sro_readout_bridges_state - read out all bridge states from hardware
 * @dev: DRM device
 * @state: SRO state container to fill
 * @commit: optional atomic commit limiting the objects to read out
 *
 * Iterates over the bridge chains of the encoders of the connectors
 * that have a state in @commit when it isn't NULL, or over all the
 * encoders of @dev otherwise. For each bridge, allocates a state via
 * atomic_create_state, and calls the bridge's atomic_sro_readout_state
 * hook to fill it from hardware.
 *
 * Bridges are handled separately from other private objects because
 * bridge registration does not guarantee ordering. Traversing the
 * encoder bridge chains ensures each bridge can query the state of
 * preceding bridges in its chain.
 *
 * RETURNS:
 *
 * 0 on success, a negative error code otherwise.
 */
int
drm_atomic_helper_sro_readout_bridges_state(struct drm_device *dev,
					    struct drm_atomic_sro_state *state,
					    struct drm_atomic_commit *commit)
{
	struct drm_encoder *encoder;
	int ret;

	might_alloc(GFP_KERNEL);

	/*
	 * It works a bit differently for bridges. Indeed they rely on a
	 * drm_private_obj and drm_private_state, but bridge
	 * registration doesn't guarantee ordering.
	 *
	 * In order for each bridge callback to be able to query the
	 * previous bridge state, we thus need to read out the bridge
	 * state by looking at each encoder and then traversing its
	 * bridge list.
	 *
	 * And we'll then readout all the non-bridge drm_private_obj
	 * later.
	 */

	if (commit)
		return drm_atomic_helper_sro_readout_commit_bridges_state(dev, state, commit);

	drm_for_each_encoder(encoder, dev) {
		ret = drm_atomic_helper_sro_readout_bridge_chain_state(dev, state, encoder);
		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_readout_bridges_state);

static int
drm_atomic_helper_sro_readout_private_obj_state(struct drm_device *dev,
						struct drm_atomic_sro_state *state,
						struct drm_private_obj *privobj)
{
	const struct drm_private_state_funcs *priv_funcs = privobj->funcs;
	struct drm_private_state *priv_state;
	int ret;

	/*
	 * The bridges are read out by
	 * drm_atomic_helper_sro_readout_bridges_state() instead, in
	 * bridge chain order.
	 */
	if (drm_private_obj_is_bridge(privobj))
		return 0;

	if (!priv_funcs->atomic_sro_readout_state) {
		/*
		 * Missing readout implementations are only allowed
		 * when drm.atomic_readout skips them, but the object
		 * still needs a valid state: fall back to a pristine
		 * state, like drm_mode_config_create_state() would.
		 */
		drm_warn(dev, "No private object %s readout implementation.",
			 privobj->name);

		priv_state = priv_funcs->atomic_create_state(privobj);
		if (drm_WARN_ON(dev, IS_ERR(priv_state)))
			return PTR_ERR(priv_state);

		drm_atomic_sro_set_private_obj_state(state, privobj, priv_state);
		return 0;
	}

	drm_dbg_kms(dev, "Initializing Private Object %s state", privobj->name);

	priv_state = priv_funcs->atomic_create_state(privobj);
	if (drm_WARN_ON(dev, IS_ERR(priv_state)))
		return PTR_ERR(priv_state);

	ret = priv_funcs->atomic_sro_readout_state(privobj, state,
						   priv_state);
	if (ret) {
		drm_dbg_kms(dev, "Private object %s readout failed: %pe\n",
			    privobj->name, ERR_PTR(ret));
		priv_funcs->atomic_destroy_state(privobj, priv_state);
		return ret;
	}

	drm_atomic_sro_set_private_obj_state(state, privobj, priv_state);

	return 0;
}

static int
drm_atomic_helper_sro_readout_commit_private_objs_state(struct drm_device *dev,
							struct drm_atomic_sro_state *state,
							struct drm_atomic_commit *commit)
{
	struct drm_private_state *new_obj_state;
	struct drm_private_obj *obj;
	unsigned int i;
	int ret;

	if (!commit)
		return -EINVAL;

	for_each_new_private_obj_in_state(commit, obj, new_obj_state, i) {
		ret = drm_atomic_helper_sro_readout_private_obj_state(dev, state, obj);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * drm_atomic_helper_sro_readout_private_objs_state - read out non-bridge private object states
 * @dev: DRM device
 * @state: SRO state container to fill
 * @commit: optional atomic commit limiting the objects to read out
 *
 * Iterates over the private objects that have a state in @commit when
 * it isn't NULL, or over all the private objects of @dev otherwise. For
 * each, allocates a state via atomic_create_state, and calls the
 * object's atomic_sro_readout_state hook to fill it from hardware.
 *
 * RETURNS:
 *
 * 0 on success, a negative error code otherwise.
 */
int
drm_atomic_helper_sro_readout_private_objs_state(struct drm_device *dev,
						 struct drm_atomic_sro_state *state,
						 struct drm_atomic_commit *commit)
{
	struct drm_private_obj *obj;
	int ret;

	might_alloc(GFP_KERNEL);

	if (commit)
		return drm_atomic_helper_sro_readout_commit_private_objs_state(dev, state, commit);

	drm_for_each_privobj(obj, dev) {
		ret = drm_atomic_helper_sro_readout_private_obj_state(dev, state, obj);
		if (ret)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_readout_private_objs_state);

/**
 * drm_atomic_helper_sro_build_state - build an SRO state from hardware
 * @dev: DRM device to build the state for
 * @commit: optional atomic commit limiting the objects to read out
 *
 * Allocates a &struct drm_atomic_sro_state and calls the readout hooks
 * for CRTCs, planes, connectors, bridges, and private objects in
 * sequence to fill it from the current hardware state.
 *
 * When @commit is NULL, the state of every object in the device is
 * read out, and the caller must hold all the modeset locks. When it
 * isn't NULL, only the objects that have a state in @commit are read
 * out, and the caller must hold the locks of the objects in @commit.
 *
 * This is the default implementation for
 * &drm_mode_config_helper_funcs.atomic_sro_build_state.
 *
 * RETURNS:
 *
 * A &struct drm_atomic_sro_state on success, an error pointer otherwise.
 */
struct drm_atomic_sro_state *
drm_atomic_helper_sro_build_state(struct drm_device *dev,
				  struct drm_atomic_commit *commit)
{
	struct drm_atomic_sro_state *state;
	struct drm_printer p = drm_dbg_printer(dev, DRM_UT_ATOMIC, NULL);
	int ret;

	might_alloc(GFP_KERNEL);

	drm_dbg_kms(dev, "Starting to build atomic state from hardware state.\n");

	state = drm_atomic_sro_state_alloc(dev);
	if (drm_WARN_ON(dev, IS_ERR(state)))
		return state;

	ret = drm_atomic_helper_sro_readout_crtcs_state(dev, state, commit);
	if (ret)
		goto err_state_free;

	ret = drm_atomic_helper_sro_readout_planes_state(dev, state, commit);
	if (ret)
		goto err_state_free;

	ret = drm_atomic_helper_sro_readout_connectors_state(dev, state,
							     commit);
	if (ret)
		goto err_state_free;

	ret = drm_atomic_helper_sro_readout_bridges_state(dev, state, commit);
	if (ret)
		goto err_state_free;

	ret = drm_atomic_helper_sro_readout_private_objs_state(dev, state,
							       commit);
	if (ret)
		goto err_state_free;

	drm_atomic_sro_state_print(state, &p);

	return state;

err_state_free:
	drm_atomic_sro_state_free(state);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL(drm_atomic_helper_sro_build_state);

/**
 * drm_atomic_helper_sro_readout_state - default &drm_mode_config_funcs.atomic_sro_readout_state implementation
 * @dev: DRM device to read out state for
 *
 * Checks if the device supports hardware state readout, builds the SRO
 * state via &drm_mode_config_helper_funcs.atomic_sro_build_state,
 * installs it as the current state of all DRM objects, and frees the
 * SRO container.
 *
 * The caller must hold all the modeset locks of @dev, as
 * drm_mode_config_create_initial_state(), the usual caller, does.
 *
 * RETURNS:
 *
 * 0 on success, -ENOTSUPP if the device does not support readout, a
 * negative error code otherwise.
 */
int drm_atomic_helper_sro_readout_state(struct drm_device *dev)
{
	const struct drm_mode_config_helper_funcs *funcs =
		dev->mode_config.helper_private;
	struct drm_atomic_sro_state *state;
	struct drm_colorop *colorop;

	if (!drm_atomic_sro_device_can_readout(dev)) {
		drm_info(dev, "Device doesn't support hardware state readout.");
		return -ENOTSUPP;
	}

	state = funcs->atomic_sro_build_state(dev, NULL);
	if (IS_ERR(state)) {
		drm_warn(dev, "Couldn't read out the hardware state: %pe\n",
			 state);
		return PTR_ERR(state);
	}

	/* TODO: Add colorop state readout support */
	drm_for_each_colorop(colorop, dev) {
		struct drm_colorop_state *colorop_state;

		/*
		 * The colorop states are already initialized when the
		 * colorops are created. Only create a pristine state for
		 * the ones that don't have one, like
		 * drm_mode_config_create_state() does.
		 */
		if (colorop->state)
			continue;

		colorop_state = drm_atomic_helper_colorop_create_state(colorop);
		if (IS_ERR(colorop_state)) {
			drm_atomic_sro_state_free(state);
			return PTR_ERR(colorop_state);
		}

		colorop->state = colorop_state;
	}

	if (funcs->atomic_sro_install_state)
		funcs->atomic_sro_install_state(state);

	drm_atomic_sro_state_free(state);

	return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_sro_readout_state);

/**
 * drm_atomic_helper_sro_install_state - default &drm_mode_config_helper_funcs.atomic_sro_install_state implementation
 * @state: SRO state to install
 *
 * Takes a &struct drm_atomic_sro_state built by
 * &drm_mode_config_helper_funcs.atomic_sro_build_state and installs its
 * contents as the current state of each DRM object (setting
 * &drm_crtc.state, &drm_plane.state, &drm_connector.state and
 * &drm_private_obj.state). Objects without a state in @state are left
 * untouched.
 *
 * For each object, the optional atomic_sro_install_state hook is
 * called before the state pointer is updated and the previous state is
 * destroyed, allowing drivers to perform any needed action. The vblank
 * state of every CRTC is reset with drm_crtc_vblank_reset() before its
 * hook is called.
 */
void drm_atomic_helper_sro_install_state(struct drm_atomic_sro_state *state)
{
	unsigned int i;

	for (i = 0; i <= state->max_connector_index; i++) {
		const struct drm_connector_funcs *conn_funcs;
		struct drm_connector_state *conn_state;
		struct drm_connector *conn;

		conn = state->connectors[i].ptr;
		if (!conn)
			continue;

		conn_funcs = conn->funcs;
		if (!conn_funcs)
			continue;

		conn_state = state->connectors[i].state;
		if (!conn_state)
			continue;

		if (conn_funcs->atomic_sro_install_state)
			conn_funcs->atomic_sro_install_state(conn, conn_state);

		if (conn->state)
			conn_funcs->atomic_destroy_state(conn, conn->state);

		conn->state = conn_state;
		state->connectors[i].state = NULL;
		state->connectors[i].ptr = NULL;
		drm_connector_put(conn);
	}

	for (i = 0; i < state->dev->mode_config.num_crtc; i++) {
		const struct drm_crtc_funcs *crtc_funcs;
		struct drm_crtc_state *crtc_state;
		struct drm_crtc *crtc;

		crtc = state->crtcs[i].ptr;
		if (!crtc)
			continue;

		crtc_funcs = crtc->funcs;
		if (!crtc_funcs)
			continue;

		crtc_state = state->crtcs[i].state;
		if (!crtc_state)
			continue;

		/*
		 * Like drm_mode_config_create_state() does, reset the
		 * vblank state so that vblank requests are rejected
		 * until drm_crtc_vblank_on() is called. The drivers are
		 * expected to call drm_crtc_vblank_on() from their
		 * atomic_sro_install_state hook for the CRTCs they take
		 * over, so the reset must come first.
		 */
		if (drm_dev_has_vblank(crtc->dev))
			drm_crtc_vblank_reset(crtc);

		if (crtc_funcs->atomic_sro_install_state)
			crtc_funcs->atomic_sro_install_state(crtc, crtc_state);

		if (crtc->state)
			crtc_funcs->atomic_destroy_state(crtc, crtc->state);

		crtc->state = crtc_state;
		state->crtcs[i].state = NULL;
		state->crtcs[i].ptr = NULL;
	}

	for (i = 0; i < state->dev->mode_config.num_total_plane; i++) {
		const struct drm_plane_funcs *plane_funcs;
		struct drm_plane_state *plane_state;
		struct drm_plane *plane;

		plane = state->planes[i].ptr;
		if (!plane)
			continue;

		plane_funcs = plane->funcs;
		if (!plane_funcs)
			continue;

		plane_state = state->planes[i].state;
		if (!plane_state)
			continue;

		if (plane_funcs->atomic_sro_install_state)
			plane_funcs->atomic_sro_install_state(plane, plane_state);

		if (plane->state)
			plane_funcs->atomic_destroy_state(plane, plane->state);

		plane->state = plane_state;
		state->planes[i].state = NULL;
		state->planes[i].ptr = NULL;
	}

	for (i = 0; i < state->num_private_objs; i++) {
		const struct drm_private_state_funcs *obj_funcs;
		struct drm_private_state *obj_state;
		struct drm_private_obj *obj;

		obj = state->private_objs[i].ptr;
		if (!obj)
			continue;

		obj_funcs = obj->funcs;
		if (!obj_funcs)
			continue;

		obj_state = state->private_objs[i].state;
		if (!obj_state)
			continue;

		if (obj_funcs->atomic_sro_install_state)
			obj_funcs->atomic_sro_install_state(obj, obj_state);

		if (obj->state)
			obj_funcs->atomic_destroy_state(obj, obj->state);

		obj->state = obj_state;
		state->private_objs[i].state = NULL;
		state->private_objs[i].ptr = NULL;
	}
}
EXPORT_SYMBOL(drm_atomic_helper_sro_install_state);

static bool drm_atomic_helper_fb_compare(struct drm_printer *p,
					 struct drm_framebuffer *expected,
					 struct drm_framebuffer *actual)
{
	unsigned int i;
	bool ret = true;

	STATE_CHECK_FORMAT_INFO(ret, p, "framebuffer", expected, actual, format);

	/*
	 * A framebuffer reconstructed from the hardware only covers the
	 * part of the buffer that is scanned out, and its per-plane
	 * offsets are baked into the DMA base address: the buffer
	 * geometry and the offsets can't be read back and aren't
	 * compared. The scanned out geometry is still checked through
	 * the source and destination rectangles of the plane state.
	 */
	for (i = 0; i < expected->format->num_planes; i++)
		STATE_CHECK_U32(ret, p, "framebuffer", expected, actual, pitches[i]);

	STATE_CHECK_U64(ret, p, "framebuffer", expected, actual, modifier);
	STATE_CHECK_S32_X(ret, p, "framebuffer", expected, actual, flags);

	return ret;
}

/**
 * drm_atomic_helper_plane_compare_state - default &drm_plane_funcs.atomic_sro_compare_state hook
 * @plane: the plane being compared
 * @p: printer for reporting mismatches
 * @expected: the committed &struct drm_plane_state
 * @actual: the &struct drm_plane_state read out from hardware
 *
 * Compares the base &struct drm_plane_state fields of @actual to
 * @expected and reports any mismatches through @p. Drivers subclassing
 * the plane state should call this first, then compare their own fields.
 *
 * RETURNS:
 *
 * True if the states are identical, false otherwise.
 */
bool drm_atomic_helper_plane_compare_state(struct drm_plane *plane,
					   struct drm_printer *p,
					   struct drm_plane_state *expected,
					   struct drm_plane_state *actual)
{
	bool ret = true;

	STATE_CHECK_PTR(ret, p, plane->name, expected, actual, plane);
	STATE_CHECK_PTR(ret, p, plane->name, expected, actual, crtc);

	/* Both disabled, geometry is meaningless. */
	if (!expected->fb && !actual->fb)
		return ret;

	/* One enabled and the other disabled, that's a mismatch. */
	if (!expected->fb || !actual->fb) {
		drm_atomic_helper_print_state_mismatch(p,
						       plane->name,
						       "fb",
						       "expected framebuffer is %s, got %s",
						       expected->fb ? "non-NULL" : "NULL",
						       actual->fb ? "non-NULL" : "NULL");
		return false;
	}

	/* Both enabled, compare framebuffer and geometry. */
	if (!drm_atomic_helper_fb_compare(p, expected->fb, actual->fb))
		ret = false;

	STATE_CHECK_S32(ret, p, plane->name, expected, actual, crtc_x);
	STATE_CHECK_S32(ret, p, plane->name, expected, actual, crtc_y);
	STATE_CHECK_U32(ret, p, plane->name, expected, actual, crtc_w);
	STATE_CHECK_U32(ret, p, plane->name, expected, actual, crtc_h);

	/*
	 * NOTE: We can't check src_x and src_y: the source offsets are
	 * baked into the DMA base address and cannot be read back.
	 */
	STATE_CHECK_U32_16_16(ret, p, plane->name, expected, actual, src_w);
	STATE_CHECK_U32_16_16(ret, p, plane->name, expected, actual, src_h);
	STATE_CHECK_S32(ret, p, plane->name, expected, actual, hotspot_x);
	STATE_CHECK_S32(ret, p, plane->name, expected, actual, hotspot_y);
	STATE_CHECK_U16(ret, p, plane->name, expected, actual, alpha);
	STATE_CHECK_U16(ret, p, plane->name, expected, actual, pixel_blend_mode);
	STATE_CHECK_U32(ret, p, plane->name, expected, actual, rotation);

	/*
	 * When the zpos are normalized, the zpos property is a
	 * userspace request turned into normalized_zpos during
	 * atomic_check, and the hardware only stores the normalized
	 * result. Otherwise, the driver programs the zpos property
	 * directly and normalized_zpos isn't updated.
	 */
	if (plane->dev->mode_config.normalize_zpos)
		STATE_CHECK_U32(ret, p, plane->name, expected, actual, normalized_zpos);
	else
		STATE_CHECK_U32(ret, p, plane->name, expected, actual, zpos);

	STATE_CHECK_U32(ret, p, plane->name, expected, actual, color_encoding);
	STATE_CHECK_U32(ret, p, plane->name, expected, actual, color_range);

	/*
	 * NOTE: We can't check fb_damage_clips and ignore_damage_clips
	 * because they are transient, per-commit software fields that
	 * are reset when the state is duplicated and never stored in
	 * the hardware.
	 */

	STATE_CHECK_PTR(ret, p, plane->name, expected, actual, color_pipeline);

	/*
	 * The src rectangle is the clipped src_x, src_y, src_w and src_h
	 * in 16.16 fixed point. Its origin can't be read back for the
	 * same reason as src_x and src_y, so only its size is compared.
	 */
	if (drm_rect_width(&expected->src) != drm_rect_width(&actual->src) ||
	    drm_rect_height(&expected->src) != drm_rect_height(&actual->src)) {
		drm_atomic_helper_print_state_mismatch(p, plane->name, "src",
						       "expected " DRM_RECT_FP_FMT
						       ", got " DRM_RECT_FP_FMT,
						       DRM_RECT_FP_ARG(&expected->src),
						       DRM_RECT_FP_ARG(&actual->src));
		ret = false;
	}

	STATE_CHECK_S32(ret, p, plane->name, expected, actual, dst.x1);
	STATE_CHECK_S32(ret, p, plane->name, expected, actual, dst.x2);
	STATE_CHECK_S32(ret, p, plane->name, expected, actual, dst.y1);
	STATE_CHECK_S32(ret, p, plane->name, expected, actual, dst.y2);
	STATE_CHECK_BOOL(ret, p, plane->name, expected, actual, visible);
	STATE_CHECK_U32(ret, p, plane->name, expected, actual, scaling_filter);

	return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_plane_compare_state);

/**
 * drm_atomic_helper_crtc_compare_state - default &drm_crtc_funcs.atomic_sro_compare_state hook
 * @crtc: the CRTC being compared
 * @p: printer for reporting mismatches
 * @expected: the committed &struct drm_crtc_state
 * @actual: the &struct drm_crtc_state read out from hardware
 *
 * Compares the base &struct drm_crtc_state fields of @actual to
 * @expected and reports any mismatches through @p. Drivers subclassing
 * the CRTC state should call this first, then compare their own fields.
 *
 * RETURNS:
 *
 * True if the states are identical, false otherwise.
 */
bool drm_atomic_helper_crtc_compare_state(struct drm_crtc *crtc,
					  struct drm_printer *p,
					  struct drm_crtc_state *expected,
					  struct drm_crtc_state *actual)
{
	bool ret = true;

	STATE_CHECK_PTR(ret, p, crtc->name, expected, actual, crtc);
	STATE_CHECK_BOOL(ret, p, crtc->name, expected, actual, active);

	/* Both inactive, mode and properties are meaningless. */
	if (!expected->active && !actual->active)
		return ret;

	/* One active and the other inactive, that's a mismatch. */
	if (!expected->active || !actual->active)
		return false;

	/*
	 * Both active, compare everything. enable is only checked at
	 * this point: a DPMS off commit keeps enable set while the
	 * hardware, and thus the readout, reports an inactive CRTC.
	 */
	STATE_CHECK_BOOL(ret, p, crtc->name, expected, actual, enable);

	/* Both active, compare everything. */
	STATE_CHECK_BOOL(ret, p, crtc->name, expected, actual, no_vblank);
	STATE_CHECK_U32(ret, p, crtc->name, expected, actual, plane_mask);
	STATE_CHECK_U32(ret, p, crtc->name, expected, actual, connector_mask);
	STATE_CHECK_U32(ret, p, crtc->name, expected, actual, encoder_mask);

	STATE_CHECK_DISPLAY_MODE(ret, p, crtc->name, expected, actual, mode);
	STATE_CHECK_DISPLAY_MODE(ret, p, crtc->name, expected, actual, adjusted_mode);

	/*
	 * NOTE: We can't check mode_blob: its payload also carries the
	 * mode type and name, and neither can be reconstructed from the
	 * hardware. The modes themselves are covered by the checks
	 * above.
	 */
	STATE_CHECK_PROPERTY_BLOB(ret, p, crtc->name, expected, actual, degamma_lut);
	STATE_CHECK_PROPERTY_BLOB(ret, p, crtc->name, expected, actual, ctm);
	STATE_CHECK_PROPERTY_BLOB(ret, p, crtc->name, expected, actual, gamma_lut);
	STATE_CHECK_BOOL(ret, p, crtc->name, expected, actual, vrr_enabled);
	STATE_CHECK_BOOL(ret, p, crtc->name, expected, actual, self_refresh_active);
	STATE_CHECK_U32(ret, p, crtc->name, expected, actual, scaling_filter);
	STATE_CHECK_U64(ret, p, crtc->name, expected, actual, background_color);

	return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_crtc_compare_state);

/**
 * drm_atomic_helper_connector_compare_state - default &drm_connector_funcs.atomic_sro_compare_state hook
 * @conn: the connector being compared
 * @p: printer for reporting mismatches
 * @expected: the committed &struct drm_connector_state
 * @actual: the &struct drm_connector_state read out from hardware
 *
 * Compares the base &struct drm_connector_state fields of @actual to
 * @expected and reports any mismatches through @p. Drivers subclassing
 * the connector state should call this first, then compare their own
 * fields.
 *
 * RETURNS:
 *
 * True if the states are identical, false otherwise.
 */
bool drm_atomic_helper_connector_compare_state(struct drm_connector *conn,
					       struct drm_printer *p,
					       struct drm_connector_state *expected,
					       struct drm_connector_state *actual)
{
	bool ret = true;

	STATE_CHECK_PTR(ret, p, conn->name, expected, actual, connector);

	/*
	 * Both unbound, the routing and the negotiated properties are
	 * meaningless: a disabled connector keeps the values it was
	 * last enabled with, while a state read out from a disabled
	 * pipeline is pristine.
	 */
	if (!expected->crtc && !actual->crtc)
		return ret;

	STATE_CHECK_PTR(ret, p, conn->name, expected, actual, crtc);

	/*
	 * One bound and the other unbound, that's a mismatch, and the
	 * negotiated properties of the unbound one are meaningless.
	 */
	if (!expected->crtc || !actual->crtc)
		return false;

	STATE_CHECK_PTR(ret, p, conn->name, expected, actual, best_encoder);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, link_status);

	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.select_subconnector);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.subconnector);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.margins.left);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.margins.right);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.margins.top);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.margins.bottom);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.legacy_mode);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.mode);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.brightness);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.contrast);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.flicker_reduction);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.overscan);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.saturation);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, tv.hue);

	STATE_CHECK_BOOL(ret, p, conn->name, expected, actual, self_refresh_aware);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, picture_aspect_ratio);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, content_type);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, hdcp_content_type);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, scaling_mode);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, content_protection);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, colorspace);

	/*
	 * NOTE: We can't check max_bpc, max_requested_bpc,
	 * color_format or hdmi.broadcast_rgb because they are
	 * userspace requests negotiated during atomic_check into
	 * output_bpc, output_format and hdmi.is_limited_range. The
	 * hardware only stores the negotiated result.
	 */

	STATE_CHECK_U32(ret, p, conn->name, expected, actual, privacy_screen_sw_state);

	/*
	 * NOTE: We can't check hdr_output_metadata: it's a userspace
	 * request, and the hardware only stores the resulting HDR
	 * infoframe, compared below.
	 */

	/*
	 * NOTE: The infoframe payloads are only compared when the
	 * infoframe is enabled in both states: the disabled ones keep
	 * stale data from earlier commits around in the expected
	 * state, while the readout state is pristine.
	 */
	STATE_CHECK_BOOL(ret, p, conn->name, expected, actual, hdmi.infoframes.avi.set);
	if (expected->hdmi.infoframes.avi.set && actual->hdmi.infoframes.avi.set)
		STATE_CHECK_INFOFRAME(ret, p, conn->name, expected, actual, hdmi.infoframes.avi.data);
	STATE_CHECK_BOOL(ret, p, conn->name, expected, actual, hdmi.infoframes.hdr_drm.set);
	if (expected->hdmi.infoframes.hdr_drm.set && actual->hdmi.infoframes.hdr_drm.set)
		STATE_CHECK_INFOFRAME(ret, p, conn->name, expected, actual, hdmi.infoframes.hdr_drm.data);
	STATE_CHECK_BOOL(ret, p, conn->name, expected, actual, hdmi.infoframes.spd.set);
	if (expected->hdmi.infoframes.spd.set && actual->hdmi.infoframes.spd.set)
		STATE_CHECK_INFOFRAME(ret, p, conn->name, expected, actual, hdmi.infoframes.spd.data);
	STATE_CHECK_BOOL(ret, p, conn->name, expected, actual, hdmi.infoframes.hdmi.set);
	if (expected->hdmi.infoframes.hdmi.set && actual->hdmi.infoframes.hdmi.set)
		STATE_CHECK_INFOFRAME(ret, p, conn->name, expected, actual, hdmi.infoframes.hdmi.data);

	STATE_CHECK_BOOL(ret, p, conn->name, expected, actual, hdmi.is_limited_range);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, hdmi.output_bpc);
	STATE_CHECK_U32(ret, p, conn->name, expected, actual, hdmi.output_format);
	STATE_CHECK_U64(ret, p, conn->name, expected, actual, hdmi.tmds_char_rate);

	/*
	 * hdmi.scrambler_needed is derived from hdmi.tmds_char_rate, so
	 * comparing tmds_char_rate already covers it.
	 */

	return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_connector_compare_state);

/**
 * drm_atomic_helper_bridge_compare_state - default &drm_bridge_funcs.atomic_sro_compare_state hook
 * @bridge: the bridge being compared
 * @p: printer for reporting mismatches
 * @expected: the committed &struct drm_bridge_state
 * @actual: the &struct drm_bridge_state read out from hardware
 *
 * Compares the base &struct drm_bridge_state fields of @actual to
 * @expected and reports any mismatches through @p. Drivers subclassing
 * the bridge state should call this first, then compare their own
 * fields.
 *
 * The compared fields are the format and the flags of both the input
 * and the output &struct drm_bus_cfg. @expected holds what
 * drm_atomic_bridge_chain_check() computed, so the
 * &drm_bridge_funcs.atomic_sro_readout_state implementation that
 * filled @actual is expected to reproduce those values, which depend
 * on the order in which each of them is determined.
 *
 * During a regular atomic check, the bus formats are negotiated from
 * the last bridge to the first one, and the bus flags are propagated
 * in the same direction: the output flags of a bridge are those of the
 * input of the next element in the chain. During the readout, the
 * bridges are however visited from the first to the last one, so the
 * state of the previous bridge is available but the state of the next
 * one is not. A readout implementation is thus expected to:
 *
 * - Report the input and output formats the hardware is configured
 *   with, or the ones the format negotiation would have selected if
 *   the hardware doesn't store them. A bridge that doesn't implement
 *   &drm_bridge_funcs.atomic_get_input_bus_fmts reports
 *   MEDIA_BUS_FMT_FIXED as its input format.
 *
 * - Report the input flags the hardware is configured with. If it
 *   doesn't store them, they can be taken from the output flags of the
 *   previous bridge if it was read out, from the CRTC state for the
 *   first bridge, or from the same source as
 *   &drm_bridge_timings.input_bus_flags if the bridge sets them
 *   statically in &drm_bridge_funcs.atomic_check.
 *
 * - Report the output flags the hardware produces. They can't be
 *   copied from the next bridge, which hasn't been read out yet. They
 *   should be read from the hardware when it stores them. The last
 *   bridge of a chain can use &drm_display_info.bus_flags, and a
 *   bridge forwarding its signals unmodified can use its own input
 *   flags, which is what the default flag propagation of the atomic
 *   check does.
 *
 * - Apply the same adjustments its &drm_bridge_funcs.atomic_check
 *   implementation does to the flags, since @expected includes them.
 *
 * Since the output flags are compared too, an output flag a bridge
 * can't actually read, or guesses incorrectly, shows up as a mismatch.
 * Likewise, hardware that can only store a flag as one of two values
 * can't report that a flag was left unset in @expected. Drivers
 * hitting that limitation can provide their own
 * &drm_bridge_funcs.atomic_sro_compare_state implementation that
 * ignores the flags the hardware can't report.
 *
 * RETURNS:
 *
 * True if the states are identical, false otherwise.
 */
bool drm_atomic_helper_bridge_compare_state(struct drm_bridge *bridge,
					    struct drm_printer *p,
					    struct drm_bridge_state *expected,
					    struct drm_bridge_state *actual)
{
	bool ret = true;

	STATE_CHECK_PTR(ret, p, bridge->name, expected, actual, bridge);
	STATE_CHECK_U32_X(ret, p, bridge->name, expected, actual, input_bus_cfg.format);
	STATE_CHECK_U32_X(ret, p, bridge->name, expected, actual, input_bus_cfg.flags);
	STATE_CHECK_U32_X(ret, p, bridge->name, expected, actual, output_bus_cfg.format);
	STATE_CHECK_U32_X(ret, p, bridge->name, expected, actual, output_bus_cfg.flags);

	return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_bridge_compare_state);

/**
 * drm_atomic_helper_print_state_mismatch - report a state comparison mismatch
 * @p: printer to report through
 * @name: human-readable name of the object (e.g. plane or CRTC name)
 * @field: name of the mismatching field
 * @format: printf-style format string describing the mismatch
 *
 * Helper used by atomic_sro_compare_state implementations and the
 * STATE_CHECK_* macros to report a field-level mismatch between the
 * committed state and the state read back from hardware.
 */
void __printf(4, 5)
drm_atomic_helper_print_state_mismatch(struct drm_printer *p,
				       const char *name,
				       const char *field,
				       const char *format, ...)
{
	struct va_format vaf;
	va_list args;

	va_start(args, format);
	vaf.fmt = format;
	vaf.va = &args;

	drm_printf(p, "%s configuration mismatch in %s %pV\n", name, field, &vaf);

	va_end(args);
}
EXPORT_SYMBOL(drm_atomic_helper_print_state_mismatch);
