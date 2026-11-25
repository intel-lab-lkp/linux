// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit tests for the Zoran capture format negotiation.
 *
 * This file is included at the end of zoran_driver.c so that the tests can
 * reach zoran_v4l_set_format(), which is static.
 */

#include <kunit/test.h>

/* zoran_card.c: PAL square pixel timings, the largest supported geometry. */
static const struct tvnorm zoran_test_pal = { 944, 768, 83, 880, 625, 576, 16 };

static const struct zoran_format *zoran_test_format(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < NUM_FORMATS; i++)
		if (zoran_formats[i].fourcc == fourcc)
			return &zoran_formats[i];

	return NULL;
}

static struct zoran *zoran_test_alloc(struct kunit *test)
{
	struct zoran *zr;

	zr = kunit_kzalloc(test, sizeof(*zr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, zr);

	/*
	 * zoran_v4l_set_format() only reads zr->timing and only reports
	 * through pci_dbg(), so a zeroed struct pci_dev is enough.
	 */
	zr->pci_dev = kunit_kzalloc(test, sizeof(*zr->pci_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, zr->pci_dev);
	zr->timing = &zoran_test_pal;

	return zr;
}

/*
 * A format that fails validation must leave the device state describing the
 * last format that was accepted.  zr_vb2_queue_setup() sizes the capture
 * buffers from zr->buffer_size while zr36057_set_memgrab() and zr_set_buf()
 * program the chip from zr->v4l_settings, so the two must never disagree.
 */
static void zoran_set_format_rejected_keeps_state(struct kunit *test)
{
	const struct zoran_format *bgr32, *rgb555, *bgr24;
	struct zoran *zr = zoran_test_alloc(test);

	bgr32 = zoran_test_format(V4L2_PIX_FMT_BGR32);
	rgb555 = zoran_test_format(V4L2_PIX_FMT_RGB555);
	bgr24 = zoran_test_format(V4L2_PIX_FMT_BGR24);
	KUNIT_ASSERT_NOT_NULL(test, bgr32);
	KUNIT_ASSERT_NOT_NULL(test, rgb555);
	KUNIT_ASSERT_NOT_NULL(test, bgr24);

	/* 4 bytes per pixel, so the line alignment check cannot trigger. */
	KUNIT_ASSERT_EQ(test, 0, zoran_v4l_set_format(zr, 768, 576, bgr32));
	KUNIT_EXPECT_EQ(test, 768u * 576 * 4, zr->buffer_size);
	KUNIT_EXPECT_EQ(test, 768, zr->v4l_settings.width);
	KUNIT_EXPECT_EQ(test, 576, zr->v4l_settings.height);
	KUNIT_EXPECT_EQ(test, 768 * 4, zr->v4l_settings.bytesperline);

	/* 2 bytes per pixel and an odd width: rejected by the alignment check. */
	KUNIT_EXPECT_EQ(test, -EINVAL, zoran_v4l_set_format(zr, 33, 24, rgb555));
	KUNIT_EXPECT_EQ(test, 768u * 576 * 4, zr->buffer_size);
	KUNIT_EXPECT_EQ(test, 768, zr->v4l_settings.width);
	KUNIT_EXPECT_EQ(test, 576, zr->v4l_settings.height);
	KUNIT_EXPECT_EQ(test, 768 * 4, zr->v4l_settings.bytesperline);

	/* 3 bytes per pixel and a width that is not a multiple of four. */
	KUNIT_EXPECT_EQ(test, -EINVAL, zoran_v4l_set_format(zr, 33, 24, bgr24));
	KUNIT_EXPECT_EQ(test, 768u * 576 * 4, zr->buffer_size);
	KUNIT_EXPECT_EQ(test, 768 * 4, zr->v4l_settings.bytesperline);
}

/* An accepted format must describe the same frame through both fields. */
static void zoran_set_format_accepted_is_consistent(struct kunit *test)
{
	const struct zoran_format *fmt = zoran_test_format(V4L2_PIX_FMT_YUYV);
	struct zoran *zr = zoran_test_alloc(test);

	KUNIT_ASSERT_NOT_NULL(test, fmt);

	KUNIT_ASSERT_EQ(test, 0, zoran_v4l_set_format(zr, 704, 576, fmt));
	KUNIT_EXPECT_EQ(test, (unsigned int)(zr->v4l_settings.bytesperline *
					     zr->v4l_settings.height),
			zr->buffer_size);
}

/* Geometry outside the active area is rejected before anything is stored. */
static void zoran_set_format_out_of_range(struct kunit *test)
{
	const struct zoran_format *fmt = zoran_test_format(V4L2_PIX_FMT_BGR32);
	struct zoran *zr = zoran_test_alloc(test);

	KUNIT_ASSERT_NOT_NULL(test, fmt);

	KUNIT_EXPECT_EQ(test, -EINVAL, zoran_v4l_set_format(zr, 769, 576, fmt));
	KUNIT_EXPECT_EQ(test, 0u, zr->buffer_size);
	KUNIT_EXPECT_EQ(test, -EINVAL, zoran_v4l_set_format(zr, 768, 577, fmt));
	KUNIT_EXPECT_EQ(test, 0u, zr->buffer_size);
	KUNIT_EXPECT_EQ(test, -EINVAL, zoran_v4l_set_format(zr, 31, 24, fmt));
	KUNIT_EXPECT_EQ(test, 0u, zr->buffer_size);
}

static struct kunit_case zoran_test_cases[] = {
	KUNIT_CASE(zoran_set_format_rejected_keeps_state),
	KUNIT_CASE(zoran_set_format_accepted_is_consistent),
	KUNIT_CASE(zoran_set_format_out_of_range),
	{}
};

static struct kunit_suite zoran_test_suite = {
	.name = "zoran",
	.test_cases = zoran_test_cases,
};

kunit_test_suite(zoran_test_suite);
