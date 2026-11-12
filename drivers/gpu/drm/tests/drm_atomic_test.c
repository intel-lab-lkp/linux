// SPDX-License-Identifier: GPL-2.0
/*
 * Kunit test for drm_atomic functions
 */

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_auth.h>
#include <drm/drm_colorop.h>
#include <drm/drm_encoder.h>
#include <drm/drm_file.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_property.h>

#include <kunit/test.h>

struct drm_atomic_test_priv {
	struct drm_device drm;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
};

static const struct drm_connector_helper_funcs drm_atomic_init_connector_helper_funcs = {
};

static const struct drm_colorop_funcs drm_atomic_test_colorop_funcs = {
	.destroy = drm_colorop_destroy,
};

static const struct drm_connector_funcs drm_atomic_init_connector_funcs = {
	.atomic_create_state	= drm_atomic_helper_connector_create_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
};

static struct drm_atomic_test_priv *create_device(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_connector *connector;
	struct drm_encoder *enc;
	struct drm_device *drm;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct device *dev;
	int ret;

	dev = drm_kunit_helper_alloc_device(test);
	if (IS_ERR(dev))
		return ERR_CAST(dev);

	priv = drm_kunit_helper_alloc_drm_device(test, dev,
						 struct drm_atomic_test_priv, drm,
						 DRIVER_MODESET | DRIVER_ATOMIC);
	if (IS_ERR(priv))
		return ERR_CAST(priv);

	drm = &priv->drm;
	plane = drm_kunit_helper_create_primary_plane(test, drm,
						      NULL,
						      NULL,
						      NULL, 0,
						      NULL);
	if (IS_ERR(plane))
		return ERR_CAST(plane);
	priv->plane = plane;

	crtc = drm_kunit_helper_create_crtc(test, drm,
					    plane, NULL,
					    NULL,
					    NULL);
	if (IS_ERR(crtc))
		return ERR_CAST(crtc);
	priv->crtc = crtc;

	enc = &priv->encoder;
	ret = drmm_encoder_init(drm, enc, NULL, DRM_MODE_ENCODER_TMDS, NULL);
	if (ret)
		return ERR_PTR(ret);

	enc->possible_crtcs = drm_crtc_mask(crtc);

	connector = &priv->connector;
	ret = drmm_connector_init(drm, connector,
				  &drm_atomic_init_connector_funcs,
				  DRM_MODE_CONNECTOR_VIRTUAL,
				  NULL);
	if (ret)
		return ERR_PTR(ret);

	drm_connector_helper_add(connector, &drm_atomic_init_connector_helper_funcs);

	drm_connector_attach_encoder(connector, enc);

	drm_mode_config_reset(drm);

	return priv;
}

static void drm_test_drm_atomic_get_connector_for_encoder(struct kunit *test)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_test_priv *priv;
	struct drm_display_mode *mode;
	struct drm_connector *curr_connector;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	mode = drm_kunit_display_mode_from_cea_vic(test, &priv->drm, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mode);

	drm_modeset_acquire_init(&ctx, 0);

retry_enable:
	ret = drm_kunit_helper_enable_crtc_connector(test, &priv->drm,
						     priv->crtc, &priv->connector,
						     mode, &ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry_enable;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);

	drm_modeset_acquire_init(&ctx, 0);

retry_conn:
	curr_connector = drm_atomic_get_connector_for_encoder(&priv->encoder,
							      &ctx);
	if (PTR_ERR(curr_connector) == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry_conn;
	}
	KUNIT_EXPECT_PTR_EQ(test, curr_connector, &priv->connector);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

static struct kunit_case drm_atomic_get_connector_for_encoder_tests[] = {
	KUNIT_CASE(drm_test_drm_atomic_get_connector_for_encoder),
	{ }
};

static struct kunit_suite drm_atomic_get_connector_for_encoder_test_suite = {
	.name = "drm_test_atomic_get_connector_for_encoder",
	.test_cases = drm_atomic_get_connector_for_encoder_tests,
};

/*
 * Test that after enabling a CRTC and connector, filling with defaults
 * produces a state where all objects are disabled: CRTC is inactive,
 * plane is disabled, and connector is unbound.
 *
 * This is done without any lease, so all objects are expected to be
 * reset.
 *
 * The plane is not explicitly enabled with a framebuffer here, so
 * this validates that fill_with_defaults produces a consistent
 * disabled state rather than testing an active plane teardown.
 */
static void drm_test_check_fill_with_defaults(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_connector_state *new_conn_state;
	struct drm_crtc_state *new_crtc_state;
	struct drm_plane_state *new_plane_state;
	struct drm_atomic_commit *state;
	struct drm_display_mode *mode;
	struct drm_device *drm;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	drm = &priv->drm;

	mode = drm_kunit_display_mode_from_cea_vic(test, drm, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mode);

	drm_modeset_acquire_init(&ctx, 0);

retry_enable:
	ret = drm_kunit_helper_enable_crtc_connector(test, drm,
						     priv->crtc,
						     &priv->connector,
						     mode, &ctx);
	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_enable;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	state = drm_kunit_helper_atomic_state_alloc(test, drm, &ctx);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state);

retry_fill:
	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_fill;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_crtc_state = drm_atomic_get_new_crtc_state(state, priv->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_crtc_state);
	KUNIT_EXPECT_FALSE(test, new_crtc_state->enable);
	KUNIT_EXPECT_FALSE(test, new_crtc_state->active);

	new_plane_state = drm_atomic_get_new_plane_state(state, priv->plane);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_plane_state);
	KUNIT_EXPECT_NULL(test, new_plane_state->crtc);
	KUNIT_EXPECT_NULL(test, new_plane_state->fb);

	new_conn_state = drm_atomic_get_new_connector_state(state, &priv->connector);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_conn_state);
	KUNIT_EXPECT_NULL(test, new_conn_state->crtc);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/*
 * Test that after enabling a CRTC and connector, fill_with_defaults
 * produces a state that can be successfully committed.
 *
 * This is done without any lease, so all objects are reset.
 *
 * The plane is not explicitly enabled with a framebuffer, so this
 * validates that fill_with_defaults produces a consistent disabled
 * state rather than testing an active plane teardown.
 */
static void drm_test_check_fill_with_defaults_commit(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *state;
	struct drm_display_mode *mode;
	struct drm_device *drm;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	drm = &priv->drm;

	mode = drm_kunit_display_mode_from_cea_vic(test, drm, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mode);

	drm_modeset_acquire_init(&ctx, 0);

retry_enable:
	ret = drm_kunit_helper_enable_crtc_connector(test, drm,
						     priv->crtc,
						     &priv->connector,
						     mode, &ctx);
	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_enable;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	state = drm_kunit_helper_atomic_state_alloc(test, drm, &ctx);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state);

retry_fill:
	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_fill;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	state->allow_modeset = true;

	ret = drm_atomic_commit(state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_fill;
	}
	KUNIT_EXPECT_EQ(test, ret, 0);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/*
 * Test that filling with defaults asks for a zpos normalization on the
 * CRTCs, since drm_atomic_normalize_zpos() would otherwise skip the
 * planes that keep their zpos across the reset and leave them with the
 * un-normalized zpos a pristine state comes with.
 */
static void drm_test_check_fill_with_defaults_zpos(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *new_crtc_state;
	struct drm_atomic_commit *state;
	struct drm_device *drm;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	drm = &priv->drm;

	drm_modeset_acquire_init(&ctx, 0);

	state = drm_kunit_helper_atomic_state_alloc(test, drm, &ctx);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state);

retry_fill:
	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_fill;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_crtc_state = drm_atomic_get_new_crtc_state(state, priv->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_crtc_state);
	KUNIT_EXPECT_TRUE(test, new_crtc_state->zpos_changed);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/*
 * Test that filling with defaults reports the color pipeline being
 * cleared from a plane through color_mgmt_changed on its new state, so
 * that drivers reprogram the color management hardware.
 */
static void drm_test_check_fill_with_defaults_color_pipeline(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_plane_state *new_plane_state;
	struct drm_atomic_commit *state;
	struct drm_colorop *colorop;
	struct drm_device *drm;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	drm = &priv->drm;

	/* Freed through the funcs destroy hook by drm_mode_config_cleanup() */
	colorop = kzalloc_obj(*colorop);
	KUNIT_ASSERT_NOT_NULL(test, colorop);

	ret = drm_plane_colorop_curve_1d_init(drm, colorop, priv->plane,
					      &drm_atomic_test_colorop_funcs,
					      BIT(DRM_COLOROP_1D_CURVE_SRGB_EOTF),
					      DRM_COLOROP_FLAG_ALLOW_BYPASS);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/*
	 * Put a color pipeline on the current plane state, like userspace
	 * setting the COLOR_PIPELINE property would.
	 */
	priv->plane->state->color_pipeline = colorop;

	drm_modeset_acquire_init(&ctx, 0);

	state = drm_kunit_helper_atomic_state_alloc(test, drm, &ctx);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state);

retry_fill:
	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_fill;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_plane_state = drm_atomic_get_new_plane_state(state, priv->plane);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_plane_state);
	KUNIT_EXPECT_NULL(test, new_plane_state->color_pipeline);
	KUNIT_EXPECT_TRUE(test, new_plane_state->color_mgmt_changed);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/*
 * Test that filling with defaults reports the color management changes
 * on the new states through color_mgmt_changed, so that drivers
 * reprogram the color management hardware when a LUT is being cleared
 * by the reset.
 */
static void drm_test_check_fill_with_defaults_color_mgmt(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *new_crtc_state;
	struct drm_plane_state *new_plane_state;
	struct drm_atomic_commit *state;
	struct drm_property_blob *gamma_lut;
	struct drm_device *drm;
	u32 lut = 0;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	drm = &priv->drm;

	gamma_lut = drm_property_create_blob(drm, sizeof(lut), &lut);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, gamma_lut);

	/*
	 * Attach a gamma LUT to the current CRTC state, like userspace
	 * setting the GAMMA_LUT property would. The state takes ownership
	 * of the blob reference.
	 */
	priv->crtc->state->gamma_lut = gamma_lut;

	drm_modeset_acquire_init(&ctx, 0);

	state = drm_kunit_helper_atomic_state_alloc(test, drm, &ctx);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state);

retry_fill:
	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_fill;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_crtc_state = drm_atomic_get_new_crtc_state(state, priv->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_crtc_state);
	KUNIT_EXPECT_NULL(test, new_crtc_state->gamma_lut);
	KUNIT_EXPECT_TRUE(test, new_crtc_state->color_mgmt_changed);

	new_plane_state = drm_atomic_get_new_plane_state(state, priv->plane);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_plane_state);
	KUNIT_EXPECT_FALSE(test, new_plane_state->color_mgmt_changed);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/*
 * Test that a reset on which userspace re-applies the exact same
 * configuration doesn't need a modeset, and thus doesn't require the
 * DRM_MODE_ATOMIC_ALLOW_MODESET flag.
 */
static void drm_test_check_fill_with_defaults_no_modeset(struct kunit *test)
{
	struct drm_atomic_test_priv *priv;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *new_crtc_state;
	struct drm_connector_state *new_conn_state;
	struct drm_atomic_commit *state;
	struct drm_display_mode *mode;
	struct drm_device *drm;
	int ret;

	priv = create_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	drm = &priv->drm;

	mode = drm_kunit_display_mode_from_cea_vic(test, drm, 16);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mode);

	drm_modeset_acquire_init(&ctx, 0);

retry_enable:
	ret = drm_kunit_helper_enable_crtc_connector(test, drm,
						     priv->crtc,
						     &priv->connector,
						     mode, &ctx);
	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry_enable;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	state = drm_kunit_helper_atomic_state_alloc(test, drm, &ctx);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state);

retry:
	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Re-apply the exact same configuration on top of the reset */
	new_conn_state = drm_atomic_get_new_connector_state(state, &priv->connector);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_conn_state);

	ret = drm_atomic_set_crtc_for_connector(new_conn_state, priv->crtc);
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_crtc_state = drm_atomic_get_new_crtc_state(state, priv->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_crtc_state);

	ret = drm_atomic_set_mode_for_crtc(new_crtc_state, mode);
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_crtc_state->enable = true;
	new_crtc_state->active = true;

	/* Modesets aren't allowed and shouldn't be needed */
	state->allow_modeset = false;

	ret = drm_atomic_check_only(state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
	KUNIT_EXPECT_EQ(test, ret, 0);

	KUNIT_EXPECT_FALSE(test, new_crtc_state->active_changed);
	KUNIT_EXPECT_FALSE(test, new_crtc_state->connectors_changed);
	KUNIT_EXPECT_FALSE(test, new_crtc_state->mode_changed);
	KUNIT_EXPECT_FALSE(test, drm_atomic_crtc_needs_modeset(new_crtc_state));

	/*
	 * mode_fixup() only derives adjusted_mode when the mode or the
	 * connectors changed, so a CRTC that stays enabled across the
	 * commit must have kept the timings it was already running
	 * instead of the zeroed mode a pristine state comes with.
	 */
	KUNIT_EXPECT_TRUE(test, drm_mode_equal(&new_crtc_state->adjusted_mode,
					       &new_crtc_state->mode));

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

static struct kunit_case drm_atomic_fill_with_defaults_tests[] = {
	KUNIT_CASE(drm_test_check_fill_with_defaults),
	KUNIT_CASE(drm_test_check_fill_with_defaults_commit),
	KUNIT_CASE(drm_test_check_fill_with_defaults_color_mgmt),
	KUNIT_CASE(drm_test_check_fill_with_defaults_color_pipeline),
	KUNIT_CASE(drm_test_check_fill_with_defaults_zpos),
	KUNIT_CASE(drm_test_check_fill_with_defaults_no_modeset),
	{ }
};

static struct kunit_suite drm_atomic_fill_with_defaults_test_suite = {
	.name = "drm_atomic_commit_fill_with_defaults",
	.test_cases = drm_atomic_fill_with_defaults_tests,
};

kunit_test_suites(&drm_atomic_get_connector_for_encoder_test_suite,
		  &drm_atomic_fill_with_defaults_test_suite);

MODULE_AUTHOR("Maxime Ripard <mripard@kernel.org>");
MODULE_DESCRIPTION("Kunit test for drm_atomic functions");
MODULE_LICENSE("GPL");
