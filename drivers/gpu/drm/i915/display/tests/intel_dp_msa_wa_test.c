// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

#include <kunit/test.h>

#include <linux/errno.h>
#include <linux/string.h>

#include "intel_display_types.h"
#include "intel_dp.h"

#define MSA_WA_TEST_DATA_N	0x800000

struct msa_wa_test_case {
	const char *name;
	int hactive;		/* pixels */
	int htotal;		/* pixels */
	int clock;		/* kHz */
	int link_rate;		/* 10 kbps units */
	int lane_count;
	int link_bpp_x16;
	int dsc_slice_count;	/* 0 for non-DSC, FEC is enabled with DSC */
	int ret;
	u32 data_m;
	bool shift_left;
};

/*
 * The expected values are computed with a reference model of the Bspec
 * formulas, cross-checked against exact rational arithmetic, not taken from
 * hardware. They include the conservative shift left for a line ending exactly
 * on a TU boundary, which the Bspec TU counting doesn't handle.
 */
static const struct msa_wa_test_case msa_wa_test_cases[] = {
	{
		.name = "1920x1080@60, HBR2 x4, 24 bpp: shift right, same TU",
		.hactive = 1920, .htotal = 2200, .clock = 148500,
		.link_rate = 540000, .lane_count = 4, .link_bpp_x16 = 24 * 16,
		.data_m = 1721740, .shift_left = false,
	}, {
		.name = "2560x1440@60 RB, HBR2 x4, 30 bpp: shift right, next TU",
		.hactive = 2560, .htotal = 2720, .clock = 241500,
		.link_rate = 540000, .lane_count = 4, .link_bpp_x16 = 30 * 16,
		.data_m = 3490721, .shift_left = false,
	}, {
		.name = "1366x768@60, HBR x2, 24 bpp: H. Active not a multiple of 4",
		.hactive = 1366, .htotal = 1792, .clock = 85500,
		.link_rate = 270000, .lane_count = 2, .link_bpp_x16 = 24 * 16,
		.data_m = 3959309, .shift_left = false,
	}, {
		.name = "1920x1080@144 RB2, HBR x4, 18 bpp: shift left, case 1",
		.hactive = 1920, .htotal = 1960, .clock = 326551,
		.link_rate = 270000, .lane_count = 4, .link_bpp_x16 = 18 * 16,
		.data_m = 5812576, .shift_left = true,
	}, {
		.name = "640x480@60, HBR2 x4, 18 bpp: shift left, case 2",
		.hactive = 640, .htotal = 800, .clock = 25200,
		.link_rate = 540000, .lane_count = 4, .link_bpp_x16 = 18 * 16,
		.data_m = 222036, .shift_left = true,
	}, {
		.name = "3840 wide, narrow H. Blank, RBR x2, 18 bpp: shift left, case 3",
		.hactive = 3840, .htotal = 3876, .clock = 141629,
		.link_rate = 162000, .lane_count = 2, .link_bpp_x16 = 18 * 16,
		.data_m = 8328791, .shift_left = true,
	}, {
		.name = "3840x2160@60 RB2, HBR3 x4, DSC 12 bpp, 4 slices: shift right",
		.hactive = 3840, .htotal = 3920, .clock = 537750,
		.link_rate = 810000, .lane_count = 4, .link_bpp_x16 = 12 * 16,
		.dsc_slice_count = 4,
		.data_m = 2129367, .shift_left = false,
	}, {
		.name = "2560x1440@144 RB2, HBR2 x2, DSC 10 bpp, 1 slice: shift left",
		.hactive = 2560, .htotal = 2600, .clock = 570960,
		.link_rate = 540000, .lane_count = 2, .link_bpp_x16 = 10 * 16,
		.dsc_slice_count = 1,
		.data_m = 5828882, .shift_left = true,
	}, {
		.name = "1280x720@60, RBR x1, 18 bpp: Data M/N > 1.0",
		.hactive = 1280, .htotal = 1650, .clock = 74250,
		.link_rate = 162000, .lane_count = 1, .link_bpp_x16 = 18 * 16,
		.ret = -ERANGE,
	}, {
		.name = "1440 wide, HBR x4, DSC 10 bpp, 8 slices: Data M/N > 1.0 after shift left",
		.hactive = 1440, .htotal = 1519, .clock = 797511,
		.link_rate = 270000, .lane_count = 4, .link_bpp_x16 = 10 * 16,
		.dsc_slice_count = 8,
		.ret = -ERANGE,
	}, {
		.name = "500 wide, HBR3 x4, 30 bpp: shift left with H. Active <= 512",
		.hactive = 500, .htotal = 752, .clock = 34291,
		.link_rate = 810000, .lane_count = 4, .link_bpp_x16 = 30 * 16,
		.ret = -ERANGE,
	}, {
		.name = "1920 wide, HBR2 x4, 24 bpp, line ends on a TU boundary: shift left",
		.hactive = 1920, .htotal = 2000, .clock = 360000,
		.link_rate = 540000, .lane_count = 4, .link_bpp_x16 = 24 * 16,
		.data_m = 4252559, .shift_left = true,
	}, {
		.name = "H. Total == H. Active: invalid",
		.hactive = 1920, .htotal = 1920, .clock = 148500,
		.link_rate = 540000, .lane_count = 4, .link_bpp_x16 = 24 * 16,
		.ret = -EINVAL,
	},
};

static void msa_wa_test_case_desc(const struct msa_wa_test_case *t, char *desc)
{
	strscpy(desc, t->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(msa_wa, msa_wa_test_cases, msa_wa_test_case_desc);

static const struct intel_dp_msa_wa_test_ops *dp_ops;

static void intel_dp_msa_wa_test_compute_m_n(struct kunit *test)
{
	const struct msa_wa_test_case *t = test->param_value;
	const struct intel_link_m_n m_n_init = {
		.tu = 64,
		.data_m = 1, .data_n = 2,
		.link_m = 3, .link_n = 4,
		.msa_wa_shift_left = true,
	};
	struct intel_link_m_n m_n = m_n_init;
	struct intel_crtc_state *crtc_state;
	struct drm_display_mode *mode;
	int ret;

	crtc_state = kunit_kzalloc(test, sizeof(*crtc_state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, crtc_state);

	mode = &crtc_state->hw.adjusted_mode;
	mode->crtc_hdisplay = t->hactive;
	mode->crtc_htotal = t->htotal;
	mode->crtc_clock = t->clock;

	crtc_state->fec_enable = !!t->dsc_slice_count;
	crtc_state->dsc.slice_config.pipes_per_line = 1;
	crtc_state->dsc.slice_config.streams_per_pipe = 1;
	crtc_state->dsc.slice_config.slices_per_stream = t->dsc_slice_count;

	ret = dp_ops->msa_wa_compute_m_n(crtc_state, t->link_rate, t->lane_count,
					 t->link_bpp_x16, t->dsc_slice_count, &m_n);
	KUNIT_EXPECT_EQ(test, ret, t->ret);

	if (ret) {
		/* The M/N state must be left intact on failure. */
		KUNIT_EXPECT_MEMEQ(test, &m_n, &m_n_init, sizeof(m_n));

		return;
	}

	KUNIT_EXPECT_EQ(test, m_n.data_m, t->data_m);
	KUNIT_EXPECT_EQ(test, m_n.data_n, MSA_WA_TEST_DATA_N);
	KUNIT_EXPECT_EQ(test, m_n.msa_wa_shift_left, t->shift_left);

	/* Only the Data M/N is adjusted. */
	KUNIT_EXPECT_EQ(test, m_n.tu, m_n_init.tu);
	KUNIT_EXPECT_EQ(test, m_n.link_m, m_n_init.link_m);
	KUNIT_EXPECT_EQ(test, m_n.link_n, m_n_init.link_n);
}

static struct kunit_case intel_dp_msa_wa_test_cases[] = {
	KUNIT_CASE_PARAM(intel_dp_msa_wa_test_compute_m_n, msa_wa_gen_params),
	{}
};

static int intel_dp_msa_wa_test_suite_init(struct kunit_suite *test_suite)
{
#ifdef I915
	dp_ops = &i915_display_dp_msa_wa_test_ops;
#else
	dp_ops = &intel_display_dp_msa_wa_test_ops;
#endif

	return 0;
}

static struct kunit_suite intel_dp_msa_wa_test_suite = {
	.name = "intel_dp_msa_wa",
	.suite_init = intel_dp_msa_wa_test_suite_init,
	.test_cases = intel_dp_msa_wa_test_cases,
};

kunit_test_suites(&intel_dp_msa_wa_test_suite);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
