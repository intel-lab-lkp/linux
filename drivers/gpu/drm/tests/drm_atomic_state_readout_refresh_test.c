// SPDX-License-Identifier: GPL-2.0
/*
 * Kunit test for the DRM atomic state readout refresh rate helpers
 */

#include <drm/drm_atomic_state_readout_helper.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_kunit_helpers.h>

#include <kunit/clk.h>
#include <kunit/test.h>

#include <linux/clk.h>
#include <linux/clk-provider.h>

/*
 * The helpers only read the rate of the clock, so the tests drive them
 * with a mock clock that reports whatever rate it was created with.
 */

struct sro_refresh_test_clk {
	struct clk_hw hw;
	unsigned long rate;
};

static unsigned long
sro_refresh_test_clk_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct sro_refresh_test_clk *tclk =
		container_of(hw, struct sro_refresh_test_clk, hw);

	return tclk->rate;
}

static const struct clk_ops sro_refresh_test_clk_ops = {
	.recalc_rate = sro_refresh_test_clk_recalc_rate,
};

static struct clk *sro_refresh_test_clk_create(struct kunit *test,
					       unsigned long rate)
{
	struct clk_init_data init = {
		.name = "sro-refresh-test-clk",
		.ops = &sro_refresh_test_clk_ops,
	};
	struct sro_refresh_test_clk *tclk;
	struct clk *clk;
	int ret;

	tclk = kunit_kzalloc(test, sizeof(*tclk), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tclk);

	tclk->rate = rate;
	tclk->hw.init = &init;

	ret = clk_hw_register_kunit(test, NULL, &tclk->hw);
	KUNIT_ASSERT_EQ(test, ret, 0);

	clk = clk_hw_get_clk_kunit(test, &tclk->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);

	return clk;
}

struct sro_refresh_test_priv {
	struct drm_device drm;
};

static struct drm_device *sro_refresh_test_drm_create(struct kunit *test)
{
	struct sro_refresh_test_priv *priv;
	struct device *dev;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	priv = drm_kunit_helper_alloc_drm_device(test, dev,
						 struct sro_refresh_test_priv,
						 drm, DRIVER_MODESET);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	return &priv->drm;
}

/* Value of the pixel clock the helpers must leave untouched on failure */
#define SRO_REFRESH_TEST_UNSET	-1UL

/* Use drm_atomic_helper_sro_find_refresh_from_clk() and its tolerance */
#define SRO_REFRESH_TEST_DEFAULT_TOLERANCE	-1

struct sro_refresh_test_case {
	const char *desc;
	unsigned int htotal;
	unsigned int vtotal;
	unsigned long clk_rate;
	int tolerance;
	unsigned int refresh;
	unsigned long pixel_clock;
};

/*
 * The tolerance of the default helper is 5 per mille, so the bounds are
 * 99.5% and 100.5% of the pixel clock of the standard mode. The
 * 1920x1080 mode, 2200x1125 once blanking is included, runs at
 * 148.5 MHz at 60 Hz, and 74.175824 MHz at 29.97 Hz.
 */
static const struct sro_refresh_test_case sro_refresh_test_cases[] = {
	{
		.desc = "1080p60",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 148500000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 60, .pixel_clock = 148500000,
	},
	{
		.desc = "1080p59.94",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 148351648,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 60, .pixel_clock = 148351648,
	},
	{
		.desc = "1080p50",
		.htotal = 2640, .vtotal = 1125, .clk_rate = 148500000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 50, .pixel_clock = 148500000,
	},
	{
		.desc = "1080p30",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 74250000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 30, .pixel_clock = 74250000,
	},
	{
		.desc = "1080p29.97",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 74175824,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 30, .pixel_clock = 74175824,
	},
	{
		.desc = "720p50",
		.htotal = 1980, .vtotal = 750, .clk_rate = 74250000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 50, .pixel_clock = 74250000,
	},
	{
		.desc = "VGA at 25.175 MHz reports the 59.94 Hz pixel clock",
		.htotal = 800, .vtotal = 525, .clk_rate = 25175000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 60, .pixel_clock = 25174825,
	},
	{
		.desc = "clock 0.4% above the standard rate",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 149094000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 60, .pixel_clock = 148500000,
	},
	{
		.desc = "clock on the upper bound",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 149242500,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 60, .pixel_clock = 148500000,
	},
	{
		.desc = "clock above the upper bound",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 149242501,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 0, .pixel_clock = SRO_REFRESH_TEST_UNSET,
	},
	{
		.desc = "clock on the lower bound",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 73804944,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 30, .pixel_clock = 74175824,
	},
	{
		.desc = "clock below the lower bound",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 73804943,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 0, .pixel_clock = SRO_REFRESH_TEST_UNSET,
	},
	{
		.desc = "clock 0.6% above the standard rate",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 149391000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 0, .pixel_clock = SRO_REFRESH_TEST_UNSET,
	},
	{
		.desc = "clock 0.6% above the standard rate, 1% tolerance",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 149391000,
		.tolerance = 10,
		.refresh = 60, .pixel_clock = 148500000,
	},
	{
		.desc = "exact clock, no tolerance",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 148500000,
		.tolerance = 0,
		.refresh = 60, .pixel_clock = 148500000,
	},
	{
		.desc = "clock 1 Hz off, no tolerance",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 148500001,
		.tolerance = 0,
		.refresh = 0, .pixel_clock = SRO_REFRESH_TEST_UNSET,
	},
	{
		.desc = "clock matching no standard rate",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 100000000,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 0, .pixel_clock = SRO_REFRESH_TEST_UNSET,
	},
	{
		.desc = "stopped clock",
		.htotal = 2200, .vtotal = 1125, .clk_rate = 0,
		.tolerance = SRO_REFRESH_TEST_DEFAULT_TOLERANCE,
		.refresh = 0, .pixel_clock = SRO_REFRESH_TEST_UNSET,
	},
};

static void sro_refresh_test_desc(const struct sro_refresh_test_case *c,
				  char *desc)
{
	strscpy(desc, c->desc, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(sro_refresh, sro_refresh_test_cases, sro_refresh_test_desc);

/*
 * Test that drm_atomic_helper_sro_find_refresh_from_clk() and its
 * tolerance variant return the nominal refresh rate, 30, 50 or 60 Hz,
 * and the pixel clock rate of the standard mode, whose pixel clock is
 * the closest to the rate of the clock, as long as it is within the
 * tolerance, boundaries included. Otherwise, they return 0 and leave
 * the pixel clock rate untouched.
 */
static void drm_test_sro_refresh_from_clk(struct kunit *test)
{
	const struct sro_refresh_test_case *c = test->param_value;
	unsigned long pixel_clock = SRO_REFRESH_TEST_UNSET;
	struct drm_device *drm;
	unsigned int refresh;
	struct clk *clk;

	drm = sro_refresh_test_drm_create(test);
	clk = sro_refresh_test_clk_create(test, c->clk_rate);

	if (c->tolerance == SRO_REFRESH_TEST_DEFAULT_TOLERANCE)
		refresh = drm_atomic_helper_sro_find_refresh_from_clk(drm, clk,
								      c->htotal,
								      c->vtotal,
								      &pixel_clock);
	else
		refresh = drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance(drm,
										     clk,
										     c->htotal,
										     c->vtotal,
										     c->tolerance,
										     &pixel_clock);

	KUNIT_EXPECT_EQ(test, refresh, c->refresh);
	KUNIT_EXPECT_EQ(test, pixel_clock, c->pixel_clock);
}

/*
 * Test that drm_atomic_helper_sro_find_refresh_from_clk() accepts a
 * NULL pixel clock pointer, for the callers that only need the refresh
 * rate.
 */
static void drm_test_sro_refresh_from_clk_no_pixel_clock(struct kunit *test)
{
	struct drm_device *drm;
	unsigned int refresh;
	struct clk *clk;

	drm = sro_refresh_test_drm_create(test);
	clk = sro_refresh_test_clk_create(test, 148500000);

	refresh = drm_atomic_helper_sro_find_refresh_from_clk(drm, clk, 2200,
							      1125, NULL);
	KUNIT_EXPECT_EQ(test, refresh, 60);
}

/*
 * Test that drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance()
 * rejects a tolerance of 1000 per mille or more, since it would accept
 * any rate, and returns 0 without touching the pixel clock rate.
 */
static void drm_test_sro_refresh_from_clk_invalid_tolerance(struct kunit *test)
{
	unsigned long pixel_clock = SRO_REFRESH_TEST_UNSET;
	struct drm_device *drm;
	unsigned int refresh;
	struct clk *clk;

	drm = sro_refresh_test_drm_create(test);
	clk = sro_refresh_test_clk_create(test, 148500000);

	refresh = drm_atomic_helper_sro_find_refresh_from_clk_with_tolerance(drm,
									     clk,
									     2200,
									     1125,
									     1000,
									     &pixel_clock);
	KUNIT_EXPECT_EQ(test, refresh, 0);
	KUNIT_EXPECT_EQ(test, pixel_clock, SRO_REFRESH_TEST_UNSET);
}

static struct kunit_case drm_atomic_sro_refresh_tests[] = {
	KUNIT_CASE_PARAM(drm_test_sro_refresh_from_clk, sro_refresh_gen_params),
	KUNIT_CASE(drm_test_sro_refresh_from_clk_no_pixel_clock),
	KUNIT_CASE(drm_test_sro_refresh_from_clk_invalid_tolerance),
	{}
};

static struct kunit_suite drm_atomic_sro_refresh_test_suite = {
	.name = "drm_atomic_sro_refresh",
	.test_cases = drm_atomic_sro_refresh_tests,
};

kunit_test_suite(drm_atomic_sro_refresh_test_suite);

MODULE_AUTHOR("Maxime Ripard <mripard@kernel.org>");
MODULE_DESCRIPTION("Kunit test for the DRM atomic state readout refresh rate helpers");
MODULE_LICENSE("GPL");
