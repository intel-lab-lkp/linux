// SPDX-License-Identifier: GPL-2.0
/*
 * V4L2 Support for the SC2336
 *
 * Copyright (C) 2026 Vicharak Computers Pvt. Ltd.
 *
 * Based on Rockchip sc2336 Camera Driver
 * Copyright (C) 2022 Rockchip Electronics Co., Ltd.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define SC2336_XCLK_FREQ		(24 * HZ_PER_MHZ)
#define SC2336_LINK_FREQ_405MBPS	202500000ULL
#define SC2336_NUM_LANES		2
#define SC2336_BITS_PER_SAMPLE		10

#define SC2336_REG_MODE_SELECT		CCI_REG8(0x0100)
#define SC2336_MODE_STANDBY		0x00
#define SC2336_MODE_STREAMING		0x01

#define SC2336_REG_SOFTWARE_RESET	CCI_REG8(0x0103)
#define SC2336_SOFTWARE_RESET		0x01

#define SC2336_REG_CHIP_ID		CCI_REG16(0x3107)
#define SC2336_CHIP_ID			0xcb3a

#define SC2336_REG_FLIP_MIRROR		CCI_REG8(0x3221)
#define SC2336_MIRROR_MASK		(BIT(1) | BIT(2))
#define SC2336_FLIP_MASK		(BIT(5) | BIT(6))

#define SC2336_REG_VTS			CCI_REG16(0x320e)
#define SC2336_VTS_MAX			0x7fff

/* Exposure in lines, stored in bits [19:4] of a 24-bit register */
#define SC2336_REG_EXPOSURE		CCI_REG24(0x3e00)
#define SC2336_EXPOSURE_SHIFT		4
#define SC2336_EXPOSURE_MIN		1
#define SC2336_EXPOSURE_STEP		1
#define SC2336_EXPOSURE_MARGIN		6

#define SC2336_REG_DIG_FINE_GAIN	CCI_REG8(0x3e07)
#define SC2336_REG_ANA_GAIN		CCI_REG8(0x3e09)

/* Digital fine gain in 1/128 steps, must be a multiple of 4 */
#define SC2336_DGAIN_MIN		0x80
#define SC2336_DGAIN_MAX		0xfc
#define SC2336_DGAIN_STEP		4
#define SC2336_DGAIN_DEFAULT		0x80

#define SC2336_REG_TEST_PATTERN		CCI_REG8(0x4501)
#define SC2336_TEST_PATTERN_ENABLE	BIT(3)

static const char * const sc2336_supply_names[] = {
	"avdd",		/* Analog power */
	"dovdd",	/* Digital I/O power */
	"dvdd",		/* Digital core power */
};

#define SC2336_NUM_SUPPLIES ARRAY_SIZE(sc2336_supply_names)

struct sc2336_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
};

struct sc2336 {
	struct device *dev;
	struct regmap *regmap;
	struct clk *xclk;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *powerdown_gpio;
	struct regulator_bulk_data supplies[SC2336_NUM_SUPPLIES];

	struct v4l2_subdev sd;
	struct media_pad pad;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;

	unsigned int link_freq_index;
};

static inline struct sc2336 *to_sc2336(struct v4l2_subdev *sd)
{
	return container_of(sd, struct sc2336, sd);
}

/* 1920x1080 @ 30 fps, RAW10, 24 MHz input clock, 2 lanes @ 405 Mbps */
static const struct cci_reg_sequence sc2336_1920x1080_regs[] = {
	{ CCI_REG8(0x36e9), 0x80 },
	{ CCI_REG8(0x37f9), 0x80 },
	{ CCI_REG8(0x301f), 0x02 },
	{ CCI_REG8(0x3106), 0x05 },
	{ CCI_REG8(0x320c), 0x08 },
	{ CCI_REG8(0x320d), 0xca },
	{ CCI_REG8(0x320e), 0x04 },
	{ CCI_REG8(0x320f), 0xb0 },
	{ CCI_REG8(0x3248), 0x04 },
	{ CCI_REG8(0x3249), 0x0b },
	{ CCI_REG8(0x3253), 0x08 },
	{ CCI_REG8(0x3301), 0x09 },
	{ CCI_REG8(0x3302), 0xff },
	{ CCI_REG8(0x3303), 0x10 },
	{ CCI_REG8(0x3306), 0x68 },
	{ CCI_REG8(0x3307), 0x02 },
	{ CCI_REG8(0x330a), 0x01 },
	{ CCI_REG8(0x330b), 0x18 },
	{ CCI_REG8(0x330c), 0x16 },
	{ CCI_REG8(0x330d), 0xff },
	{ CCI_REG8(0x3318), 0x02 },
	{ CCI_REG8(0x3321), 0x0a },
	{ CCI_REG8(0x3327), 0x0e },
	{ CCI_REG8(0x332b), 0x12 },
	{ CCI_REG8(0x3333), 0x10 },
	{ CCI_REG8(0x3334), 0x40 },
	{ CCI_REG8(0x335e), 0x06 },
	{ CCI_REG8(0x335f), 0x0a },
	{ CCI_REG8(0x3364), 0x1f },
	{ CCI_REG8(0x337c), 0x02 },
	{ CCI_REG8(0x337d), 0x0e },
	{ CCI_REG8(0x3390), 0x09 },
	{ CCI_REG8(0x3391), 0x0f },
	{ CCI_REG8(0x3392), 0x1f },
	{ CCI_REG8(0x3393), 0x20 },
	{ CCI_REG8(0x3394), 0x20 },
	{ CCI_REG8(0x3395), 0xff },
	{ CCI_REG8(0x33a2), 0x04 },
	{ CCI_REG8(0x33b1), 0x80 },
	{ CCI_REG8(0x33b2), 0x68 },
	{ CCI_REG8(0x33b3), 0x42 },
	{ CCI_REG8(0x33f9), 0x78 },
	{ CCI_REG8(0x33fb), 0xe0 },
	{ CCI_REG8(0x33fc), 0x0f },
	{ CCI_REG8(0x33fd), 0x1f },
	{ CCI_REG8(0x349f), 0x03 },
	{ CCI_REG8(0x34a6), 0x0f },
	{ CCI_REG8(0x34a7), 0x1f },
	{ CCI_REG8(0x34a8), 0x42 },
	{ CCI_REG8(0x34a9), 0x06 },
	{ CCI_REG8(0x34aa), 0x01 },
	{ CCI_REG8(0x34ab), 0x28 },
	{ CCI_REG8(0x34ac), 0x01 },
	{ CCI_REG8(0x34ad), 0x90 },
	{ CCI_REG8(0x3630), 0xf4 },
	{ CCI_REG8(0x3633), 0x22 },
	{ CCI_REG8(0x3639), 0xf4 },
	{ CCI_REG8(0x363c), 0x47 },
	{ CCI_REG8(0x3670), 0x09 },
	{ CCI_REG8(0x3674), 0xf4 },
	{ CCI_REG8(0x3675), 0xfb },
	{ CCI_REG8(0x3676), 0xed },
	{ CCI_REG8(0x367c), 0x09 },
	{ CCI_REG8(0x367d), 0x0f },
	{ CCI_REG8(0x3690), 0x22 },
	{ CCI_REG8(0x3691), 0x22 },
	{ CCI_REG8(0x3692), 0x22 },
	{ CCI_REG8(0x3698), 0x89 },
	{ CCI_REG8(0x3699), 0x96 },
	{ CCI_REG8(0x369a), 0xd0 },
	{ CCI_REG8(0x369b), 0xd0 },
	{ CCI_REG8(0x369c), 0x09 },
	{ CCI_REG8(0x369d), 0x0f },
	{ CCI_REG8(0x36a2), 0x09 },
	{ CCI_REG8(0x36a3), 0x0f },
	{ CCI_REG8(0x36a4), 0x1f },
	{ CCI_REG8(0x36d0), 0x01 },
	{ CCI_REG8(0x36ea), 0x09 },
	{ CCI_REG8(0x36eb), 0x0c },
	{ CCI_REG8(0x36ec), 0x1c },
	{ CCI_REG8(0x36ed), 0x28 },
	{ CCI_REG8(0x3722), 0xe1 },
	{ CCI_REG8(0x3724), 0x41 },
	{ CCI_REG8(0x3725), 0xc1 },
	{ CCI_REG8(0x3728), 0x20 },
	{ CCI_REG8(0x37fa), 0x09 },
	{ CCI_REG8(0x37fb), 0x32 },
	{ CCI_REG8(0x37fc), 0x11 },
	{ CCI_REG8(0x37fd), 0x37 },
	{ CCI_REG8(0x3900), 0x0d },
	{ CCI_REG8(0x3905), 0x98 },
	{ CCI_REG8(0x391b), 0x81 },
	{ CCI_REG8(0x391c), 0x10 },
	{ CCI_REG8(0x3933), 0x81 },
	{ CCI_REG8(0x3934), 0xc5 },
	{ CCI_REG8(0x3940), 0x68 },
	{ CCI_REG8(0x3941), 0x00 },
	{ CCI_REG8(0x3942), 0x01 },
	{ CCI_REG8(0x3943), 0xc6 },
	{ CCI_REG8(0x3952), 0x02 },
	{ CCI_REG8(0x3953), 0x0f },
	{ CCI_REG8(0x3e01), 0x4a },
	{ CCI_REG8(0x3e02), 0xa0 },
	{ CCI_REG8(0x3e08), 0x1f },
	{ CCI_REG8(0x3e1b), 0x14 },
	{ CCI_REG8(0x440e), 0x02 },
	{ CCI_REG8(0x4509), 0x38 },
	{ CCI_REG8(0x4819), 0x06 },
	{ CCI_REG8(0x481b), 0x03 },
	{ CCI_REG8(0x481d), 0x0b },
	{ CCI_REG8(0x481f), 0x03 },
	{ CCI_REG8(0x4821), 0x08 },
	{ CCI_REG8(0x4823), 0x03 },
	{ CCI_REG8(0x4825), 0x03 },
	{ CCI_REG8(0x4827), 0x03 },
	{ CCI_REG8(0x4829), 0x05 },
	{ CCI_REG8(0x5799), 0x06 },
	{ CCI_REG8(0x5ae0), 0xfe },
	{ CCI_REG8(0x5ae1), 0x40 },
	{ CCI_REG8(0x5ae2), 0x30 },
	{ CCI_REG8(0x5ae3), 0x28 },
	{ CCI_REG8(0x5ae4), 0x20 },
	{ CCI_REG8(0x5ae5), 0x30 },
	{ CCI_REG8(0x5ae6), 0x28 },
	{ CCI_REG8(0x5ae7), 0x20 },
	{ CCI_REG8(0x5ae8), 0x3c },
	{ CCI_REG8(0x5ae9), 0x30 },
	{ CCI_REG8(0x5aea), 0x28 },
	{ CCI_REG8(0x5aeb), 0x3c },
	{ CCI_REG8(0x5aec), 0x30 },
	{ CCI_REG8(0x5aed), 0x28 },
	{ CCI_REG8(0x5aee), 0xfe },
	{ CCI_REG8(0x5aef), 0x40 },
	{ CCI_REG8(0x5af4), 0x30 },
	{ CCI_REG8(0x5af5), 0x28 },
	{ CCI_REG8(0x5af6), 0x20 },
	{ CCI_REG8(0x5af7), 0x30 },
	{ CCI_REG8(0x5af8), 0x28 },
	{ CCI_REG8(0x5af9), 0x20 },
	{ CCI_REG8(0x5afa), 0x3c },
	{ CCI_REG8(0x5afb), 0x30 },
	{ CCI_REG8(0x5afc), 0x28 },
	{ CCI_REG8(0x5afd), 0x3c },
	{ CCI_REG8(0x5afe), 0x30 },
	{ CCI_REG8(0x5aff), 0x28 },
	{ CCI_REG8(0x36e9), 0x53 },
	{ CCI_REG8(0x37f9), 0x53 },
};

static const struct sc2336_mode sc2336_modes[] = {
	{
		.width = 1920,
		.height = 1080,
		.hts = 2250,
		.vts = 1200,
		.regs = sc2336_1920x1080_regs,
		.num_regs = ARRAY_SIZE(sc2336_1920x1080_regs),
	},
};

static const s64 sc2336_link_freq_menu[] = {
	SC2336_LINK_FREQ_405MBPS,
};

/* Analogue gain of 2^N for a control value of N */
static const u8 sc2336_again_regs[] = {
	0x00, 0x08, 0x09, 0x0b, 0x0f, 0x1f,
};

static const char * const sc2336_test_pattern_menu[] = {
	"Disabled",
	"Horizontal Gradient",
};

static u64 sc2336_pixel_rate(unsigned int link_freq_index)
{
	return div_u64(sc2336_link_freq_menu[link_freq_index] * 2 *
		       SC2336_NUM_LANES, SC2336_BITS_PER_SAMPLE);
}

static int sc2336_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct sc2336 *sc2336 = container_of(ctrl->handler, struct sc2336,
					     ctrl_handler);
	struct v4l2_subdev_state *state;
	const struct v4l2_mbus_framefmt *format;
	s64 exposure_max;
	int ret = 0;

	state = v4l2_subdev_get_locked_active_state(&sc2336->sd);
	format = v4l2_subdev_state_get_format(state, 0);

	if (ctrl->id == V4L2_CID_VBLANK) {
		exposure_max = format->height + ctrl->val -
			       SC2336_EXPOSURE_MARGIN;
		ret = __v4l2_ctrl_modify_range(sc2336->exposure,
					       sc2336->exposure->minimum,
					       exposure_max,
					       sc2336->exposure->step,
					       exposure_max);
		if (ret)
			return ret;
	}

	if (!pm_runtime_get_if_in_use(sc2336->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		cci_write(sc2336->regmap, SC2336_REG_EXPOSURE,
			  ctrl->val << SC2336_EXPOSURE_SHIFT, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		cci_write(sc2336->regmap, SC2336_REG_ANA_GAIN,
			  sc2336_again_regs[ctrl->val], &ret);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		cci_write(sc2336->regmap, SC2336_REG_DIG_FINE_GAIN,
			  ctrl->val, &ret);
		break;
	case V4L2_CID_VBLANK:
		cci_write(sc2336->regmap, SC2336_REG_VTS,
			  format->height + ctrl->val, &ret);
		break;
	case V4L2_CID_HFLIP:
		cci_update_bits(sc2336->regmap, SC2336_REG_FLIP_MIRROR,
				SC2336_MIRROR_MASK,
				ctrl->val ? SC2336_MIRROR_MASK : 0, &ret);
		break;
	case V4L2_CID_VFLIP:
		cci_update_bits(sc2336->regmap, SC2336_REG_FLIP_MIRROR,
				SC2336_FLIP_MASK,
				ctrl->val ? SC2336_FLIP_MASK : 0, &ret);
		break;
	case V4L2_CID_TEST_PATTERN:
		cci_update_bits(sc2336->regmap, SC2336_REG_TEST_PATTERN,
				SC2336_TEST_PATTERN_ENABLE,
				ctrl->val ? SC2336_TEST_PATTERN_ENABLE : 0,
				&ret);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put_autosuspend(sc2336->dev);

	return ret;
}

static const struct v4l2_ctrl_ops sc2336_ctrl_ops = {
	.s_ctrl = sc2336_set_ctrl,
};

static int sc2336_init_controls(struct sc2336 *sc2336)
{
	struct v4l2_ctrl_handler *hdl = &sc2336->ctrl_handler;
	const struct sc2336_mode *mode = &sc2336_modes[0];
	struct v4l2_fwnode_device_properties props;
	s64 vblank_def, hblank, exposure_max;
	u64 pixel_rate;
	int ret;

	ret = v4l2_fwnode_device_parse(sc2336->dev, &props);
	if (ret)
		return ret;

	v4l2_ctrl_handler_init(hdl, 12);

	sc2336->link_freq = v4l2_ctrl_new_int_menu(hdl, NULL,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(sc2336_link_freq_menu) - 1,
						   sc2336->link_freq_index,
						   sc2336_link_freq_menu);
	if (sc2336->link_freq)
		sc2336->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	pixel_rate = sc2336_pixel_rate(sc2336->link_freq_index);
	sc2336->pixel_rate = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_PIXEL_RATE,
					       pixel_rate, pixel_rate, 1,
					       pixel_rate);

	hblank = mode->hts - mode->width;
	sc2336->hblank = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK,
					   hblank, hblank, 1, hblank);
	if (sc2336->hblank)
		sc2336->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank_def = mode->vts - mode->height;
	sc2336->vblank = v4l2_ctrl_new_std(hdl, &sc2336_ctrl_ops,
					   V4L2_CID_VBLANK, vblank_def,
					   SC2336_VTS_MAX - mode->height, 1,
					   vblank_def);

	exposure_max = mode->vts - SC2336_EXPOSURE_MARGIN;
	sc2336->exposure = v4l2_ctrl_new_std(hdl, &sc2336_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     SC2336_EXPOSURE_MIN, exposure_max,
					     SC2336_EXPOSURE_STEP,
					     exposure_max);

	v4l2_ctrl_new_std(hdl, &sc2336_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  0, ARRAY_SIZE(sc2336_again_regs) - 1, 1, 0);

	v4l2_ctrl_new_std(hdl, &sc2336_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  SC2336_DGAIN_MIN, SC2336_DGAIN_MAX,
			  SC2336_DGAIN_STEP, SC2336_DGAIN_DEFAULT);

	v4l2_ctrl_new_std(hdl, &sc2336_ctrl_ops, V4L2_CID_HFLIP, 0, 1, 1, 0);
	v4l2_ctrl_new_std(hdl, &sc2336_ctrl_ops, V4L2_CID_VFLIP, 0, 1, 1, 0);

	v4l2_ctrl_new_std_menu_items(hdl, &sc2336_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(sc2336_test_pattern_menu) - 1,
				     0, 0, sc2336_test_pattern_menu);

	v4l2_ctrl_new_fwnode_properties(hdl, &sc2336_ctrl_ops, &props);

	if (hdl->error) {
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	sc2336->sd.ctrl_handler = hdl;

	return 0;
}

static void sc2336_update_pad_format(const struct sc2336_mode *mode,
				     struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = MEDIA_BUS_FMT_SBGGR10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static const struct sc2336_mode *
sc2336_find_mode(const struct v4l2_mbus_framefmt *fmt)
{
	return v4l2_find_nearest_size(sc2336_modes, ARRAY_SIZE(sc2336_modes),
				      width, height, fmt->width, fmt->height);
}

static int sc2336_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct sc2336 *sc2336 = to_sc2336(sd);
	const struct sc2336_mode *mode;
	int ret;

	mode = sc2336_find_mode(v4l2_subdev_state_get_format(state, 0));

	ret = pm_runtime_resume_and_get(sc2336->dev);
	if (ret)
		return ret;

	ret = cci_write(sc2336->regmap, SC2336_REG_SOFTWARE_RESET,
			SC2336_SOFTWARE_RESET, NULL);
	if (ret)
		goto err_rpm_put;

	usleep_range(5000, 6000);

	ret = cci_multi_reg_write(sc2336->regmap, mode->regs, mode->num_regs,
				  NULL);
	if (ret) {
		dev_err(sc2336->dev, "failed to write mode registers: %d\n",
			ret);
		goto err_rpm_put;
	}

	ret = __v4l2_ctrl_handler_setup(sd->ctrl_handler);
	if (ret)
		goto err_rpm_put;

	/* Wait for the PLL to lock after leaving bypass mode */
	usleep_range(5000, 6000);

	ret = cci_write(sc2336->regmap, SC2336_REG_MODE_SELECT,
			SC2336_MODE_STREAMING, NULL);
	if (ret)
		goto err_rpm_put;

	return 0;

err_rpm_put:
	pm_runtime_put_autosuspend(sc2336->dev);
	return ret;
}

static int sc2336_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct sc2336 *sc2336 = to_sc2336(sd);
	int ret;

	ret = cci_write(sc2336->regmap, SC2336_REG_MODE_SELECT,
			SC2336_MODE_STANDBY, NULL);
	if (ret)
		dev_err(sc2336->dev, "failed to stop streaming: %d\n", ret);

	pm_runtime_put_autosuspend(sc2336->dev);

	/* The sensor gets powered off anyway, so don't report the error */
	return 0;
}

static int sc2336_set_fmt(struct v4l2_subdev *sd,
			  const struct v4l2_subdev_client_info *ci,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	struct sc2336 *sc2336 = to_sc2336(sd);
	const struct sc2336_mode *mode;
	s64 hblank, vblank_def;
	int ret;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE &&
	    v4l2_subdev_is_streaming(sd))
		return -EBUSY;

	mode = sc2336_find_mode(&fmt->format);
	sc2336_update_pad_format(mode, &fmt->format);
	*v4l2_subdev_state_get_format(state, fmt->pad) = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		return 0;

	hblank = mode->hts - mode->width;
	ret = __v4l2_ctrl_modify_range(sc2336->hblank, hblank, hblank, 1,
				       hblank);
	if (ret)
		return ret;

	vblank_def = mode->vts - mode->height;
	ret = __v4l2_ctrl_modify_range(sc2336->vblank, vblank_def,
				       SC2336_VTS_MAX - mode->height, 1,
				       vblank_def);
	if (ret)
		return ret;

	return __v4l2_ctrl_s_ctrl(sc2336->vblank, vblank_def);
}

static int sc2336_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SBGGR10_1X10;

	return 0;
}

static int sc2336_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(sc2336_modes))
		return -EINVAL;

	if (fse->code != MEDIA_BUS_FMT_SBGGR10_1X10)
		return -EINVAL;

	fse->min_width = sc2336_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = sc2336_modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static int sc2336_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	sc2336_update_pad_format(&sc2336_modes[0],
				 v4l2_subdev_state_get_format(state, 0));

	return 0;
}

static const struct v4l2_subdev_video_ops sc2336_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops sc2336_pad_ops = {
	.enum_mbus_code = sc2336_enum_mbus_code,
	.enum_frame_size = sc2336_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = sc2336_set_fmt,
	.enable_streams = sc2336_enable_streams,
	.disable_streams = sc2336_disable_streams,
};

static const struct v4l2_subdev_ops sc2336_subdev_ops = {
	.video = &sc2336_video_ops,
	.pad = &sc2336_pad_ops,
};

static const struct v4l2_subdev_internal_ops sc2336_internal_ops = {
	.init_state = sc2336_init_state,
};

static const struct media_entity_operations sc2336_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int sc2336_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct sc2336 *sc2336 = to_sc2336(sd);
	int ret;

	ret = regulator_bulk_enable(SC2336_NUM_SUPPLIES, sc2336->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(sc2336->xclk);
	if (ret) {
		dev_err(dev, "failed to enable clock: %d\n", ret);
		goto err_regulators;
	}

	usleep_range(1000, 2000);

	gpiod_set_value_cansleep(sc2336->powerdown_gpio, 0);
	gpiod_set_value_cansleep(sc2336->reset_gpio, 0);

	usleep_range(10000, 12000);

	return 0;

err_regulators:
	regulator_bulk_disable(SC2336_NUM_SUPPLIES, sc2336->supplies);
	return ret;
}

static int sc2336_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct sc2336 *sc2336 = to_sc2336(sd);

	gpiod_set_value_cansleep(sc2336->reset_gpio, 1);
	gpiod_set_value_cansleep(sc2336->powerdown_gpio, 1);
	clk_disable_unprepare(sc2336->xclk);
	regulator_bulk_disable(SC2336_NUM_SUPPLIES, sc2336->supplies);

	return 0;
}

static int sc2336_identify_module(struct sc2336 *sc2336)
{
	u64 chip_id;
	int ret;

	ret = cci_read(sc2336->regmap, SC2336_REG_CHIP_ID, &chip_id, NULL);
	if (ret)
		return dev_err_probe(sc2336->dev, ret,
				     "failed to read chip id\n");

	if (chip_id != SC2336_CHIP_ID)
		return dev_err_probe(sc2336->dev, -ENODEV,
				     "chip id mismatch: expected 0x%04x, got 0x%04llx\n",
				     SC2336_CHIP_ID, chip_id);

	return 0;
}

static int sc2336_parse_fwnode(struct sc2336 *sc2336)
{
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct device *dev = sc2336->dev;
	struct fwnode_handle *ep;
	unsigned long link_freq_bitmap;
	int ret;

	ep = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), 0, 0, 0);
	if (!ep)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "waiting for fwnode graph endpoint\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse endpoint\n");

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != SC2336_NUM_LANES) {
		ret = dev_err_probe(dev, -EINVAL,
				    "only %u data lanes are supported, got %u\n",
				    SC2336_NUM_LANES,
				    bus_cfg.bus.mipi_csi2.num_data_lanes);
		goto out_free;
	}

	ret = v4l2_link_freq_to_bitmap(dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       sc2336_link_freq_menu,
				       ARRAY_SIZE(sc2336_link_freq_menu),
				       &link_freq_bitmap);
	if (ret)
		goto out_free;

	sc2336->link_freq_index = __ffs(link_freq_bitmap);

out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int sc2336_get_resources(struct sc2336 *sc2336)
{
	struct device *dev = sc2336->dev;
	unsigned long rate;
	unsigned int i;
	int ret;

	sc2336->xclk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(sc2336->xclk))
		return dev_err_probe(dev, PTR_ERR(sc2336->xclk),
				     "failed to get clock\n");

	rate = clk_get_rate(sc2336->xclk);
	if (rate != SC2336_XCLK_FREQ)
		return dev_err_probe(dev, -EINVAL,
				     "unsupported clock rate %lu Hz\n", rate);

	for (i = 0; i < SC2336_NUM_SUPPLIES; i++)
		sc2336->supplies[i].supply = sc2336_supply_names[i];

	ret = devm_regulator_bulk_get(dev, SC2336_NUM_SUPPLIES,
				      sc2336->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	sc2336->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(sc2336->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sc2336->reset_gpio),
				     "failed to get reset gpio\n");

	sc2336->powerdown_gpio = devm_gpiod_get_optional(dev, "powerdown",
							 GPIOD_OUT_HIGH);
	if (IS_ERR(sc2336->powerdown_gpio))
		return dev_err_probe(dev, PTR_ERR(sc2336->powerdown_gpio),
				     "failed to get powerdown gpio\n");

	return 0;
}

static int sc2336_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sc2336 *sc2336;
	int ret;

	sc2336 = devm_kzalloc_obj(dev, *sc2336);
	if (!sc2336)
		return -ENOMEM;

	sc2336->dev = dev;

	ret = sc2336_parse_fwnode(sc2336);
	if (ret)
		return ret;

	ret = sc2336_get_resources(sc2336);
	if (ret)
		return ret;

	sc2336->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sc2336->regmap))
		return dev_err_probe(dev, PTR_ERR(sc2336->regmap),
				     "failed to init CCI\n");

	v4l2_i2c_subdev_init(&sc2336->sd, client, &sc2336_subdev_ops);

	ret = sc2336_power_on(dev);
	if (ret)
		return ret;

	ret = sc2336_identify_module(sc2336);
	if (ret)
		goto err_power_off;

	ret = sc2336_init_controls(sc2336);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init controls\n");
		goto err_power_off;
	}

	sc2336->sd.internal_ops = &sc2336_internal_ops;
	sc2336->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sc2336->sd.entity.ops = &sc2336_entity_ops;
	sc2336->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sc2336->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&sc2336->sd.entity, 1, &sc2336->pad);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init entity pads\n");
		goto err_ctrl_free;
	}

	sc2336->sd.state_lock = sc2336->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&sc2336->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init subdev\n");
		goto err_entity_cleanup;
	}

	/* Hold a reference to keep the sensor powered until probe is done */
	pm_runtime_set_active(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);

	ret = v4l2_async_register_subdev_sensor(&sc2336->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register subdev\n");
		goto err_rpm;
	}

	pm_runtime_put_autosuspend(dev);

	return 0;

err_rpm:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
	pm_runtime_put_noidle(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&sc2336->sd);
err_entity_cleanup:
	media_entity_cleanup(&sc2336->sd.entity);
err_ctrl_free:
	v4l2_ctrl_handler_free(&sc2336->ctrl_handler);
err_power_off:
	sc2336_power_off(dev);
	return ret;
}

static void sc2336_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct sc2336 *sc2336 = to_sc2336(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sc2336->ctrl_handler);

	pm_runtime_dont_use_autosuspend(sc2336->dev);
	pm_runtime_disable(sc2336->dev);
	if (!pm_runtime_status_suspended(sc2336->dev))
		sc2336_power_off(sc2336->dev);
	pm_runtime_set_suspended(sc2336->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(sc2336_pm_ops, sc2336_power_off,
				 sc2336_power_on, NULL);

static const struct of_device_id sc2336_of_match[] = {
	{ .compatible = "smartsens,sc2336" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, sc2336_of_match);

static struct i2c_driver sc2336_i2c_driver = {
	.driver = {
		.name = "sc2336",
		.pm = pm_ptr(&sc2336_pm_ops),
		.of_match_table = sc2336_of_match,
	},
	.probe = sc2336_probe,
	.remove = sc2336_remove,
};
module_i2c_driver(sc2336_i2c_driver);

MODULE_AUTHOR("Suraj Sonawane <surajsonawane0215@gmail.com>");
MODULE_DESCRIPTION("SmartSens SC2336 image sensor driver");
MODULE_LICENSE("GPL");
