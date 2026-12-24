// SPDX-License-Identifier: GPL-2.0
/*
 * OmniVision OV08A10 camera sensor driver
 *
 * Copyright (c) 2022-2023 Intel Corporation.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define OV08A10_MCLK			19200000
#define OV08A10_DATA_LANES		4
#define OV08A10_LINK_FREQ_500MHZ	500000000ULL
/* link frequency * 2 (DDR) * 4 lanes / 10 bits per pixel */
#define OV08A10_PIXEL_RATE		400000000ULL

#define OV08A10_REG_MODE_SELECT		CCI_REG8(0x0100)
#define OV08A10_MODE_STANDBY		0x00
#define OV08A10_MODE_STREAMING		0x01

#define OV08A10_REG_CHIP_ID		CCI_REG24(0x300a)
#define OV08A10_CHIP_ID			0x560841

/*
 * The sensor counts exposure and frame length in units of half a row, while
 * the V4L2 controls use full rows.
 */
#define OV08A10_UNITS_PER_ROW		2

#define OV08A10_REG_EXPOSURE		CCI_REG16(0x3501)
#define OV08A10_EXPOSURE_MIN		4
#define OV08A10_EXPOSURE_MARGIN		14
#define OV08A10_EXPOSURE_STEP		1

#define OV08A10_REG_ANALOG_GAIN		CCI_REG16(0x3508)
#define OV08A10_ANALOG_GAIN_SHIFT	1
#define OV08A10_ANALOG_GAIN_MIN		128	/* 1x */
#define OV08A10_ANALOG_GAIN_MAX		2047
#define OV08A10_ANALOG_GAIN_STEP	1

#define OV08A10_REG_DIGITAL_GAIN	CCI_REG24(0x350a)
#define OV08A10_DIGITAL_GAIN_SHIFT	6
#define OV08A10_DIGITAL_GAIN_MIN	1024	/* 1x */
#define OV08A10_DIGITAL_GAIN_MAX	16383
#define OV08A10_DIGITAL_GAIN_STEP	1

#define OV08A10_REG_VTS			CCI_REG16(0x380e)

#define OV08A10_REG_TEST_PATTERN	CCI_REG8(0x5081)
#define OV08A10_TEST_PATTERN_ENABLE	BIT(0)
#define OV08A10_TEST_PATTERN_BAR_SHIFT	4

/*
 * Pixel array size and position of the output window in it, derived from the
 * readout window and offset registers (0x3800 - 0x3813).
 */
#define OV08A10_NATIVE_WIDTH		3296
#define OV08A10_NATIVE_HEIGHT		2480
#define OV08A10_CROP_LEFT		17
#define OV08A10_CROP_TOP		17

/* The only supported mode: 3264x2448, 30 fps */
#define OV08A10_WIDTH			3264
#define OV08A10_HEIGHT			2448
#define OV08A10_MBUS_CODE		MEDIA_BUS_FMT_SGRBG10_1X10
/* Row time in pixels at OV08A10_PIXEL_RATE */
#define OV08A10_PIXELS_PER_LINE		4510
/* Frame length in rows */
#define OV08A10_VTS_DEF			2957
#define OV08A10_VTS_MIN			OV08A10_VTS_DEF
#define OV08A10_VTS_MAX			(0x7fff / OV08A10_UNITS_PER_ROW)

static const char * const ov08a10_supply_names[] = {
	"dovdd",	/* Digital I/O power */
	"avdd",		/* Analog power */
	"dvdd",		/* Digital core power */
};

static const s64 ov08a10_link_freq_menu[] = {
	OV08A10_LINK_FREQ_500MHZ,
};

static const char * const ov08a10_test_pattern_menu[] = {
	"Disabled",
	"Standard Color Bar",
	"Top-Bottom Darker Color Bar",
	"Right-Left Darker Color Bar",
	"Bottom-Top Darker Color Bar",
};

/* 3264x2448, 4 lanes, RAW10, 19.2 MHz external clock */
static const struct cci_reg_sequence ov08a10_3264x2448_regs[] = {
	{ CCI_REG8(0x0102), 0x01 },
	{ CCI_REG8(0x0304), 0x01 },
	{ CCI_REG8(0x0305), 0xe0 },
	{ CCI_REG8(0x0306), 0x01 },
	{ CCI_REG8(0x0307), 0x00 },
	{ CCI_REG8(0x0323), 0x04 },
	{ CCI_REG8(0x0324), 0x01 },
	{ CCI_REG8(0x0325), 0x90 },
	{ CCI_REG8(0x4837), 0x15 },
	{ CCI_REG8(0x3009), 0x06 },
	{ CCI_REG8(0x3012), 0x41 },
	{ CCI_REG8(0x301e), 0x98 },
	{ CCI_REG8(0x3026), 0x10 },
	{ CCI_REG8(0x3027), 0x08 },
	{ CCI_REG8(0x3106), 0x00 },
	{ CCI_REG8(0x3216), 0x01 },
	{ CCI_REG8(0x3217), 0x00 },
	{ CCI_REG8(0x3218), 0x00 },
	{ CCI_REG8(0x3219), 0x55 },
	{ CCI_REG8(0x3400), 0x00 },
	{ CCI_REG8(0x3408), 0x02 },
	{ CCI_REG8(0x340c), 0x20 },
	{ CCI_REG8(0x340d), 0x00 },
	{ CCI_REG8(0x3410), 0x00 },
	{ CCI_REG8(0x3412), 0x00 },
	{ CCI_REG8(0x3413), 0x00 },
	{ CCI_REG8(0x3414), 0x00 },
	{ CCI_REG8(0x3415), 0x00 },
	{ CCI_REG8(0x3501), 0x16 },
	{ CCI_REG8(0x3502), 0xfa },
	{ CCI_REG8(0x3504), 0x08 },
	{ CCI_REG8(0x3508), 0x04 },
	{ CCI_REG8(0x3509), 0x00 },
	{ CCI_REG8(0x353c), 0x04 },
	{ CCI_REG8(0x353d), 0x00 },
	{ CCI_REG8(0x3600), 0x20 },
	{ CCI_REG8(0x3608), 0x87 },
	{ CCI_REG8(0x3609), 0xe0 },
	{ CCI_REG8(0x360a), 0x66 },
	{ CCI_REG8(0x360c), 0x20 },
	{ CCI_REG8(0x361a), 0x80 },
	{ CCI_REG8(0x361b), 0xd0 },
	{ CCI_REG8(0x361c), 0x11 },
	{ CCI_REG8(0x361d), 0x63 },
	{ CCI_REG8(0x361e), 0x76 },
	{ CCI_REG8(0x3620), 0x50 },
	{ CCI_REG8(0x3621), 0x0a },
	{ CCI_REG8(0x3622), 0x8a },
	{ CCI_REG8(0x3625), 0x88 },
	{ CCI_REG8(0x3626), 0x49 },
	{ CCI_REG8(0x362a), 0x80 },
	{ CCI_REG8(0x3632), 0x00 },
	{ CCI_REG8(0x3633), 0x10 },
	{ CCI_REG8(0x3634), 0x10 },
	{ CCI_REG8(0x3635), 0x10 },
	{ CCI_REG8(0x3636), 0x0e },
	{ CCI_REG8(0x3659), 0x11 },
	{ CCI_REG8(0x365a), 0x23 },
	{ CCI_REG8(0x365b), 0x38 },
	{ CCI_REG8(0x365c), 0x80 },
	{ CCI_REG8(0x3661), 0x0c },
	{ CCI_REG8(0x3663), 0x40 },
	{ CCI_REG8(0x3665), 0x12 },
	{ CCI_REG8(0x3668), 0xf0 },
	{ CCI_REG8(0x3669), 0x0a },
	{ CCI_REG8(0x366a), 0x10 },
	{ CCI_REG8(0x366b), 0x43 },
	{ CCI_REG8(0x366c), 0x02 },
	{ CCI_REG8(0x3674), 0x00 },
	{ CCI_REG8(0x3706), 0x1b },
	{ CCI_REG8(0x3709), 0x25 },
	{ CCI_REG8(0x370b), 0x3f },
	{ CCI_REG8(0x370c), 0x03 },
	{ CCI_REG8(0x3713), 0x02 },
	{ CCI_REG8(0x3714), 0x63 },
	{ CCI_REG8(0x3726), 0x20 },
	{ CCI_REG8(0x373b), 0x06 },
	{ CCI_REG8(0x373d), 0x0a },
	{ CCI_REG8(0x3752), 0x00 },
	{ CCI_REG8(0x3753), 0x00 },
	{ CCI_REG8(0x3754), 0xee },
	{ CCI_REG8(0x3767), 0x08 },
	{ CCI_REG8(0x3768), 0x0e },
	{ CCI_REG8(0x3769), 0x02 },
	{ CCI_REG8(0x376a), 0x00 },
	{ CCI_REG8(0x376b), 0x00 },
	{ CCI_REG8(0x37d9), 0x08 },
	{ CCI_REG8(0x37dc), 0x00 },
	{ CCI_REG8(0x3800), 0x00 },
	{ CCI_REG8(0x3801), 0x00 },
	{ CCI_REG8(0x3802), 0x00 },
	{ CCI_REG8(0x3803), 0x08 },
	{ CCI_REG8(0x3804), 0x0c },
	{ CCI_REG8(0x3805), 0xdf },
	{ CCI_REG8(0x3806), 0x09 },
	{ CCI_REG8(0x3807), 0xa7 },
	{ CCI_REG8(0x3808), 0x0c },
	{ CCI_REG8(0x3809), 0xc0 },
	{ CCI_REG8(0x380a), 0x09 },
	{ CCI_REG8(0x380b), 0x90 },
	{ CCI_REG8(0x380c), 0x03 },
	{ CCI_REG8(0x380d), 0x86 },
	{ CCI_REG8(0x380e), 0x17 },
	{ CCI_REG8(0x380f), 0x1a },
	{ CCI_REG8(0x3810), 0x00 },
	{ CCI_REG8(0x3811), 0x11 },
	{ CCI_REG8(0x3812), 0x00 },
	{ CCI_REG8(0x3813), 0x09 },
	{ CCI_REG8(0x3814), 0x11 },
	{ CCI_REG8(0x3815), 0x11 },
	{ CCI_REG8(0x3820), 0x80 },
	{ CCI_REG8(0x3821), 0x04 },
	{ CCI_REG8(0x3823), 0x00 },
	{ CCI_REG8(0x3824), 0x00 },
	{ CCI_REG8(0x3825), 0x00 },
	{ CCI_REG8(0x3826), 0x00 },
	{ CCI_REG8(0x3827), 0x00 },
	{ CCI_REG8(0x382b), 0x08 },
	{ CCI_REG8(0x3834), 0xf4 },
	{ CCI_REG8(0x3836), 0x14 },
	{ CCI_REG8(0x3837), 0x04 },
	{ CCI_REG8(0x3898), 0x00 },
	{ CCI_REG8(0x38a0), 0x02 },
	{ CCI_REG8(0x38a1), 0x02 },
	{ CCI_REG8(0x38a2), 0x02 },
	{ CCI_REG8(0x38a3), 0x04 },
	{ CCI_REG8(0x38c3), 0x00 },
	{ CCI_REG8(0x38c4), 0x00 },
	{ CCI_REG8(0x38c5), 0x00 },
	{ CCI_REG8(0x38c6), 0x00 },
	{ CCI_REG8(0x38c7), 0x00 },
	{ CCI_REG8(0x38c8), 0x00 },
	{ CCI_REG8(0x3d8c), 0x60 },
	{ CCI_REG8(0x3d8d), 0x30 },
	{ CCI_REG8(0x3f00), 0x8b },
	{ CCI_REG8(0x4000), 0xf7 },
	{ CCI_REG8(0x4001), 0x60 },
	{ CCI_REG8(0x4002), 0x00 },
	{ CCI_REG8(0x4003), 0x40 },
	{ CCI_REG8(0x4008), 0x02 },
	{ CCI_REG8(0x4009), 0x11 },
	{ CCI_REG8(0x400a), 0x01 },
	{ CCI_REG8(0x400b), 0x00 },
	{ CCI_REG8(0x4020), 0x00 },
	{ CCI_REG8(0x4021), 0x00 },
	{ CCI_REG8(0x4022), 0x00 },
	{ CCI_REG8(0x4023), 0x00 },
	{ CCI_REG8(0x4024), 0x00 },
	{ CCI_REG8(0x4025), 0x00 },
	{ CCI_REG8(0x4026), 0x00 },
	{ CCI_REG8(0x4027), 0x00 },
	{ CCI_REG8(0x4030), 0x00 },
	{ CCI_REG8(0x4031), 0x00 },
	{ CCI_REG8(0x4032), 0x00 },
	{ CCI_REG8(0x4033), 0x00 },
	{ CCI_REG8(0x4034), 0x00 },
	{ CCI_REG8(0x4035), 0x00 },
	{ CCI_REG8(0x4036), 0x00 },
	{ CCI_REG8(0x4037), 0x00 },
	{ CCI_REG8(0x4040), 0x00 },
	{ CCI_REG8(0x4041), 0x07 },
	{ CCI_REG8(0x4201), 0x00 },
	{ CCI_REG8(0x4202), 0x00 },
	{ CCI_REG8(0x4204), 0x09 },
	{ CCI_REG8(0x4205), 0x00 },
	{ CCI_REG8(0x4300), 0xff },
	{ CCI_REG8(0x4301), 0x00 },
	{ CCI_REG8(0x4302), 0x0f },
	{ CCI_REG8(0x4500), 0x08 },
	{ CCI_REG8(0x4501), 0x00 },
	{ CCI_REG8(0x450b), 0x00 },
	{ CCI_REG8(0x4640), 0x01 },
	{ CCI_REG8(0x4641), 0x04 },
	{ CCI_REG8(0x4645), 0x03 },
	{ CCI_REG8(0x4800), 0x00 },
	{ CCI_REG8(0x4803), 0x18 },
	{ CCI_REG8(0x4809), 0x2b },
	{ CCI_REG8(0x480e), 0x02 },
	{ CCI_REG8(0x4813), 0x90 },
	{ CCI_REG8(0x481b), 0x3c },
	{ CCI_REG8(0x4847), 0x01 },
	{ CCI_REG8(0x4856), 0x58 },
	{ CCI_REG8(0x4888), 0x90 },
	{ CCI_REG8(0x4901), 0x00 },
	{ CCI_REG8(0x4902), 0x00 },
	{ CCI_REG8(0x4904), 0x09 },
	{ CCI_REG8(0x4905), 0x00 },
	{ CCI_REG8(0x5000), 0x89 },
	{ CCI_REG8(0x5001), 0x5a },
	{ CCI_REG8(0x5002), 0x51 },
	{ CCI_REG8(0x5005), 0xd0 },
	{ CCI_REG8(0x5007), 0xa0 },
	{ CCI_REG8(0x500a), 0x02 },
	{ CCI_REG8(0x500b), 0x02 },
	{ CCI_REG8(0x500c), 0x0a },
	{ CCI_REG8(0x500d), 0x0a },
	{ CCI_REG8(0x500e), 0x02 },
	{ CCI_REG8(0x500f), 0x06 },
	{ CCI_REG8(0x5010), 0x0a },
	{ CCI_REG8(0x5011), 0x0e },
	{ CCI_REG8(0x5013), 0x00 },
	{ CCI_REG8(0x5015), 0x00 },
	{ CCI_REG8(0x5017), 0x10 },
	{ CCI_REG8(0x5019), 0x00 },
	{ CCI_REG8(0x501b), 0xc0 },
	{ CCI_REG8(0x501d), 0xa0 },
	{ CCI_REG8(0x501e), 0x00 },
	{ CCI_REG8(0x501f), 0x40 },
	{ CCI_REG8(0x5058), 0x00 },
	{ CCI_REG8(0x5081), 0x00 },
	{ CCI_REG8(0x5180), 0x00 },
	{ CCI_REG8(0x5181), 0x3c },
	{ CCI_REG8(0x5182), 0x01 },
	{ CCI_REG8(0x5183), 0xfc },
	{ CCI_REG8(0x5200), 0x4f },
	{ CCI_REG8(0x5203), 0x07 },
	{ CCI_REG8(0x5208), 0xff },
	{ CCI_REG8(0x520a), 0x3f },
	{ CCI_REG8(0x520b), 0xc0 },
	{ CCI_REG8(0x520c), 0x05 },
	{ CCI_REG8(0x520d), 0xc8 },
	{ CCI_REG8(0x520e), 0x3f },
	{ CCI_REG8(0x520f), 0x0f },
	{ CCI_REG8(0x5210), 0x0a },
	{ CCI_REG8(0x5218), 0x02 },
	{ CCI_REG8(0x5219), 0x01 },
	{ CCI_REG8(0x521b), 0x02 },
	{ CCI_REG8(0x521c), 0x01 },
	{ CCI_REG8(0x58cb), 0x03 },
};

struct ov08a10 {
	struct device *dev;
	struct regmap *regmap;

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *exposure;

	struct clk *img_clk;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[ARRAY_SIZE(ov08a10_supply_names)];
};

static inline struct ov08a10 *to_ov08a10(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov08a10, sd);
}

static int ov08a10_set_test_pattern(struct ov08a10 *ov08a10, u32 pattern)
{
	u32 val = 0;

	if (pattern)
		val = (pattern - 1) << OV08A10_TEST_PATTERN_BAR_SHIFT |
		      OV08A10_TEST_PATTERN_ENABLE;

	return cci_write(ov08a10->regmap, OV08A10_REG_TEST_PATTERN, val, NULL);
}

static int ov08a10_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov08a10 *ov08a10 = container_of(ctrl->handler, struct ov08a10,
					       ctrl_handler);
	int ret;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 exposure_max = OV08A10_HEIGHT + ctrl->val -
				   OV08A10_EXPOSURE_MARGIN;

		ret = __v4l2_ctrl_modify_range(ov08a10->exposure,
					       OV08A10_EXPOSURE_MIN,
					       exposure_max,
					       OV08A10_EXPOSURE_STEP,
					       exposure_max);
		if (ret)
			return ret;
	}

	/* Controls are applied when streaming starts if the sensor is off */
	if (!pm_runtime_get_if_in_use(ov08a10->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(ov08a10->regmap, OV08A10_REG_ANALOG_GAIN,
				ctrl->val << OV08A10_ANALOG_GAIN_SHIFT, NULL);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = cci_write(ov08a10->regmap, OV08A10_REG_DIGITAL_GAIN,
				ctrl->val << OV08A10_DIGITAL_GAIN_SHIFT, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(ov08a10->regmap, OV08A10_REG_EXPOSURE,
				ctrl->val * OV08A10_UNITS_PER_ROW, NULL);
		break;
	case V4L2_CID_VBLANK:
		ret = cci_write(ov08a10->regmap, OV08A10_REG_VTS,
				(OV08A10_HEIGHT + ctrl->val) *
				OV08A10_UNITS_PER_ROW, NULL);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = ov08a10_set_test_pattern(ov08a10, ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(ov08a10->dev);

	return ret;
}

static const struct v4l2_ctrl_ops ov08a10_ctrl_ops = {
	.s_ctrl = ov08a10_set_ctrl,
};

static int ov08a10_init_controls(struct ov08a10 *ov08a10)
{
	struct v4l2_ctrl_handler *hdl = &ov08a10->ctrl_handler;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *ctrl;
	s64 exposure_max, hblank;
	int ret;

	ret = v4l2_fwnode_device_parse(ov08a10->dev, &props);
	if (ret)
		return ret;

	v4l2_ctrl_handler_init(hdl, 10);

	ctrl = v4l2_ctrl_new_int_menu(hdl, &ov08a10_ctrl_ops,
				      V4L2_CID_LINK_FREQ,
				      ARRAY_SIZE(ov08a10_link_freq_menu) - 1,
				      0, ov08a10_link_freq_menu);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(hdl, &ov08a10_ctrl_ops, V4L2_CID_PIXEL_RATE,
			  OV08A10_PIXEL_RATE, OV08A10_PIXEL_RATE, 1,
			  OV08A10_PIXEL_RATE);

	hblank = OV08A10_PIXELS_PER_LINE - OV08A10_WIDTH;
	ctrl = v4l2_ctrl_new_std(hdl, &ov08a10_ctrl_ops, V4L2_CID_HBLANK,
				 hblank, hblank, 1, hblank);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(hdl, &ov08a10_ctrl_ops, V4L2_CID_VBLANK,
			  OV08A10_VTS_MIN - OV08A10_HEIGHT,
			  OV08A10_VTS_MAX - OV08A10_HEIGHT, 1,
			  OV08A10_VTS_DEF - OV08A10_HEIGHT);

	exposure_max = OV08A10_VTS_DEF - OV08A10_EXPOSURE_MARGIN;
	ov08a10->exposure = v4l2_ctrl_new_std(hdl, &ov08a10_ctrl_ops,
					      V4L2_CID_EXPOSURE,
					      OV08A10_EXPOSURE_MIN,
					      exposure_max,
					      OV08A10_EXPOSURE_STEP,
					      exposure_max);

	v4l2_ctrl_new_std(hdl, &ov08a10_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  OV08A10_ANALOG_GAIN_MIN, OV08A10_ANALOG_GAIN_MAX,
			  OV08A10_ANALOG_GAIN_STEP, OV08A10_ANALOG_GAIN_MIN);

	v4l2_ctrl_new_std(hdl, &ov08a10_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  OV08A10_DIGITAL_GAIN_MIN, OV08A10_DIGITAL_GAIN_MAX,
			  OV08A10_DIGITAL_GAIN_STEP, OV08A10_DIGITAL_GAIN_MIN);

	v4l2_ctrl_new_std_menu_items(hdl, &ov08a10_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(ov08a10_test_pattern_menu) - 1,
				     0, 0, ov08a10_test_pattern_menu);

	v4l2_ctrl_new_fwnode_properties(hdl, &ov08a10_ctrl_ops, &props);

	if (hdl->error) {
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	ov08a10->sd.ctrl_handler = hdl;

	return 0;
}

static int ov08a10_enable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 streams_mask)
{
	struct ov08a10 *ov08a10 = to_ov08a10(sd);
	int ret;

	ret = pm_runtime_resume_and_get(ov08a10->dev);
	if (ret)
		return ret;

	ret = cci_multi_reg_write(ov08a10->regmap, ov08a10_3264x2448_regs,
				  ARRAY_SIZE(ov08a10_3264x2448_regs), NULL);
	if (ret) {
		dev_err(ov08a10->dev, "failed to set mode: %d\n", ret);
		goto err_rpm_put;
	}

	ret = __v4l2_ctrl_handler_setup(ov08a10->sd.ctrl_handler);
	if (ret)
		goto err_rpm_put;

	ret = cci_write(ov08a10->regmap, OV08A10_REG_MODE_SELECT,
			OV08A10_MODE_STREAMING, NULL);
	if (ret) {
		dev_err(ov08a10->dev, "failed to start streaming: %d\n", ret);
		goto err_rpm_put;
	}

	return 0;

err_rpm_put:
	pm_runtime_put(ov08a10->dev);

	return ret;
}

static int ov08a10_disable_streams(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   u32 pad, u64 streams_mask)
{
	struct ov08a10 *ov08a10 = to_ov08a10(sd);
	int ret;

	ret = cci_write(ov08a10->regmap, OV08A10_REG_MODE_SELECT,
			OV08A10_MODE_STANDBY, NULL);
	if (ret)
		dev_err(ov08a10->dev, "failed to stop streaming: %d\n", ret);

	pm_runtime_put(ov08a10->dev);

	return ret;
}

static int ov08a10_set_format(struct v4l2_subdev *sd,
			      const struct v4l2_subdev_client_info *ci,
			      struct v4l2_subdev_state *state,
			      struct v4l2_subdev_format *fmt)
{
	/* There is a single mode, so the format is fixed */
	return v4l2_subdev_get_fmt(sd, state, fmt);
}

static int ov08a10_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;

	code->code = OV08A10_MBUS_CODE;

	return 0;
}

static int ov08a10_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index || fse->code != OV08A10_MBUS_CODE)
		return -EINVAL;

	fse->min_width = OV08A10_WIDTH;
	fse->max_width = OV08A10_WIDTH;
	fse->min_height = OV08A10_HEIGHT;
	fse->max_height = OV08A10_HEIGHT;

	return 0;
}

static int ov08a10_get_selection(struct v4l2_subdev *sd,
				 const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r.left = OV08A10_CROP_LEFT;
		sel->r.top = OV08A10_CROP_TOP;
		sel->r.width = OV08A10_WIDTH;
		sel->r.height = OV08A10_HEIGHT;
		return 0;
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = OV08A10_NATIVE_WIDTH;
		sel->r.height = OV08A10_NATIVE_HEIGHT;
		return 0;
	default:
		return -EINVAL;
	}
}

static int ov08a10_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);

	fmt->width = OV08A10_WIDTH;
	fmt->height = OV08A10_HEIGHT;
	fmt->code = OV08A10_MBUS_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;

	return 0;
}

static const struct v4l2_subdev_video_ops ov08a10_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops ov08a10_pad_ops = {
	.set_fmt = ov08a10_set_format,
	.get_fmt = v4l2_subdev_get_fmt,
	.enum_mbus_code = ov08a10_enum_mbus_code,
	.enum_frame_size = ov08a10_enum_frame_size,
	.get_selection = ov08a10_get_selection,
	.enable_streams = ov08a10_enable_streams,
	.disable_streams = ov08a10_disable_streams,
};

static const struct v4l2_subdev_ops ov08a10_subdev_ops = {
	.video = &ov08a10_video_ops,
	.pad = &ov08a10_pad_ops,
};

static const struct media_entity_operations ov08a10_subdev_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static const struct v4l2_subdev_internal_ops ov08a10_internal_ops = {
	.init_state = ov08a10_init_state,
};

static int ov08a10_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov08a10 *ov08a10 = to_ov08a10(sd);
	int ret;

	ret = clk_prepare_enable(ov08a10->img_clk);
	if (ret) {
		dev_err(dev, "failed to enable imaging clock: %d\n", ret);
		return ret;
	}

	ret = regulator_bulk_enable(ARRAY_SIZE(ov08a10->supplies),
				    ov08a10->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		clk_disable_unprepare(ov08a10->img_clk);
		return ret;
	}

	gpiod_set_value_cansleep(ov08a10->reset, 0);
	fsleep(50 * USEC_PER_MSEC);

	return 0;
}

static int ov08a10_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov08a10 *ov08a10 = to_ov08a10(sd);

	gpiod_set_value_cansleep(ov08a10->reset, 1);
	regulator_bulk_disable(ARRAY_SIZE(ov08a10->supplies),
			       ov08a10->supplies);
	clk_disable_unprepare(ov08a10->img_clk);

	return 0;
}

static int ov08a10_get_pm_resources(struct ov08a10 *ov08a10)
{
	struct device *dev = ov08a10->dev;
	unsigned long freq;
	unsigned int i;
	int ret;

	ov08a10->img_clk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(ov08a10->img_clk))
		return dev_err_probe(dev, PTR_ERR(ov08a10->img_clk),
				     "failed to get imaging clock\n");

	freq = clk_get_rate(ov08a10->img_clk);
	if (freq != OV08A10_MCLK)
		return dev_err_probe(dev, -EINVAL,
				     "external clock %lu is not supported\n",
				     freq);

	ov08a10->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ov08a10->reset))
		return dev_err_probe(dev, PTR_ERR(ov08a10->reset),
				     "failed to get reset GPIO\n");

	for (i = 0; i < ARRAY_SIZE(ov08a10_supply_names); i++)
		ov08a10->supplies[i].supply = ov08a10_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ov08a10->supplies),
				      ov08a10->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	return 0;
}

static int ov08a10_check_hwcfg(struct ov08a10 *ov08a10)
{
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct device *dev = ov08a10->dev;
	unsigned long link_freq_bitmap;
	struct fwnode_handle *ep;
	int ret;

	/* On ACPI systems the endpoint is created by the IPU bridge code */
	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "waiting for fwnode graph endpoint\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse endpoint\n");

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != OV08A10_DATA_LANES) {
		ret = dev_err_probe(dev, -EINVAL,
				    "%u CSI-2 data lanes are not supported\n",
				    bus_cfg.bus.mipi_csi2.num_data_lanes);
		goto out_free;
	}

	ret = v4l2_link_freq_to_bitmap(dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       ov08a10_link_freq_menu,
				       ARRAY_SIZE(ov08a10_link_freq_menu),
				       &link_freq_bitmap);

out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);

	return ret;
}

static int ov08a10_identify_module(struct ov08a10 *ov08a10)
{
	u64 val;
	int ret;

	ret = cci_read(ov08a10->regmap, OV08A10_REG_CHIP_ID, &val, NULL);
	if (ret)
		return dev_err_probe(ov08a10->dev, ret,
				     "failed to read chip id\n");

	if (val != OV08A10_CHIP_ID)
		return dev_err_probe(ov08a10->dev, -ENXIO,
				     "chip id mismatch: %x != %llx\n",
				     OV08A10_CHIP_ID, val);

	return 0;
}

static int ov08a10_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ov08a10 *ov08a10;
	int ret;

	ov08a10 = devm_kzalloc(dev, sizeof(*ov08a10), GFP_KERNEL);
	if (!ov08a10)
		return -ENOMEM;

	ov08a10->dev = dev;

	ret = ov08a10_check_hwcfg(ov08a10);
	if (ret)
		return ret;

	ret = ov08a10_get_pm_resources(ov08a10);
	if (ret)
		return ret;

	ov08a10->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(ov08a10->regmap))
		return dev_err_probe(dev, PTR_ERR(ov08a10->regmap),
				     "failed to init regmap\n");

	v4l2_i2c_subdev_init(&ov08a10->sd, client, &ov08a10_subdev_ops);

	ret = ov08a10_power_on(dev);
	if (ret)
		return ret;

	ret = ov08a10_identify_module(ov08a10);
	if (ret)
		goto err_power_off;

	ret = ov08a10_init_controls(ov08a10);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init controls\n");
		goto err_power_off;
	}

	ov08a10->sd.internal_ops = &ov08a10_internal_ops;
	ov08a10->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ov08a10->sd.entity.ops = &ov08a10_subdev_entity_ops;
	ov08a10->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ov08a10->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&ov08a10->sd.entity, 1, &ov08a10->pad);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init entity pads\n");
		goto err_ctrl_handler_free;
	}

	ov08a10->sd.state_lock = ov08a10->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&ov08a10->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init subdev\n");
		goto err_entity_cleanup;
	}

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev_sensor(&ov08a10->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register subdev\n");
		goto err_pm_disable;
	}

	pm_runtime_idle(dev);

	return 0;

err_pm_disable:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&ov08a10->sd);

err_entity_cleanup:
	media_entity_cleanup(&ov08a10->sd.entity);

err_ctrl_handler_free:
	v4l2_ctrl_handler_free(&ov08a10->ctrl_handler);

err_power_off:
	ov08a10_power_off(dev);

	return ret;
}

static void ov08a10_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov08a10 *ov08a10 = to_ov08a10(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&ov08a10->ctrl_handler);

	pm_runtime_disable(ov08a10->dev);
	if (!pm_runtime_status_suspended(ov08a10->dev)) {
		ov08a10_power_off(ov08a10->dev);
		pm_runtime_set_suspended(ov08a10->dev);
	}
}

static DEFINE_RUNTIME_DEV_PM_OPS(ov08a10_pm_ops, ov08a10_power_off,
				 ov08a10_power_on, NULL);

static const struct acpi_device_id ov08a10_acpi_ids[] = {
	{ .id = "OVTI08A1" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, ov08a10_acpi_ids);

static struct i2c_driver ov08a10_i2c_driver = {
	.driver = {
		.name = "ov08a10",
		.pm = pm_ptr(&ov08a10_pm_ops),
		.acpi_match_table = ov08a10_acpi_ids,
	},
	.probe = ov08a10_probe,
	.remove = ov08a10_remove,
};
module_i2c_driver(ov08a10_i2c_driver);

MODULE_AUTHOR("Jason Chen <jason.z.chen@intel.com>");
MODULE_AUTHOR("Shawn Tu <shawnx.tu@intel.com>");
MODULE_DESCRIPTION("OmniVision OV08A10 sensor driver");
MODULE_LICENSE("GPL");
