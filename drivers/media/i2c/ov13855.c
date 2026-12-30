// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017 Intel Corporation.
// Copyright (c) 2026 Mathesh Velayudan <123v.mathesh@gmail.com>
//
// OmniVision OV13855 (color Bayer) and OV13358 (monochrome) sensor driver.
//
// Expects a 24 MHz MCLK input. For 4-lane MIPI CSI-2 at 10 bits per pixel:
// pixel rate = link frequency * 2 * 4 lanes / 10.

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define OV13855_XVCLK_FREQ		24000000
#define OV13855_NUM_DATA_LANES		4

#define OV13855_REG_MODE_SELECT		CCI_REG8(0x0100)
#define OV13855_MODE_STANDBY		0x00
#define OV13855_MODE_STREAMING		0x01

#define OV13855_REG_CHIP_ID		CCI_REG16(0x300b)
#define OV13855_CHIP_ID			0xd855

#define OV13855_REG_EXPOSURE		CCI_REG24(0x3500)
#define OV13855_EXPOSURE_MIN		4
#define OV13855_EXPOSURE_STEP		1
#define OV13855_EXPOSURE_DEFAULT	2048

#define OV13855_REG_ANALOG_GAIN		CCI_REG16(0x3508)
#define OV13855_ANA_GAIN_MIN		0x80
#define OV13855_ANA_GAIN_MAX		0x7c0
#define OV13855_ANA_GAIN_STEP		1
#define OV13855_ANA_GAIN_DEFAULT	0x80

#define OV13855_REG_VTS			CCI_REG16(0x380e)
#define OV13855_VTS_MAX			0x7fff
#define OV13855_VTS_30FPS		0x0c8e

#define OV13855_REG_TEST_PATTERN	CCI_REG8(0x4503)
#define OV13855_TEST_PATTERN_ENABLE	BIT(7)
#define OV13855_TEST_PATTERN_MASK	0xfc

#define OV13855_REG_B_MWB_GAIN		CCI_REG16(0x5100)
#define OV13855_REG_G_MWB_GAIN		CCI_REG16(0x5102)
#define OV13855_REG_R_MWB_GAIN		CCI_REG16(0x5104)
#define OV13855_DGTL_GAIN_MIN		0
#define OV13855_DGTL_GAIN_MAX		16384
#define OV13855_DGTL_GAIN_DEFAULT	1024
#define OV13855_DGTL_GAIN_STEP		1

#define OV13855_LINK_FREQ_550MHZ	550000000ULL
#define OV13855_PIXELS_PER_LINE		4571
#define OV13855_NUM_OF_SKIP_FRAMES	2

static const char * const ov13855_supply_names[] = {
	"avdd",
	"dvdd",
	"dovdd",
};

#define OV13855_NUM_SUPPLIES		ARRAY_SIZE(ov13855_supply_names)

static const char * const ov13855_test_pattern_menu[] = {
	"Disabled",
	"Vertical Color Bar Type 1",
	"Vertical Color Bar Type 2",
	"Vertical Color Bar Type 3",
	"Vertical Color Bar Type 4",
};

static const s64 link_freq_menu_items[] = {
	OV13855_LINK_FREQ_550MHZ,
};

struct ov13855_mode {
	u32 width;
	u32 height;
	u32 vts_def;
	u32 vts_min;
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
};

struct ov13855_variant {
	u32 code;
	const struct ov13855_mode *modes;
	unsigned int num_modes;
};

static const struct cci_reg_sequence ov13855_common_regs[] = {
	{ CCI_REG8(0x0103), 0x01 },
	{ CCI_REG8(0x0300), 0x06 },
	{ CCI_REG8(0x0301), 0x02 },
	{ CCI_REG8(0x0302), 0x26 },
	{ CCI_REG8(0x0303), 0x00 },
	{ CCI_REG8(0x0304), 0x00 },
	{ CCI_REG8(0x0305), 0x01 },
	{ CCI_REG8(0x0307), 0x01 },
	{ CCI_REG8(0x030b), 0x06 },
	{ CCI_REG8(0x030c), 0x02 },
	{ CCI_REG8(0x030d), 0x88 },
	{ CCI_REG8(0x0312), 0x11 },
	{ CCI_REG8(0x3508), 0x02 },
	{ CCI_REG8(0x3509), 0x00 },
	{ CCI_REG8(0x350a), 0x00 },
	{ CCI_REG8(0x350e), 0x00 },
	{ CCI_REG8(0x3510), 0x00 },
	{ CCI_REG8(0x3511), 0x02 },
	{ CCI_REG8(0x3512), 0x00 },
	{ CCI_REG8(0x3600), 0x2b },
	{ CCI_REG8(0x3601), 0x52 },
	{ CCI_REG8(0x3602), 0x60 },
	{ CCI_REG8(0x3612), 0x05 },
	{ CCI_REG8(0x3613), 0xa4 },
	{ CCI_REG8(0x3620), 0x80 },
	{ CCI_REG8(0x3621), 0x10 },
	{ CCI_REG8(0x3622), 0x30 },
	{ CCI_REG8(0x3624), 0x1c },
	{ CCI_REG8(0x3640), 0x10 },
	{ CCI_REG8(0x3641), 0x70 },
	{ CCI_REG8(0x3661), 0x80 },
	{ CCI_REG8(0x3664), 0x73 },
	{ CCI_REG8(0x3665), 0xa7 },
	{ CCI_REG8(0x366e), 0xff },
	{ CCI_REG8(0x366f), 0xf4 },
	{ CCI_REG8(0x3674), 0x00 },
	{ CCI_REG8(0x3679), 0x0c },
	{ CCI_REG8(0x367f), 0x01 },
	{ CCI_REG8(0x3680), 0x0c },
	{ CCI_REG8(0x3681), 0x50 },
	{ CCI_REG8(0x3682), 0x50 },
	{ CCI_REG8(0x3683), 0xa9 },
	{ CCI_REG8(0x3684), 0xa9 },
	{ CCI_REG8(0x3709), 0x5f },
	{ CCI_REG8(0x371a), 0x3e },
	{ CCI_REG8(0x3738), 0xcc },
	{ CCI_REG8(0x373d), 0x26 },
	{ CCI_REG8(0x3764), 0x20 },
	{ CCI_REG8(0x3765), 0x20 },
	{ CCI_REG8(0x37a1), 0x36 },
	{ CCI_REG8(0x37a8), 0x3b },
	{ CCI_REG8(0x37ab), 0x31 },
	{ CCI_REG8(0x37c3), 0xf1 },
	{ CCI_REG8(0x37c5), 0x00 },
	{ CCI_REG8(0x37d8), 0x03 },
	{ CCI_REG8(0x37da), 0xc2 },
	{ CCI_REG8(0x37dc), 0x02 },
	{ CCI_REG8(0x37e0), 0x00 },
	{ CCI_REG8(0x3822), 0xc2 },
	{ CCI_REG8(0x3823), 0x18 },
	{ CCI_REG8(0x3832), 0x00 },
	{ CCI_REG8(0x3c80), 0x00 },
	{ CCI_REG8(0x3c87), 0x01 },
	{ CCI_REG8(0x3c8c), 0x19 },
	{ CCI_REG8(0x3c8d), 0x1c },
	{ CCI_REG8(0x3c90), 0x00 },
	{ CCI_REG8(0x3c91), 0x00 },
	{ CCI_REG8(0x3c92), 0x00 },
	{ CCI_REG8(0x3c93), 0x00 },
	{ CCI_REG8(0x3c94), 0x40 },
	{ CCI_REG8(0x3c95), 0x54 },
	{ CCI_REG8(0x3c96), 0x34 },
	{ CCI_REG8(0x3c97), 0x04 },
	{ CCI_REG8(0x3c98), 0x00 },
	{ CCI_REG8(0x3d8c), 0x73 },
	{ CCI_REG8(0x3d8d), 0xc0 },
	{ CCI_REG8(0x3f00), 0x0b },
	{ CCI_REG8(0x3f03), 0x00 },
	{ CCI_REG8(0x4001), 0xe0 },
	{ CCI_REG8(0x4008), 0x00 },
	{ CCI_REG8(0x4017), 0x08 },
	{ CCI_REG8(0x4052), 0x00 },
	{ CCI_REG8(0x4053), 0x80 },
	{ CCI_REG8(0x4054), 0x00 },
	{ CCI_REG8(0x4055), 0x80 },
	{ CCI_REG8(0x4056), 0x00 },
	{ CCI_REG8(0x4057), 0x80 },
	{ CCI_REG8(0x4058), 0x00 },
	{ CCI_REG8(0x4059), 0x80 },
	{ CCI_REG8(0x405e), 0x20 },
	{ CCI_REG8(0x4500), 0x07 },
	{ CCI_REG8(0x4503), 0x00 },
	{ CCI_REG8(0x450a), 0x04 },
	{ CCI_REG8(0x4809), 0x04 },
	{ CCI_REG8(0x480c), 0x12 },
	{ CCI_REG8(0x481f), 0x30 },
	{ CCI_REG8(0x4833), 0x10 },
	{ CCI_REG8(0x4d01), 0xc9 },
	{ CCI_REG8(0x4d02), 0xbc },
	{ CCI_REG8(0x4d03), 0xd7 },
	{ CCI_REG8(0x4d04), 0xf0 },
	{ CCI_REG8(0x4d05), 0xa2 },
	{ CCI_REG8(0x5000), 0xff },
	{ CCI_REG8(0x5001), 0x07 },
	{ CCI_REG8(0x5040), 0x39 },
	{ CCI_REG8(0x5041), 0x60 },
	{ CCI_REG8(0x5180), 0x00 },
	{ CCI_REG8(0x5181), 0x10 },
	{ CCI_REG8(0x5182), 0x02 },
	{ CCI_REG8(0x5183), 0x0f },
	{ CCI_REG8(0x5200), 0x1b },
	{ CCI_REG8(0x520b), 0x07 },
	{ CCI_REG8(0x520c), 0x0f },
	{ CCI_REG8(0x5300), 0x70 },
	{ CCI_REG8(0x5301), 0x40 },
	{ CCI_REG8(0x5302), 0x40 },
	{ CCI_REG8(0x5303), 0x80 },
	{ CCI_REG8(0x5304), 0x00 },
	{ CCI_REG8(0x5305), 0x40 },
	{ CCI_REG8(0x5306), 0x00 },
	{ CCI_REG8(0x5307), 0x40 },
	{ CCI_REG8(0x5308), 0x00 },
	{ CCI_REG8(0x5309), 0x9d },
	{ CCI_REG8(0x530a), 0x00 },
	{ CCI_REG8(0x530b), 0xe0 },
	{ CCI_REG8(0x530c), 0x00 },
	{ CCI_REG8(0x530d), 0xf0 },
	{ CCI_REG8(0x530e), 0x01 },
	{ CCI_REG8(0x530f), 0x10 },
	{ CCI_REG8(0x5310), 0x01 },
	{ CCI_REG8(0x5311), 0x20 },
	{ CCI_REG8(0x5312), 0x01 },
	{ CCI_REG8(0x5313), 0x20 },
	{ CCI_REG8(0x5314), 0x01 },
	{ CCI_REG8(0x5315), 0x20 },
	{ CCI_REG8(0x5316), 0x08 },
	{ CCI_REG8(0x5317), 0x08 },
	{ CCI_REG8(0x5318), 0x10 },
	{ CCI_REG8(0x5319), 0xbb },
	{ CCI_REG8(0x531a), 0xaa },
	{ CCI_REG8(0x531b), 0xaa },
	{ CCI_REG8(0x531c), 0xaa },
	{ CCI_REG8(0x531d), 0x0a },
	{ CCI_REG8(0x5405), 0x02 },
	{ CCI_REG8(0x5406), 0x67 },
	{ CCI_REG8(0x5407), 0x01 },
	{ CCI_REG8(0x5408), 0x4a },
	{ CCI_REG8(0x3012), 0x40 },
	{ CCI_REG8(0x3021), 0x23 },
	{ CCI_REG8(0x484b), 0x07 },
	{ CCI_REG8(0x3022), 0x01 },
	{ CCI_REG8(0x3013), 0x32 },
	{ CCI_REG8(0x3016), 0x72 },
	{ CCI_REG8(0x301b), 0xf0 },
	{ CCI_REG8(0x301f), 0xd0 },
	{ CCI_REG8(0x3106), 0x15 },
	{ CCI_REG8(0x3107), 0x23 },
	{ CCI_REG8(0x3500), 0x00 },
	{ CCI_REG8(0x3501), 0x80 },
	{ CCI_REG8(0x3502), 0x00 },
	{ CCI_REG8(0x3662), 0x12 },
	{ CCI_REG8(0x3714), 0x24 },
	{ CCI_REG8(0x3737), 0x04 },
	{ CCI_REG8(0x3739), 0x12 },
	{ CCI_REG8(0x37c2), 0x04 },
	{ CCI_REG8(0x37d9), 0x0c },
	{ CCI_REG8(0x37e1), 0x0a },
	{ CCI_REG8(0x37e2), 0x14 },
	{ CCI_REG8(0x37e3), 0x04 },
	{ CCI_REG8(0x37e4), 0x2a },
	{ CCI_REG8(0x37e5), 0x03 },
	{ CCI_REG8(0x37e6), 0x04 },
	{ CCI_REG8(0x3800), 0x00 },
	{ CCI_REG8(0x3802), 0x00 },
	{ CCI_REG8(0x3804), 0x10 },
	{ CCI_REG8(0x3806), 0x0c },
	{ CCI_REG8(0x3808), 0x10 },
	{ CCI_REG8(0x380a), 0x0c },
	{ CCI_REG8(0x380c), 0x04 },
	{ CCI_REG8(0x380d), 0x62 },
	{ CCI_REG8(0x380e), 0x0c },
	{ CCI_REG8(0x380f), 0x8e },
	{ CCI_REG8(0x3812), 0x00 },
	{ CCI_REG8(0x3813), 0x08 },
	{ CCI_REG8(0x3814), 0x01 },
	{ CCI_REG8(0x3815), 0x01 },
	{ CCI_REG8(0x3816), 0x01 },
	{ CCI_REG8(0x3817), 0x01 },
	{ CCI_REG8(0x3820), 0xa8 },
	{ CCI_REG8(0x3821), 0x00 },
	{ CCI_REG8(0x3829), 0x03 },
	{ CCI_REG8(0x4009), 0x0f },
	{ CCI_REG8(0x4011), 0xf0 },
	{ CCI_REG8(0x4050), 0x04 },
	{ CCI_REG8(0x4051), 0x0b },
	{ CCI_REG8(0x4837), 0x0f },
	{ CCI_REG8(0x4902), 0x01 },
	{ CCI_REG8(0x4d00), 0x02 },
};

static const struct cci_reg_sequence ov13855_4224x3136_regs[] = {
	{ CCI_REG8(0x3801), 0x00 },
	{ CCI_REG8(0x3803), 0x08 },
	{ CCI_REG8(0x3805), 0x9f },
	{ CCI_REG8(0x3807), 0x57 },
	{ CCI_REG8(0x3809), 0x80 },
	{ CCI_REG8(0x380b), 0x40 },
	{ CCI_REG8(0x3811), 0x18 },
	{ CCI_REG8(0x3826), 0x11 },
	{ CCI_REG8(0x3827), 0x1c },
};

static const struct cci_reg_sequence ov13358_4160x3120_regs[] = {
	{ CCI_REG8(0x3002), 0x21 },
	{ CCI_REG8(0x3663), 0x26 },
	{ CCI_REG8(0x3801), 0x20 },
	{ CCI_REG8(0x3803), 0x10 },
	{ CCI_REG8(0x3805), 0x7f },
	{ CCI_REG8(0x3807), 0x4f },
	{ CCI_REG8(0x3809), 0x40 },
	{ CCI_REG8(0x380b), 0x30 },
	{ CCI_REG8(0x3810), 0x00 },
	{ CCI_REG8(0x3811), 0x10 },
	{ CCI_REG8(0x3824), 0x01 },
	{ CCI_REG8(0x3825), 0x18 },
	{ CCI_REG8(0x3826), 0x18 },
	{ CCI_REG8(0x3827), 0xfc },
};

static const struct ov13855_mode ov13855_modes[] = {
	{
		.width = 4224,
		.height = 3136,
		.vts_def = OV13855_VTS_30FPS,
		.vts_min = OV13855_VTS_30FPS,
		.regs = ov13855_4224x3136_regs,
		.num_regs = ARRAY_SIZE(ov13855_4224x3136_regs),
	},
};

static const struct ov13855_mode ov13358_modes[] = {
	{
		.width = 4160,
		.height = 3120,
		.vts_def = OV13855_VTS_30FPS,
		.vts_min = OV13855_VTS_30FPS,
		.regs = ov13358_4160x3120_regs,
		.num_regs = ARRAY_SIZE(ov13358_4160x3120_regs),
	},
};

static const struct ov13855_variant ov13855_variant = {
	.code = MEDIA_BUS_FMT_SBGGR10_1X10,
	.modes = ov13855_modes,
	.num_modes = ARRAY_SIZE(ov13855_modes),
};

static const struct ov13855_variant ov13358_variant = {
	.code = MEDIA_BUS_FMT_Y10_1X10,
	.modes = ov13358_modes,
	.num_modes = ARRAY_SIZE(ov13358_modes),
};

struct ov13855 {
	struct device *dev;
	struct regmap *regmap;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;

	struct clk *clk;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *pwdn_gpio;
	struct regulator_bulk_data supplies[OV13855_NUM_SUPPLIES];

	const struct ov13855_variant *variant;
	const struct ov13855_mode *cur_mode;
};

static inline struct ov13855 *to_ov13855(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov13855, sd);
}

static u64 ov13855_link_freq_to_pixel_rate(s64 link_freq)
{
	return div_u64((u64)link_freq * 2 * OV13855_NUM_DATA_LANES, 10);
}

static void ov13855_update_pad_format(const struct ov13855 *ov13855,
				      const struct ov13855_mode *mode,
				      struct v4l2_subdev_format *fmt)
{
	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.code = ov13855->variant->code;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;
	fmt->format.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->format.quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->format.xfer_func = V4L2_XFER_FUNC_NONE;
}

static int ov13855_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state)
{
	struct ov13855 *ov13855 = to_ov13855(sd);
	struct v4l2_subdev_format fmt = {
		.pad = 0,
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
	};

	ov13855_update_pad_format(ov13855, &ov13855->variant->modes[0], &fmt);
	*v4l2_subdev_state_get_format(state, 0) = fmt.format;

	return 0;
}

static int ov13855_update_digital_gain(struct ov13855 *ov13855, u32 d_gain)
{
	int ret = 0;

	cci_write(ov13855->regmap, OV13855_REG_B_MWB_GAIN, d_gain, &ret);
	cci_write(ov13855->regmap, OV13855_REG_G_MWB_GAIN, d_gain, &ret);
	cci_write(ov13855->regmap, OV13855_REG_R_MWB_GAIN, d_gain, &ret);

	return ret;
}

static int ov13855_enable_test_pattern(struct ov13855 *ov13855, u32 pattern)
{
	u64 val;
	int ret;

	ret = cci_read(ov13855->regmap, OV13855_REG_TEST_PATTERN, &val, NULL);
	if (ret)
		return ret;

	if (pattern)
		val = (val & OV13855_TEST_PATTERN_MASK) |
		      ((pattern - 1) & ~OV13855_TEST_PATTERN_MASK) |
		      OV13855_TEST_PATTERN_ENABLE;
	else
		val &= ~OV13855_TEST_PATTERN_ENABLE;

	return cci_write(ov13855->regmap, OV13855_REG_TEST_PATTERN, val, NULL);
}

static int ov13855_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov13855 *ov13855 = container_of(ctrl->handler, struct ov13855,
					       ctrl_handler);
	s64 max;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		max = ov13855->cur_mode->height + ctrl->val - 8;
		ret = __v4l2_ctrl_modify_range(ov13855->exposure,
					       ov13855->exposure->minimum,
					       max, ov13855->exposure->step,
					       min_t(s64,
						     OV13855_EXPOSURE_DEFAULT,
						     max));
		if (ret)
			return ret;
	}

	if (pm_runtime_get_if_in_use(ov13855->dev) == 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(ov13855->regmap, OV13855_REG_ANALOG_GAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = ov13855_update_digital_gain(ov13855, ctrl->val);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(ov13855->regmap, OV13855_REG_EXPOSURE,
				(u32)ctrl->val << 4, NULL);
		break;
	case V4L2_CID_VBLANK:
		ret = cci_write(ov13855->regmap, OV13855_REG_VTS,
				ov13855->cur_mode->height + ctrl->val, NULL);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = ov13855_enable_test_pattern(ov13855, ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(ov13855->dev);

	return ret;
}

static const struct v4l2_ctrl_ops ov13855_ctrl_ops = {
	.s_ctrl = ov13855_set_ctrl,
};

static int ov13855_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	struct ov13855 *ov13855 = to_ov13855(sd);

	if (code->index > 0)
		return -EINVAL;

	code->code = ov13855->variant->code;

	return 0;
}

static int ov13855_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	struct ov13855 *ov13855 = to_ov13855(sd);

	if (fse->index >= ov13855->variant->num_modes)
		return -EINVAL;

	if (fse->code != ov13855->variant->code)
		return -EINVAL;

	fse->min_width = ov13855->variant->modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = ov13855->variant->modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static int ov13855_set_pad_format(struct v4l2_subdev *sd,
				  const struct v4l2_subdev_client_info *ci,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_format *fmt)
{
	struct ov13855 *ov13855 = to_ov13855(sd);
	const struct ov13855_mode *mode;
	s64 vblank_def, vblank_min, exp_max;
	int ret;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE &&
	    v4l2_subdev_is_streaming(sd))
		return -EBUSY;

	mode = v4l2_find_nearest_size(ov13855->variant->modes,
				      ov13855->variant->num_modes,
				      width, height,
				      fmt->format.width, fmt->format.height);

	ov13855_update_pad_format(ov13855, mode, fmt);
	*v4l2_subdev_state_get_format(state, fmt->pad) = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		return 0;

	ov13855->cur_mode = mode;

	vblank_def = mode->vts_def - mode->height;
	vblank_min = mode->vts_min - mode->height;
	ret = __v4l2_ctrl_modify_range(ov13855->vblank, vblank_min,
				       OV13855_VTS_MAX - mode->height, 1,
				       vblank_def);
	if (ret)
		return ret;

	ret = __v4l2_ctrl_s_ctrl(ov13855->vblank, vblank_def);
	if (ret)
		return ret;

	exp_max = mode->vts_def - 8;
	ret = __v4l2_ctrl_modify_range(ov13855->exposure,
				       ov13855->exposure->minimum,
				       exp_max, ov13855->exposure->step,
				       min_t(s64, OV13855_EXPOSURE_DEFAULT,
					     exp_max));
	if (ret)
		return ret;

	return __v4l2_ctrl_modify_range(ov13855->hblank,
					OV13855_PIXELS_PER_LINE - mode->width,
					OV13855_PIXELS_PER_LINE - mode->width,
					1,
					OV13855_PIXELS_PER_LINE - mode->width);
}

static int ov13855_get_skip_frames(struct v4l2_subdev *sd, u32 *frames)
{
	*frames = OV13855_NUM_OF_SKIP_FRAMES;

	return 0;
}

static int ov13855_enable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct ov13855 *ov13855 = to_ov13855(sd);
	int ret;

	ret = pm_runtime_resume_and_get(ov13855->dev);
	if (ret < 0)
		return ret;

	ret = cci_multi_reg_write(ov13855->regmap, ov13855_common_regs,
				  ARRAY_SIZE(ov13855_common_regs), NULL);
	if (ret) {
		dev_err(ov13855->dev, "failed to write common regs: %d\n", ret);
		goto err_rpm_put;
	}

	ret = cci_multi_reg_write(ov13855->regmap, ov13855->cur_mode->regs,
				  ov13855->cur_mode->num_regs, NULL);
	if (ret) {
		dev_err(ov13855->dev, "failed to write mode regs: %d\n", ret);
		goto err_rpm_put;
	}

	ret = __v4l2_ctrl_handler_setup(&ov13855->ctrl_handler);
	if (ret)
		goto err_rpm_put;

	ret = cci_write(ov13855->regmap, OV13855_REG_MODE_SELECT,
			OV13855_MODE_STREAMING, NULL);
	if (ret)
		goto err_rpm_put;

	return 0;

err_rpm_put:
	pm_runtime_put(ov13855->dev);

	return ret;
}

static int ov13855_disable_streams(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state, u32 pad,
				   u64 streams_mask)
{
	struct ov13855 *ov13855 = to_ov13855(sd);

	cci_write(ov13855->regmap, OV13855_REG_MODE_SELECT,
		  OV13855_MODE_STANDBY, NULL);
	pm_runtime_put(ov13855->dev);

	return 0;
}

static int ov13855_identify_module(struct ov13855 *ov13855)
{
	u64 val;
	int ret;

	ret = cci_read(ov13855->regmap, OV13855_REG_CHIP_ID, &val, NULL);
	if (ret)
		return ret;

	if (val != OV13855_CHIP_ID)
		return dev_err_probe(ov13855->dev, -ENODEV,
				     "chip id mismatch: expected 0x%x, got 0x%llx\n",
				     OV13855_CHIP_ID, val);

	return 0;
}

static int ov13855_power_on(struct ov13855 *ov13855)
{
	unsigned long delay_us;
	int ret;

	ret = clk_prepare_enable(ov13855->clk);
	if (ret) {
		dev_err(ov13855->dev, "failed to enable xvclk: %d\n", ret);
		return ret;
	}

	ret = regulator_bulk_enable(OV13855_NUM_SUPPLIES, ov13855->supplies);
	if (ret) {
		dev_err(ov13855->dev, "failed to enable regulators: %d\n", ret);
		goto err_disable_clk;
	}

	delay_us = DIV_ROUND_UP(8192, OV13855_XVCLK_FREQ / 1000 / 1000);
	gpiod_set_value_cansleep(ov13855->reset_gpio, 0);
	fsleep(delay_us);
	gpiod_set_value_cansleep(ov13855->pwdn_gpio, 0);
	fsleep(5000);

	return 0;

err_disable_clk:
	clk_disable_unprepare(ov13855->clk);

	return ret;
}

static void ov13855_power_off(struct ov13855 *ov13855)
{
	gpiod_set_value_cansleep(ov13855->pwdn_gpio, 1);
	clk_disable_unprepare(ov13855->clk);
	gpiod_set_value_cansleep(ov13855->reset_gpio, 1);
	regulator_bulk_disable(OV13855_NUM_SUPPLIES, ov13855->supplies);
}

static int ov13855_runtime_resume(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov13855 *ov13855 = to_ov13855(sd);

	return ov13855_power_on(ov13855);
}

static int ov13855_runtime_suspend(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov13855 *ov13855 = to_ov13855(sd);

	ov13855_power_off(ov13855);

	return 0;
}

static DEFINE_RUNTIME_DEV_PM_OPS(ov13855_pm_ops, ov13855_runtime_suspend,
				 ov13855_runtime_resume, NULL);

static const struct v4l2_subdev_video_ops ov13855_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops ov13855_pad_ops = {
	.enum_mbus_code = ov13855_enum_mbus_code,
	.enum_frame_size = ov13855_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = ov13855_set_pad_format,
	.enable_streams = ov13855_enable_streams,
	.disable_streams = ov13855_disable_streams,
};

static const struct v4l2_subdev_sensor_ops ov13855_sensor_ops = {
	.g_skip_frames = ov13855_get_skip_frames,
};

static const struct v4l2_subdev_ops ov13855_subdev_ops = {
	.video = &ov13855_video_ops,
	.pad = &ov13855_pad_ops,
	.sensor = &ov13855_sensor_ops,
};

static const struct v4l2_subdev_internal_ops ov13855_internal_ops = {
	.init_state = ov13855_init_state,
};

static int ov13855_init_controls(struct ov13855 *ov13855)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *hdl = &ov13855->ctrl_handler;
	const struct ov13855_mode *mode = ov13855->cur_mode;
	s64 vblank_def, vblank_min, hblank, exp_max;
	u64 pixel_rate;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 10);
	if (ret)
		return ret;

	ov13855->link_freq =
		v4l2_ctrl_new_int_menu(hdl, NULL, V4L2_CID_LINK_FREQ,
				       ARRAY_SIZE(link_freq_menu_items) - 1, 0,
				       link_freq_menu_items);
	if (ov13855->link_freq)
		ov13855->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	pixel_rate = ov13855_link_freq_to_pixel_rate(link_freq_menu_items[0]);
	ov13855->pixel_rate =
		v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_PIXEL_RATE,
				  pixel_rate, pixel_rate, 1, pixel_rate);

	vblank_def = mode->vts_def - mode->height;
	vblank_min = mode->vts_min - mode->height;
	ov13855->vblank =
		v4l2_ctrl_new_std(hdl, &ov13855_ctrl_ops, V4L2_CID_VBLANK,
				  vblank_min, OV13855_VTS_MAX - mode->height,
				  1, vblank_def);

	hblank = OV13855_PIXELS_PER_LINE - mode->width;
	ov13855->hblank =
		v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK, hblank, hblank,
				  1, hblank);
	if (ov13855->hblank)
		ov13855->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	exp_max = mode->vts_def - 8;
	ov13855->exposure =
		v4l2_ctrl_new_std(hdl, &ov13855_ctrl_ops, V4L2_CID_EXPOSURE,
				  OV13855_EXPOSURE_MIN, exp_max,
				  OV13855_EXPOSURE_STEP,
				  min_t(s64, OV13855_EXPOSURE_DEFAULT, exp_max));

	v4l2_ctrl_new_std(hdl, &ov13855_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  OV13855_ANA_GAIN_MIN, OV13855_ANA_GAIN_MAX,
			  OV13855_ANA_GAIN_STEP, OV13855_ANA_GAIN_DEFAULT);

	v4l2_ctrl_new_std(hdl, &ov13855_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  OV13855_DGTL_GAIN_MIN, OV13855_DGTL_GAIN_MAX,
			  OV13855_DGTL_GAIN_STEP, OV13855_DGTL_GAIN_DEFAULT);

	v4l2_ctrl_new_std_menu_items(hdl, &ov13855_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(ov13855_test_pattern_menu) - 1,
				     0, 0, ov13855_test_pattern_menu);

	if (hdl->error) {
		ret = hdl->error;
		goto err_free;
	}

	ret = v4l2_fwnode_device_parse(ov13855->dev, &props);
	if (ret)
		goto err_free;

	ret = v4l2_ctrl_new_fwnode_properties(hdl, &ov13855_ctrl_ops, &props);
	if (ret)
		goto err_free;

	ov13855->sd.ctrl_handler = hdl;

	return 0;

err_free:
	v4l2_ctrl_handler_free(hdl);

	return ret;
}

static int ov13855_check_hwcfg(struct device *dev)
{
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	unsigned int i;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return dev_err_probe(dev, -ENXIO, "endpoint node not found\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != OV13855_NUM_DATA_LANES) {
		dev_err(dev, "unsupported number of data lanes: %u\n",
			bus_cfg.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto out_free;
	}

	if (!bus_cfg.nr_of_link_frequencies) {
		dev_err(dev, "no link frequencies defined\n");
		ret = -EINVAL;
		goto out_free;
	}

	for (i = 0; i < bus_cfg.nr_of_link_frequencies; i++) {
		if (bus_cfg.link_frequencies[i] == OV13855_LINK_FREQ_550MHZ)
			break;
	}

	if (i == bus_cfg.nr_of_link_frequencies) {
		dev_err(dev, "supported link frequency 550 MHz not found\n");
		ret = -EINVAL;
	}

out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);

	return ret;
}

static int ov13855_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ov13855 *ov13855;
	unsigned long freq;
	unsigned int i;
	int ret;

	ov13855 = devm_kzalloc(dev, sizeof(*ov13855), GFP_KERNEL);
	if (!ov13855)
		return -ENOMEM;

	ov13855->dev = dev;
	ov13855->variant = device_get_match_data(dev);
	if (!ov13855->variant)
		return -ENODEV;

	ret = ov13855_check_hwcfg(dev);
	if (ret)
		return ret;

	ov13855->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(ov13855->regmap))
		return dev_err_probe(dev, PTR_ERR(ov13855->regmap),
				     "failed to initialize CCI regmap\n");

	ov13855->clk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(ov13855->clk))
		return dev_err_probe(dev, PTR_ERR(ov13855->clk),
				     "failed to get clock\n");

	freq = clk_get_rate(ov13855->clk);
	if (freq != OV13855_XVCLK_FREQ)
		return dev_err_probe(dev, -EINVAL,
				     "external clock %lu is not supported\n",
				     freq);

	ov13855->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						      GPIOD_OUT_HIGH);
	if (IS_ERR(ov13855->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ov13855->reset_gpio),
				     "failed to get reset gpio\n");

	ov13855->pwdn_gpio = devm_gpiod_get_optional(dev, "powerdown",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(ov13855->pwdn_gpio))
		return dev_err_probe(dev, PTR_ERR(ov13855->pwdn_gpio),
				     "failed to get powerdown gpio\n");

	for (i = 0; i < OV13855_NUM_SUPPLIES; i++)
		ov13855->supplies[i].supply = ov13855_supply_names[i];

	ret = devm_regulator_bulk_get(dev, OV13855_NUM_SUPPLIES,
				      ov13855->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	v4l2_i2c_subdev_init(&ov13855->sd, client, &ov13855_subdev_ops);
	ov13855->sd.internal_ops = &ov13855_internal_ops;
	ov13855->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ov13855->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	ov13855->cur_mode = &ov13855->variant->modes[0];

	ret = ov13855_power_on(ov13855);
	if (ret)
		return ret;

	ret = ov13855_identify_module(ov13855);
	if (ret)
		goto err_power_off;

	ret = ov13855_init_controls(ov13855);
	if (ret)
		goto err_power_off;

	ov13855->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&ov13855->sd.entity, 1, &ov13855->pad);
	if (ret)
		goto err_ctrl_free;

	ov13855->sd.state_lock = ov13855->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&ov13855->sd);
	if (ret)
		goto err_media_cleanup;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev_sensor(&ov13855->sd);
	if (ret)
		goto err_rpm_disable;

	return 0;

err_rpm_disable:
	pm_runtime_disable(dev);
	v4l2_subdev_cleanup(&ov13855->sd);
	media_entity_cleanup(&ov13855->sd.entity);
	v4l2_ctrl_handler_free(&ov13855->ctrl_handler);
	if (!pm_runtime_status_suspended(dev))
		ov13855_power_off(ov13855);
	pm_runtime_set_suspended(dev);

	return ret;

err_media_cleanup:
	media_entity_cleanup(&ov13855->sd.entity);
err_ctrl_free:
	v4l2_ctrl_handler_free(&ov13855->ctrl_handler);
err_power_off:
	ov13855_power_off(ov13855);

	return ret;
}

static void ov13855_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov13855 *ov13855 = to_ov13855(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&ov13855->ctrl_handler);

	pm_runtime_disable(ov13855->dev);
	if (!pm_runtime_status_suspended(ov13855->dev))
		ov13855_power_off(ov13855);
	pm_runtime_set_suspended(ov13855->dev);
}

static const struct of_device_id ov13855_of_match[] = {
	{ .compatible = "ovti,ov13855", .data = &ov13855_variant },
	{ .compatible = "ovti,ov13358", .data = &ov13358_variant },
	{ }
};
MODULE_DEVICE_TABLE(of, ov13855_of_match);

static struct i2c_driver ov13855_i2c_driver = {
	.driver = {
		.name = "ov13855",
		.pm = pm_ptr(&ov13855_pm_ops),
		.of_match_table = ov13855_of_match,
	},
	.probe = ov13855_probe,
	.remove = ov13855_remove,
};
module_i2c_driver(ov13855_i2c_driver);

MODULE_AUTHOR("Mathesh Velayudan <123v.mathesh@gmail.com>");
MODULE_DESCRIPTION("OmniVision OV13855 and OV13358 sensor driver");
MODULE_LICENSE("GPL");
