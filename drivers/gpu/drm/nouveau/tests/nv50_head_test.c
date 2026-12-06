// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>

#include <drm/drm_connector.h>
#include <drm/drm_modes.h>

#include "../dispnv50/head.h"
#include "../nouveau_connector.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

static const struct nv50_head_func test_head_func_with_or = {
	.or = (void *)0x1,
};

static struct drm_display_mode make_1080p_mode(void)
{
	return (struct drm_display_mode) {
		.clock = 148500,
		.hdisplay = 1920,
		.hsync_start = 2008,
		.hsync_end = 2052,
		.htotal = 2200,
		.vdisplay = 1080,
		.vsync_start = 1084,
		.vsync_end = 1089,
		.vtotal = 1125,
		.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC,
	};
}

static void nv50_head_test_mode_progressive(struct kunit *test)
{
	struct nv50_head *head;
	struct nv50_head_atom *asyh;

	head = kunit_kzalloc(test, sizeof(*head), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	asyh = kunit_kzalloc(test, sizeof(*asyh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, asyh);

	head->func = &test_head_func_with_or;
	asyh->state.adjusted_mode = make_1080p_mode();

	nv50_head_atomic_check_mode(head, asyh);

	KUNIT_EXPECT_EQ(test, asyh->mode.h.active, 2200);
	KUNIT_EXPECT_EQ(test, asyh->mode.h.synce, 2052 - 2008 - 1);
	KUNIT_EXPECT_EQ(test, asyh->mode.h.blanke, 2200 - 2008 - 1);
	KUNIT_EXPECT_EQ(test, asyh->mode.h.blanks, (2200 - 2008 - 1) + 1920);

	KUNIT_EXPECT_EQ(test, asyh->mode.v.active, 1125);
	KUNIT_EXPECT_EQ(test, asyh->mode.v.synce, 1089 - 1084 - 1);
	KUNIT_EXPECT_EQ(test, asyh->mode.v.blanke, 1125 - 1084 - 1);
	KUNIT_EXPECT_EQ(test, asyh->mode.v.blanks, (1125 - 1084 - 1) + 1080);
	KUNIT_EXPECT_EQ(test, asyh->mode.v.blank2e, 0);
	KUNIT_EXPECT_EQ(test, asyh->mode.v.blank2s, 1);

	KUNIT_EXPECT_FALSE(test, asyh->mode.interlace);
	KUNIT_EXPECT_EQ(test, asyh->mode.clock, 148500);
	KUNIT_EXPECT_FALSE(test, asyh->or.nhsync);
	KUNIT_EXPECT_FALSE(test, asyh->or.nvsync);
	KUNIT_EXPECT_TRUE(test, asyh->set.or);
	KUNIT_EXPECT_TRUE(test, asyh->set.mode);
}

static void nv50_head_test_mode_interlaced_neg_sync(struct kunit *test)
{
	struct nv50_head *head;
	struct nv50_head_atom *asyh;
	struct drm_display_mode mode = make_1080p_mode();

	head = kunit_kzalloc(test, sizeof(*head), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	asyh = kunit_kzalloc(test, sizeof(*asyh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, asyh);

	head->func = &test_head_func_with_or;
	mode.flags = DRM_MODE_FLAG_INTERLACE |
		     DRM_MODE_FLAG_NHSYNC |
		     DRM_MODE_FLAG_NVSYNC;
	asyh->state.adjusted_mode = mode;

	nv50_head_atomic_check_mode(head, asyh);

	KUNIT_EXPECT_TRUE(test, asyh->mode.interlace);
	/* CRTC_INTERLACE_HALVE_V halves vertical timings before doubling */
	KUNIT_EXPECT_EQ(test, asyh->mode.v.blank2e,
			(1125 / 2) + ((1125 / 2) - (1084 / 2) - 1));
	KUNIT_EXPECT_EQ(test, asyh->mode.v.blank2s,
			asyh->mode.v.blank2e + (1080 / 2));
	KUNIT_EXPECT_EQ(test, asyh->mode.v.active, ((1125 / 2) * 2) + 1);
	KUNIT_EXPECT_TRUE(test, asyh->or.nhsync);
	KUNIT_EXPECT_TRUE(test, asyh->or.nvsync);
}

static void alloc_view_fixtures(struct kunit *test,
				struct drm_connector **conn,
				struct nv50_head_atom **armh,
				struct nv50_head_atom **asyh,
				struct nouveau_conn_atom **asyc)
{
	*conn = kunit_kzalloc(test, sizeof(**conn), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, *conn);
	*armh = kunit_kzalloc(test, sizeof(**armh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, *armh);
	*asyh = kunit_kzalloc(test, sizeof(**asyh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, *asyh);
	*asyc = kunit_kzalloc(test, sizeof(**asyc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, *asyc);
	(*asyc)->state.connector = *conn;
}

static void nv50_head_test_view_scale_none(struct kunit *test)
{
	struct drm_connector *conn;
	struct nv50_head_atom *armh, *asyh;
	struct nouveau_conn_atom *asyc;

	alloc_view_fixtures(test, &conn, &armh, &asyh, &asyc);
	asyc->scaler.mode = DRM_MODE_SCALE_NONE;
	asyc->scaler.full = false;

	asyh->state.mode = (struct drm_display_mode) {
		.hdisplay = 1280,
		.vdisplay = 720,
		.vtotal = 750,
	};
	asyh->state.adjusted_mode = make_1080p_mode();

	nv50_head_atomic_check_view(armh, asyh, asyc);

	KUNIT_EXPECT_EQ(test, asyh->view.iW, 1280);
	KUNIT_EXPECT_EQ(test, asyh->view.iH, 720);
	KUNIT_EXPECT_EQ(test, asyh->view.oW, 1280);
	KUNIT_EXPECT_EQ(test, asyh->view.oH, 720);
	KUNIT_EXPECT_TRUE(test, asyh->set.view);
}

static void nv50_head_test_view_scale_center(struct kunit *test)
{
	struct drm_connector *conn;
	struct nv50_head_atom *armh, *asyh;
	struct nouveau_conn_atom *asyc;

	alloc_view_fixtures(test, &conn, &armh, &asyh, &asyc);
	asyc->scaler.mode = DRM_MODE_SCALE_CENTER;

	/* Smaller input than output: centered 1:1 */
	asyh->state.mode = (struct drm_display_mode) {
		.hdisplay = 800,
		.vdisplay = 600,
		.vtotal = 628,
	};
	asyh->state.adjusted_mode = make_1080p_mode();

	nv50_head_atomic_check_view(armh, asyh, asyc);

	KUNIT_EXPECT_EQ(test, asyh->view.iW, 800);
	KUNIT_EXPECT_EQ(test, asyh->view.iH, 600);
	KUNIT_EXPECT_EQ(test, asyh->view.oW, 800);
	KUNIT_EXPECT_EQ(test, asyh->view.oH, 600);

	/* Larger input than output: clamped to output dimensions */
	asyh->state.mode = (struct drm_display_mode) {
		.hdisplay = 2560,
		.vdisplay = 1440,
		.vtotal = 1481,
	};

	nv50_head_atomic_check_view(armh, asyh, asyc);

	KUNIT_EXPECT_EQ(test, asyh->view.oW, 1920);
	KUNIT_EXPECT_EQ(test, asyh->view.oH, 1080);
}

static void nv50_head_test_view_scale_aspect(struct kunit *test)
{
	struct drm_connector *conn;
	struct nv50_head_atom *armh, *asyh;
	struct nouveau_conn_atom *asyc;

	alloc_view_fixtures(test, &conn, &armh, &asyh, &asyc);
	asyc->scaler.mode = DRM_MODE_SCALE_ASPECT;

	/* 4:3 input on 16:9 output -> letterbox left/right (1440x1080) */
	asyh->state.mode = (struct drm_display_mode) {
		.hdisplay = 800,
		.vdisplay = 600,
		.vtotal = 628,
	};
	asyh->state.adjusted_mode = make_1080p_mode();

	nv50_head_atomic_check_view(armh, asyh, asyc);

	KUNIT_EXPECT_EQ(test, asyh->view.oW, 1440);
	KUNIT_EXPECT_EQ(test, asyh->view.oH, 1080);

	/* 16:9 input on 4:3 output -> letterbox top/bottom (1024x576) */
	asyh->state.mode = make_1080p_mode();
	asyh->state.adjusted_mode = (struct drm_display_mode) {
		.hdisplay = 1024,
		.vdisplay = 768,
		.vtotal = 806,
	};

	nv50_head_atomic_check_view(armh, asyh, asyc);

	KUNIT_EXPECT_EQ(test, asyh->view.oW, 1024);
	KUNIT_EXPECT_EQ(test, asyh->view.oH, 576);
}

static void nv50_head_test_view_underscan_and_3d(struct kunit *test)
{
	struct drm_connector *conn;
	struct nv50_head_atom *armh, *asyh;
	struct nouveau_conn_atom *asyc;

	alloc_view_fixtures(test, &conn, &armh, &asyh, &asyc);
	asyc->scaler.mode = DRM_MODE_SCALE_FULLSCREEN;
	asyc->scaler.underscan.mode = UNDERSCAN_ON;
	asyc->scaler.underscan.hborder = 40;
	asyc->scaler.underscan.vborder = 20;

	asyh->state.mode = (struct drm_display_mode) {
		.hdisplay = 1920,
		.vdisplay = 1080,
		.vtotal = 1125,
		.flags = DRM_MODE_FLAG_3D_FRAME_PACKING,
	};
	asyh->state.adjusted_mode = make_1080p_mode();

	nv50_head_atomic_check_view(armh, asyh, asyc);

	KUNIT_EXPECT_EQ(test, asyh->view.iW, 1920);
	KUNIT_EXPECT_EQ(test, asyh->view.iH, 1080 + 1125);
	KUNIT_EXPECT_EQ(test, asyh->view.oW, 1920 - 80);
	KUNIT_EXPECT_EQ(test, asyh->view.oH, 1080 - 40);
}

static struct kunit_case nv50_head_test_cases[] = {
	KUNIT_CASE(nv50_head_test_mode_progressive),
	KUNIT_CASE(nv50_head_test_mode_interlaced_neg_sync),
	KUNIT_CASE(nv50_head_test_view_scale_none),
	KUNIT_CASE(nv50_head_test_view_scale_center),
	KUNIT_CASE(nv50_head_test_view_scale_aspect),
	KUNIT_CASE(nv50_head_test_view_underscan_and_3d),
	{ }
};

static struct kunit_suite nv50_head_test_suite = {
	.name = "nouveau-nv50-head",
	.test_cases = nv50_head_test_cases,
};

kunit_test_suite(nv50_head_test_suite);

MODULE_DESCRIPTION("KUnit tests for Nouveau dispnv50 head helpers");
MODULE_LICENSE("GPL");
