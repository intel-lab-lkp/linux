// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <kunit/test.h>

#include "hantro.h"
#include "hantro_av1.h"

static void hantro_av1_input_buffer_params_test(struct kunit *test)
{
	struct v4l2_ctrl_av1_tile_group_entry entries[] = {
		{ .tile_offset = 19, .tile_size = 20 },
		{ .tile_offset = 64, .tile_size = 64 },
	};
	struct hantro_av1_input_buffer params;
	int ret;

	ret = hantro_av1_input(entries, ARRAY_SIZE(entries), 128, 256, &params);

	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, params.offset, (u32)16);
	KUNIT_EXPECT_EQ(test, params.start_bit, (u32)24);
	KUNIT_EXPECT_EQ(test, params.stream_len, (u32)112);
	KUNIT_EXPECT_EQ(test, params.buffer_len, (u32)240);
}

static void hantro_av1_input_buffer_offset_test(struct kunit *test)
{
	struct v4l2_ctrl_av1_tile_group_entry entry = {
		.tile_offset = 129,
		.tile_size = 1,
	};
	struct hantro_av1_input_buffer params;
	int ret;

	ret = hantro_av1_input(&entry, 1, 128, 256, &params);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	entry.tile_offset = 128;
	entry.tile_size = 0;
	ret = hantro_av1_input(&entry, 1, 128, 256, &params);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
}

static void hantro_av1_input_buffer_size_test(struct kunit *test)
{
	struct v4l2_ctrl_av1_tile_group_entry entry = {
		.tile_offset = 96,
		.tile_size = 33,
	};
	struct hantro_av1_input_buffer params;
	int ret;

	ret = hantro_av1_input(&entry, 1, 128, 256, &params);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
}

static void hantro_av1_input_buffer_group_test(struct kunit *test)
{
	struct v4l2_ctrl_av1_tile_group_entry entries[] = {
		{ .tile_offset = 16, .tile_size = 32 },
		{ .tile_offset = 120, .tile_size = 9 },
	};
	struct hantro_av1_input_buffer params;
	int ret;

	ret = hantro_av1_input(entries, ARRAY_SIZE(entries), 128, 256, &params);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);

	ret = hantro_av1_input(entries, ARRAY_SIZE(entries), 256, 128, &params);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
}

static void hantro_av1_input_buffer_order_test(struct kunit *test)
{
	struct v4l2_ctrl_av1_tile_group_entry entries[] = {
		{ .tile_offset = 32, .tile_size = 8 },
		{ .tile_offset = 31, .tile_size = 1 },
	};
	struct hantro_av1_input_buffer params;
	int ret;

	ret = hantro_av1_input(entries, ARRAY_SIZE(entries), 128, 256, &params);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
}

static struct kunit_case hantro_av1_test_cases[] = {
	KUNIT_CASE(hantro_av1_input_buffer_params_test),
	KUNIT_CASE(hantro_av1_input_buffer_offset_test),
	KUNIT_CASE(hantro_av1_input_buffer_size_test),
	KUNIT_CASE(hantro_av1_input_buffer_group_test),
	KUNIT_CASE(hantro_av1_input_buffer_order_test),
	{}
};

static struct kunit_suite hantro_av1_test_suite = {
	.name = "hantro-av1-input",
	.test_cases = hantro_av1_test_cases,
};

kunit_test_suite(hantro_av1_test_suite);

MODULE_DESCRIPTION("KUnit tests for Hantro AV1 input validation");
MODULE_LICENSE("GPL");
