// SPDX-License-Identifier: GPL-2.0
/*
 * Kunit test for drm_atomic functions
 */
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_encoder.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_modeset_helper_vtables.h>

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

static const struct drm_connector_funcs drm_atomic_init_connector_funcs = {
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.reset			= drm_atomic_helper_connector_reset,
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

	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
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

	ret = drm_atomic_commit_fill_with_defaults(NULL, state);
	KUNIT_ASSERT_EQ(test, ret, 0);

	state->allow_modeset = true;

	ret = drm_atomic_commit(state);
	KUNIT_EXPECT_EQ(test, ret, 0);

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

static struct kunit_case drm_atomic_fill_with_defaults_tests[] = {
	KUNIT_CASE(drm_test_check_fill_with_defaults),
	KUNIT_CASE(drm_test_check_fill_with_defaults_commit),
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
