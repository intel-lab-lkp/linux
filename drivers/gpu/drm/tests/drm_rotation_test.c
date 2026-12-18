// SPDX-License-Identifier: GPL-2.0
/*
 * Test cases for DRM rotation functions and macros
 *
 * Tests DRM_ROTATION_FMT_ARGS()
 */

#include <kunit/test.h>
#include <drm/drm_blend.h>

static void drm_test_rotation_fmt_args(struct kunit *test)
{
	char buf[128];

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(0));
	KUNIT_EXPECT_STREQ(test, buf, "(0x00000000)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(DRM_MODE_ROTATE_0));
	KUNIT_EXPECT_STREQ(test, buf, "rotate-0 (0x00000001)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(DRM_MODE_ROTATE_90));
	KUNIT_EXPECT_STREQ(test, buf, "rotate-90 (0x00000002)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(DRM_MODE_ROTATE_180));
	KUNIT_EXPECT_STREQ(test, buf, "rotate-180 (0x00000004)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(DRM_MODE_ROTATE_270));
	KUNIT_EXPECT_STREQ(test, buf, "rotate-270 (0x00000008)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(DRM_MODE_REFLECT_X));
	KUNIT_EXPECT_STREQ(test, buf, "reflect-x (0x00000010)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(DRM_MODE_REFLECT_Y));
	KUNIT_EXPECT_STREQ(test, buf, "reflect-y (0x00000020)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT,
		 DRM_ROTATION_FMT_ARGS(DRM_MODE_ROTATE_0 | DRM_MODE_ROTATE_90 |
				       DRM_MODE_REFLECT_X));
	KUNIT_EXPECT_STREQ(test, buf, "rotate-0 rotate-90 reflect-x (0x00000013)");

	unsigned int all = DRM_MODE_ROTATE_0 | DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_180 |
			   DRM_MODE_ROTATE_270 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y;

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT, DRM_ROTATION_FMT_ARGS(all));
	KUNIT_EXPECT_STREQ(test, buf,
			   "rotate-0 rotate-90 rotate-180 rotate-270 reflect-x reflect-y (0x0000003f)");

	memset(buf, 0, sizeof(buf));
	snprintf(buf, sizeof(buf), DRM_ROTATION_FMT,
		 DRM_ROTATION_FMT_ARGS(DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y));
	KUNIT_EXPECT_STREQ(test, buf, "reflect-x reflect-y (0x00000030)");
}

static struct kunit_case drm_rotation_tests[] = {
	KUNIT_CASE(drm_test_rotation_fmt_args),
	{}
};

static struct kunit_suite drm_rotation_test_suite = {
	.name = "drm_rotation",
	.test_cases = drm_rotation_tests,
};

kunit_test_suite(drm_rotation_test_suite);

MODULE_DESCRIPTION("Test cases for DRM rotation functions and macros");
MODULE_LICENSE("GPL");
