// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the HDMI infoframe library
 *
 * Currently focused on the HDMI Forum Vendor Specific InfoFrame
 * (HF-VSIF) helpers defined by the HDMI 2.1 specification.
 */

#include <kunit/test.h>
#include <linux/hdmi.h>
#include <linux/string.h>

/* Recompute the checksum of a modified infoframe of @len bytes. */
static void hdmi_test_fix_checksum(u8 *buf, size_t len)
{
	u8 csum = 0;
	size_t i;

	buf[3] = 0;
	for (i = 0; i < len; i++)
		csum += buf[i];
	buf[3] = (u8)(0x100 - csum);
}

static void drm_test_hdmi_forum_init_minimal(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe frame;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);

	KUNIT_EXPECT_EQ(test, frame.type, HDMI_INFOFRAME_TYPE_VENDOR);
	KUNIT_EXPECT_EQ(test, frame.version, 1);
	KUNIT_EXPECT_EQ(test, frame.oui, HDMI_FORUM_IEEE_OUI);
	KUNIT_EXPECT_EQ(test, frame.hf_vsif_ver, 1);
	KUNIT_EXPECT_EQ(test, frame.length, HDMI_FORUM_VENDOR_INFOFRAME_SIZE);
	KUNIT_EXPECT_EQ(test, frame.s3d_f_struct, HDMI_3D_STRUCTURE_INVALID);
	KUNIT_EXPECT_FALSE(test, frame.s3d_valid);
	KUNIT_EXPECT_FALSE(test, frame.allm);

	KUNIT_EXPECT_EQ(test, hdmi_forum_vendor_infoframe_check(&frame), 0);
}

static void drm_test_hdmi_forum_pack_minimal(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe frame;
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);

	ret = hdmi_forum_vendor_infoframe_pack(&frame, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, HDMI_INFOFRAME_HEADER_SIZE +
				   HDMI_FORUM_VENDOR_INFOFRAME_SIZE);

	/* Header. */
	KUNIT_EXPECT_EQ(test, buf[0], HDMI_INFOFRAME_TYPE_VENDOR);
	KUNIT_EXPECT_EQ(test, buf[1], 1);
	KUNIT_EXPECT_EQ(test, buf[2], HDMI_FORUM_VENDOR_INFOFRAME_SIZE);
	/* OUI: 0xc45dd8, transmitted little-endian. */
	KUNIT_EXPECT_EQ(test, buf[4], 0xd8);
	KUNIT_EXPECT_EQ(test, buf[5], 0x5d);
	KUNIT_EXPECT_EQ(test, buf[6], 0xc4);
	/* HF-VSIF version. */
	KUNIT_EXPECT_EQ(test, buf[7], 1);
	/* PB5: CCBPC=0, ALLM=0, 3D_Valid=0. */
	KUNIT_EXPECT_EQ(test, buf[8], 0);

	/* Checksum must validate (sum of all bytes is zero modulo 256). */
	{
		u8 sum = 0;
		size_t i;

		for (i = 0; i < (size_t)ret; i++)
			sum += buf[i];
		KUNIT_EXPECT_EQ(test, sum, 0);
	}
}

static void drm_test_hdmi_forum_pack_allm_ccbpc(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe frame;
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);
	frame.allm = true;
	frame.ccbpc = 5; /* 12 bpc */

	ret = hdmi_forum_vendor_infoframe_pack(&frame, buf, sizeof(buf));
	KUNIT_ASSERT_GT(test, ret, 0);

	/* PB5 layout: (ccbpc << 4) | (allm << 1) | 3d_valid */
	KUNIT_EXPECT_EQ(test, buf[8], (5 << 4) | (1 << 1));
}

static void drm_test_hdmi_forum_pack_3d_frame_packing(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe in, out;
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&in), 0);
	in.s3d_valid = true;
	in.s3d_f_struct = HDMI_3D_STRUCTURE_FRAME_PACKING;
	in.allm = true;

	ret = hdmi_forum_vendor_infoframe_pack(&in, buf, sizeof(buf));
	KUNIT_ASSERT_GT(test, ret, 0);

	/* Length grew by 1 (PB6) over the minimum. */
	KUNIT_EXPECT_EQ(test, buf[2], HDMI_FORUM_VENDOR_INFOFRAME_SIZE + 1);

	/* Round-trip through any_infoframe_unpack via hdmi_infoframe_unpack(). */
	ret = hdmi_infoframe_unpack((union hdmi_infoframe *)&any, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, any.any.oui, HDMI_FORUM_IEEE_OUI);

	out = any.hdmi_forum;
	KUNIT_EXPECT_TRUE(test, out.allm);
	KUNIT_EXPECT_TRUE(test, out.s3d_valid);
	KUNIT_EXPECT_EQ(test, out.s3d_f_struct, HDMI_3D_STRUCTURE_FRAME_PACKING);
	KUNIT_EXPECT_FALSE(test, out.s3d_addinfo_present);
	KUNIT_EXPECT_FALSE(test, out.s3d_dispdata_present);
	KUNIT_EXPECT_FALSE(test, out.s3d_metadata_present);
}

static void drm_test_hdmi_forum_pack_3d_side_by_side_half(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe in;
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&in), 0);
	in.s3d_valid = true;
	in.s3d_f_struct = HDMI_3D_STRUCTURE_SIDE_BY_SIDE_HALF;
	in.s3d_f_ext_data = 5;

	ret = hdmi_forum_vendor_infoframe_pack(&in, buf, sizeof(buf));
	KUNIT_ASSERT_GT(test, ret, 0);

	/* SbS(half) requires the 3D_Ext_Data byte. */
	KUNIT_EXPECT_EQ(test, buf[2], HDMI_FORUM_VENDOR_INFOFRAME_SIZE + 2);

	ret = hdmi_infoframe_unpack((union hdmi_infoframe *)&any, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.s3d_f_struct,
			HDMI_3D_STRUCTURE_SIDE_BY_SIDE_HALF);
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.s3d_f_ext_data, 5);
}

static void drm_test_hdmi_forum_pack_3d_addinfo(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe in;
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&in), 0);
	in.s3d_valid = true;
	in.s3d_f_struct = HDMI_3D_STRUCTURE_FRAME_PACKING;
	in.s3d_addinfo_present = true;
	in.s3d_dualview = true;
	in.s3d_view_depend = HDMI_3D_VIEW_DEPEND_RIGHT;
	in.s3d_pref_2d_view = HDMI_3D_PREF_2D_VIEW_ANY;

	ret = hdmi_forum_vendor_infoframe_pack(&in, buf, sizeof(buf));
	KUNIT_ASSERT_GT(test, ret, 0);

	/* PB7: DualView (4), ViewDependency (3:2), Preferred2DView (1:0) */
	KUNIT_EXPECT_EQ(test, buf[10], BIT(4) | (1 << 2) | 3);

	ret = hdmi_infoframe_unpack((union hdmi_infoframe *)&any, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, any.hdmi_forum.s3d_dualview);
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.s3d_view_depend,
			HDMI_3D_VIEW_DEPEND_RIGHT);
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.s3d_pref_2d_view,
			HDMI_3D_PREF_2D_VIEW_ANY);
}

static void drm_test_hdmi_forum_pack_3d_dispdata_metadata(struct kunit *test)
{
	static const u8 disp[] = { 0xd0, 0xd1, 0xd2 };
	static const u8 meta[] = { 0xe0, 0xe1 };
	struct hdmi_forum_vendor_infoframe in;
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&in), 0);
	in.s3d_valid = true;
	in.s3d_f_struct = HDMI_3D_STRUCTURE_FRAME_PACKING;
	in.s3d_dispdata_present = true;
	in.s3d_dispdata_version = 1;
	in.s3d_dispdata_length = sizeof(disp);
	in.s3d_metadata_present = true;
	in.s3d_metadata_type = 2;
	in.s3d_metadata_length = sizeof(meta);
	memcpy(in.s3d_data, disp, sizeof(disp));
	memcpy(in.s3d_data + sizeof(disp), meta, sizeof(meta));

	ret = hdmi_forum_vendor_infoframe_pack(&in, buf, sizeof(buf));
	KUNIT_ASSERT_GT(test, ret, 0);

	/* PB7: disparity header, PB8..: data, then metadata header and data. */
	KUNIT_EXPECT_EQ(test, buf[10], (1 << 5) | sizeof(disp));
	KUNIT_EXPECT_MEMEQ(test, &buf[11], disp, sizeof(disp));
	KUNIT_EXPECT_EQ(test, buf[14], (2 << 5) | sizeof(meta));
	KUNIT_EXPECT_MEMEQ(test, &buf[15], meta, sizeof(meta));

	ret = hdmi_infoframe_unpack((union hdmi_infoframe *)&any, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.s3d_dispdata_length, sizeof(disp));
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.s3d_metadata_length, sizeof(meta));
	KUNIT_EXPECT_MEMEQ(test, any.hdmi_forum.s3d_data, in.s3d_data,
			   sizeof(disp) + sizeof(meta));
}

static void drm_test_hdmi_forum_check_invalid(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe frame;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);

	frame.version = 2; /* invalid */
	KUNIT_EXPECT_LT(test, hdmi_forum_vendor_infoframe_check(&frame), 0);

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);
	frame.oui = HDMI_IEEE_OUI; /* wrong OUI */
	KUNIT_EXPECT_LT(test, hdmi_forum_vendor_infoframe_check(&frame), 0);

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);
	/* s3d_valid asserted but f_struct is INVALID. */
	frame.s3d_valid = true;
	KUNIT_EXPECT_LT(test, hdmi_forum_vendor_infoframe_check(&frame), 0);

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);
	frame.ccbpc = 9; /* 16 bpc, highest valid value */
	KUNIT_EXPECT_EQ(test, hdmi_forum_vendor_infoframe_check(&frame), 0);
	frame.ccbpc = 10; /* reserved */
	KUNIT_EXPECT_LT(test, hdmi_forum_vendor_infoframe_check(&frame), 0);
}

static void drm_test_hdmi_forum_unpack_rejects_short_buffer(struct kunit *test)
{
	union hdmi_vendor_any_infoframe any = { 0 };
	/* Header + PB1-PB5 = 9 bytes, but claim length=20. */
	u8 buf[HDMI_INFOFRAME_HEADER_SIZE + 5] = {
		HDMI_INFOFRAME_TYPE_VENDOR, 1, 20,
		0, 0xd8, 0x5d, 0xc4, 1,
	};

	KUNIT_EXPECT_LT(test,
			hdmi_infoframe_unpack((union hdmi_infoframe *)&any,
					      buf, sizeof(buf)),
			0);
}

static void drm_test_hdmi_forum_unpack_rejects_bad_oui(struct kunit *test)
{
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_HEADER_SIZE + 5] = {
		HDMI_INFOFRAME_TYPE_VENDOR, 1, 5,
		0,
		0x11, 0x22, 0x33, /* unknown OUI */
		1, 0,
	};

	hdmi_test_fix_checksum(buf, sizeof(buf));

	KUNIT_EXPECT_LT(test,
			hdmi_infoframe_unpack((union hdmi_infoframe *)&any,
					      buf, sizeof(buf)),
			0);
}

static void drm_test_hdmi_forum_unpack_rejects_bad_version(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe frame;
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);

	ret = hdmi_forum_vendor_infoframe_pack(&frame, buf, sizeof(buf));
	KUNIT_ASSERT_GT(test, ret, 0);

	/* PB4: HF-VSIF version, only version 1 is defined. */
	buf[7] = 2;
	hdmi_test_fix_checksum(buf, ret);

	KUNIT_EXPECT_LT(test,
			hdmi_infoframe_unpack((union hdmi_infoframe *)&any,
					      buf, sizeof(buf)),
			0);
}

static void drm_test_hdmi_forum_unpack_ignores_padding(struct kunit *test)
{
	struct hdmi_forum_vendor_infoframe frame;
	union hdmi_vendor_any_infoframe any = { 0 };
	u8 buf[HDMI_INFOFRAME_SIZE(MAX)] = { 0 };
	ssize_t ret;

	KUNIT_ASSERT_EQ(test, hdmi_forum_vendor_infoframe_init(&frame), 0);
	frame.allm = true;

	ret = hdmi_forum_vendor_infoframe_pack(&frame, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, HDMI_INFOFRAME_HEADER_SIZE +
				   HDMI_FORUM_VENDOR_INFOFRAME_SIZE);

	/* Declare 3 extra (zero) padding bytes beyond the payload. */
	buf[2] = HDMI_FORUM_VENDOR_INFOFRAME_SIZE + 3;
	hdmi_test_fix_checksum(buf, HDMI_INFOFRAME_HEADER_SIZE + buf[2]);

	ret = hdmi_infoframe_unpack((union hdmi_infoframe *)&any, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, any.any.oui, HDMI_FORUM_IEEE_OUI);
	KUNIT_EXPECT_TRUE(test, any.hdmi_forum.allm);
	KUNIT_EXPECT_EQ(test, any.hdmi_forum.length,
			HDMI_FORUM_VENDOR_INFOFRAME_SIZE);
	KUNIT_EXPECT_EQ(test, hdmi_forum_vendor_infoframe_check(&any.hdmi_forum), 0);
}

static struct kunit_case drm_hdmi_forum_infoframe_tests[] = {
	KUNIT_CASE(drm_test_hdmi_forum_init_minimal),
	KUNIT_CASE(drm_test_hdmi_forum_pack_minimal),
	KUNIT_CASE(drm_test_hdmi_forum_pack_allm_ccbpc),
	KUNIT_CASE(drm_test_hdmi_forum_pack_3d_frame_packing),
	KUNIT_CASE(drm_test_hdmi_forum_pack_3d_side_by_side_half),
	KUNIT_CASE(drm_test_hdmi_forum_pack_3d_addinfo),
	KUNIT_CASE(drm_test_hdmi_forum_pack_3d_dispdata_metadata),
	KUNIT_CASE(drm_test_hdmi_forum_check_invalid),
	KUNIT_CASE(drm_test_hdmi_forum_unpack_rejects_short_buffer),
	KUNIT_CASE(drm_test_hdmi_forum_unpack_rejects_bad_oui),
	KUNIT_CASE(drm_test_hdmi_forum_unpack_rejects_bad_version),
	KUNIT_CASE(drm_test_hdmi_forum_unpack_ignores_padding),
	{}
};

static struct kunit_suite drm_hdmi_forum_infoframe_test_suite = {
	.name = "drm_hdmi_forum_infoframe",
	.test_cases = drm_hdmi_forum_infoframe_tests,
};

kunit_test_suite(drm_hdmi_forum_infoframe_test_suite);

MODULE_AUTHOR("Cristian Ciocaltea <cristian.ciocaltea@collabora.com>");
MODULE_DESCRIPTION("KUnit test for the HDMI infoframe library");
MODULE_LICENSE("GPL");
