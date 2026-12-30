// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal mainline driver for the Lenovo Legion Y700 (TB-9707F) cameras.
 *
 * Register tables come from the stock vendor sensor-module binaries; the
 * hardware wiring (GSBI/CCI bus, CSIPHY, MCLK, reset and rails) is documented
 * in docs/camera-bringup.md and comes from the local TB-9707F DTBO.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#include "y700-camera-regs.h"

#define Y700_MCLK_HZ		24000000
#define Y700_DATA_LANES		4
#define Y700_SENSOR_WIDTH	0
#define Y700_REG_MODE_SELECT	0x0100
#define Y700_MODE_STANDBY	0x00
#define Y700_MODE_STREAMING	0x01

enum y700_variant_id {
	Y700_S5K4H7,
	Y700_OV13B10,
};

struct y700_mode {
	u32 width;
	u32 height;
	u64 link_freq;
	u32 pixel_rate;
	u32 hblank;
	u32 vblank;
	const struct y700_reg *regs;
	unsigned int num_regs;
};

struct y700_variant {
	enum y700_variant_id id;
	const char *name;
	const struct y700_reg *init;
	unsigned int init_num;
	const struct y700_mode *mode;
	bool check_chip_id;
	u32 chip_id_reg;
	u32 chip_id;
	u8 chip_id_len;
	u32 mbus_code;
};

static const struct y700_mode s5k4h7_mode = {
	.width = 3264,
	.height = 2448,
	.link_freq = 356000000ULL,
	.pixel_rate = 284800000U,
	/* Stock mode0 timing: line_length_pclk 3688, frame_length_lines 2530. */
	.hblank = 3688 - 3264,
	.vblank = 2530 - 2448,
	.regs = s5k4h7_mode0,
	.num_regs = ARRAY_SIZE(s5k4h7_mode0),
};

static const struct y700_mode ov13b10_mode = {
	.width = 4208,
	.height = 3120,
	.link_freq = 528000000ULL,
	.pixel_rate = 422400000U,
	/*
	 * Stock mode0 reports frame_length_lines=3196 (VBLANK 76) and
	 * pixel_clock=422.4 MHz.  Its saved line_length_pclk (1176) is less
	 * than the 4208-pixel width, so derive HTS from the same vendor
	 * fields: 422400000 / (30 * 3196) = 4405 lines -> HBLANK 197.
	 */
	.hblank = 197,
	.vblank = 76,
	.regs = ov13b10_mode0,
	.num_regs = ARRAY_SIZE(ov13b10_mode0),
};

static const struct y700_variant y700_variants[] = {
	{
		.id = Y700_S5K4H7,
		.name = "S5K4H7",
		.init = s5k4h7_init,
		.init_num = ARRAY_SIZE(s5k4h7_init),
		.mode = &s5k4h7_mode,
		.check_chip_id = false,
		.chip_id_reg = 0x0000,
		.chip_id_len = 2,
		.mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10,
	},
	{
		.id = Y700_OV13B10,
		.name = "OV13B10",
		.init = ov13b10_init,
		.init_num = ARRAY_SIZE(ov13b10_init),
		.mode = &ov13b10_mode,
		.check_chip_id = true,
		.chip_id_reg = 0x300a,
		.chip_id = 0x560d42,
		.chip_id_len = 3,
		.mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10,
	},
};

struct y700_sensor {
	struct device *dev;
	struct i2c_client *client;
	const struct y700_variant *variant;
	const struct y700_mode *mode;

	struct clk *mclk;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[3];
	struct regulator *vaf;		/* GT9768 VCM supply */

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *analog_gain;
	struct v4l2_ctrl *focus;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	s64 link_freq_menu[1];
	/* Protects the sensor state and V4L2 control handler. */
	struct mutex lock;
};

static inline struct y700_sensor *to_y700(struct v4l2_subdev *sd)
{
	return container_of(sd, struct y700_sensor, sd);
}

static int y700_read(struct y700_sensor *s, u32 reg, u8 *buf, u8 len)
{
	struct i2c_client *client = s->client;
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 2,
			.buf = (u8[]) { reg >> 8, reg & 0xff },
		}, {
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	return 0;
}

static int y700_write(struct y700_sensor *s, u16 reg, u8 value)
{
	struct i2c_client *client = s->client;
	u8 buf[3] = { reg >> 8, reg & 0xff, value };
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	if (ret != 1)
		return -EIO;

	return 0;
}

/* 1-byte register address devices on the same CCI bus (GT9768 VCM). */
static int y700_write_addr(struct y700_sensor *s, u16 addr, u8 reg, u8 value)
{
	struct i2c_client *client = s->client;
	u8 buf[2] = { reg, value };
	struct i2c_msg msg = {
		.addr = addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

/* GT9768 initSetting from TXD_ov13b10.bin (actuatorDriver regSetting). */
static const struct y700_reg gt9768_init[] = {
	{ 0x02, 0x00 },
	{ 0x03, 0x00 },
	{ 0x04, 0x00 },
	{ 0x06, 0x00 },
	{ 0x07, 0x01 },
	{ 0x08, 0x20 },
	{ 0x09, 0x00 },
	{ 0x0a, 0x00 },
};

#define GT9768_I2C_ADDR	0x0c

static int y700_vcm_init(struct y700_sensor *s)
{
	unsigned int i;
	int ret;

	/* VAF is already enabled by the OV13B10 power sequence. */
	for (i = 0; i < ARRAY_SIZE(gt9768_init); i++) {
		ret = y700_write_addr(s, GT9768_I2C_ADDR, gt9768_init[i].addr,
				      gt9768_init[i].val);
		if (ret) {
			dev_err(s->dev, "GT9768 init write %02x failed: %d\n",
				gt9768_init[i].addr, ret);
			return ret;
		}
		usleep_range(100, 150);
	}

	return 0;
}

static int y700_write_table(struct y700_sensor *s, const struct y700_reg *regs,
			    unsigned int num)
{
	unsigned int i;
	int ret;

	for (i = 0; i < num; i++) {
		ret = y700_write(s, regs[i].addr, regs[i].val);
		if (ret) {
			dev_err(s->dev, "write 0x%04x failed: %d\n",
				regs[i].addr, ret);
			return ret;
		}
	}

	return 0;
}

static int y700_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct y700_sensor *s = to_y700(sd);
	int ret;

	/* S5K4H7: VIO, VANA, VDIG, assert reset, wait 5 ms, release
	 * reset, wait 10 ms, then MCLK.  OV13B10: assert reset, VANA,
	 * VDIG, VIO, MCLK, then release reset.  All values come from the
	 * stock powerSetting arrays and the local DTBO regulators.
	 */
	if (s->variant->id == Y700_OV13B10) {
		gpiod_set_value_cansleep(s->reset, 1);
		usleep_range(2000, 2500);

		ret = regulator_enable(s->supplies[0].consumer);
		if (ret)
			return ret;
		ret = regulator_enable(s->supplies[1].consumer);
		if (ret)
			goto ov_err_vana;
		ret = regulator_enable(s->supplies[2].consumer);
		if (ret)
			goto ov_err_vdig;
		ret = clk_prepare_enable(s->mclk);
		if (ret)
			goto ov_err_vio;

		/*
		 * The GT9768 VCM shares the I2C bus with the OV13B10.
		 * Enable VAF after MCLK and before releasing reset.
		 */
		if (s->vaf) {
			ret = regulator_enable(s->vaf);
			if (ret)
				goto ov_err_clk;
		}
		usleep_range(10000, 10500);
		gpiod_set_value_cansleep(s->reset, 0);
		usleep_range(2000, 2500);
		return 0;

ov_err_clk:
		clk_disable_unprepare(s->mclk);
ov_err_vio:
		regulator_disable(s->supplies[2].consumer);
ov_err_vdig:
		regulator_disable(s->supplies[1].consumer);
ov_err_vana:
		regulator_disable(s->supplies[0].consumer);
		return ret;
	}

	ret = regulator_enable(s->supplies[2].consumer); /* VIO */
	if (ret)
		return ret;
	ret = regulator_enable(s->supplies[0].consumer); /* VANA */
	if (ret)
		goto sk_err_vio;
	ret = regulator_enable(s->supplies[1].consumer); /* VDIG */
	if (ret)
		goto sk_err_vana;

	gpiod_set_value_cansleep(s->reset, 1);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(s->reset, 0);
	usleep_range(10000, 10500);

	ret = clk_prepare_enable(s->mclk);
	if (ret)
		goto sk_err_vdig;
	usleep_range(10000, 10500);

	return 0;

sk_err_vdig:
	regulator_disable(s->supplies[1].consumer);
sk_err_vana:
	regulator_disable(s->supplies[0].consumer);
sk_err_vio:
	regulator_disable(s->supplies[2].consumer);
	return ret;
}

static int y700_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct y700_sensor *s = to_y700(sd);

	if (s->variant->id == Y700_OV13B10) {
		gpiod_set_value_cansleep(s->reset, 1);
		usleep_range(2000, 2500);
		clk_disable_unprepare(s->mclk);
		if (s->vaf)
			regulator_disable(s->vaf);
		regulator_disable(s->supplies[2].consumer);
		regulator_disable(s->supplies[1].consumer);
		regulator_disable(s->supplies[0].consumer);
	} else {
		clk_disable_unprepare(s->mclk);
		gpiod_set_value_cansleep(s->reset, 1);
		usleep_range(1000, 1500);
		regulator_disable(s->supplies[1].consumer);
		regulator_disable(s->supplies[0].consumer);
		regulator_disable(s->supplies[2].consumer);
	}

	return 0;
}

static int y700_read_chip_id(struct y700_sensor *s, u32 *id)
{
	u8 buf[4] = { 0 };
	int ret;

	ret = y700_read(s, s->variant->chip_id_reg, buf,
			s->variant->chip_id_len);
	if (ret)
		return ret;

	switch (s->variant->chip_id_len) {
	case 2:
		*id = (buf[0] << 8) | buf[1];
		break;
	case 3:
		*id = (buf[0] << 16) | (buf[1] << 8) | buf[2];
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int y700_apply_controls(struct y700_sensor *s)
{
	int ret;

	if (s->variant->id == Y700_S5K4H7) {
		u32 exposure;

		if (!s->exposure)
			return 0;
		exposure = clamp_t(u32, s->exposure->val, 2, 2520);
		/* Stock mode 0 writes 0x0202/0x0203 = 0x0002. */
		if (s->analog_gain) {
			u32 gain = clamp_t(u32, s->analog_gain->val, 0x40, 0x200);

			ret = y700_write(s, 0x0204, gain >> 8);
			if (ret)
				return ret;
			ret = y700_write(s, 0x0205, gain & 0xff);
			if (ret)
				return ret;
		}
		ret = y700_write(s, 0x0202, exposure >> 8);
		if (ret)
			return ret;
		return y700_write(s, 0x0203, exposure & 0xff);
	}

	if (s->exposure) {
		u32 exposure = clamp_t(u32, s->exposure->val, 4, 3180);
		u8 bytes[3] = { exposure >> 16, exposure >> 8, exposure };
		u8 i;

		for (i = 0; i < ARRAY_SIZE(bytes); i++) {
			ret = y700_write(s, 0x3500 + i, bytes[i]);
			if (ret)
				return ret;
		}
	}

	if (s->analog_gain) {
		u32 gain = (u32)s->analog_gain->val << 1;

		ret = y700_write(s, 0x3508, gain >> 8);
		if (ret)
			return ret;
		ret = y700_write(s, 0x3509, gain & 0xff);
		if (ret)
			return ret;
	}

	if (s->variant->id == Y700_OV13B10 && s->focus) {
		u16 dac = clamp_t(u16, s->focus->val, 0, 1023);

		ret = y700_write_addr(s, GT9768_I2C_ADDR, 0x03, dac >> 8);
		if (ret)
			return ret;
		usleep_range(100, 150);
		ret = y700_write_addr(s, GT9768_I2C_ADDR, 0x04, dac & 0xff);
		if (ret)
			return ret;
		usleep_range(100, 150);
	}

	return 0;
}

static int y700_start_streaming(struct y700_sensor *s)
{
	int ret;

	ret = y700_write_table(s, s->variant->init, s->variant->init_num);
	if (ret)
		return ret;
	usleep_range(10000, 10500);

	ret = y700_write_table(s, s->mode->regs, s->mode->num_regs);
	if (ret)
		return ret;
	usleep_range(10000, 10500);

	if (s->variant->id == Y700_OV13B10) {
		ret = y700_vcm_init(s);
		if (ret)
			return ret;
	}

	ret = y700_apply_controls(s);
	if (ret)
		return ret;

	return y700_write(s, Y700_REG_MODE_SELECT, Y700_MODE_STREAMING);
}

static int y700_stop_streaming(struct y700_sensor *s)
{
	return y700_write(s, Y700_REG_MODE_SELECT, Y700_MODE_STANDBY);
}

static int y700_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct y700_sensor *s = to_y700(sd);
	int ret = 0;

	mutex_lock(&s->lock);
	if (enable) {
		ret = pm_runtime_resume_and_get(s->dev);
		if (ret < 0)
			goto out;
		ret = y700_start_streaming(s);
		if (ret)
			pm_runtime_put(s->dev);
	} else {
		y700_stop_streaming(s);
		pm_runtime_put(s->dev);
	}
out:
	mutex_unlock(&s->lock);
	return ret;
}

static int y700_enum_mbus_code(struct v4l2_subdev *sd,
			       struct v4l2_subdev_state *state,
			       struct v4l2_subdev_mbus_code_enum *code)
{
	struct y700_sensor *s = to_y700(sd);

	if (code->index > 0)
		return -EINVAL;
	code->code = s->variant->mbus_code;
	return 0;
}

static int y700_enum_frame_size(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_frame_size_enum *fse)
{
	struct y700_sensor *s = to_y700(sd);

	if (fse->index > 0 || fse->code != s->variant->mbus_code)
		return -EINVAL;
	fse->min_width = s->mode->width;
	fse->max_width = s->mode->width;
	fse->min_height = s->mode->height;
	fse->max_height = s->mode->height;
	return 0;
}

static void y700_fill_format(struct y700_sensor *s, struct v4l2_mbus_framefmt *fmt)
{
	memset(fmt, 0, sizeof(*fmt));
	fmt->width = s->mode->width;
	fmt->height = s->mode->height;
	fmt->code = s->variant->mbus_code;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_DEFAULT;
	fmt->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

static int y700_get_fmt(struct v4l2_subdev *sd,
			struct v4l2_subdev_state *state,
			struct v4l2_subdev_format *fmt)
{
	struct y700_sensor *s = to_y700(sd);
	struct v4l2_mbus_framefmt *mf;

	mutex_lock(&s->lock);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		mf = v4l2_subdev_state_get_format(state, fmt->pad);
		if (mf && mf->width)
			fmt->format = *mf;
		else
			y700_fill_format(s, &fmt->format);
	} else {
		y700_fill_format(s, &fmt->format);
	}
	mutex_unlock(&s->lock);
	return 0;
}

static int y700_set_fmt(struct v4l2_subdev *sd,
			struct v4l2_subdev_state *state,
			struct v4l2_subdev_format *fmt)
{
	struct y700_sensor *s = to_y700(sd);
	struct v4l2_mbus_framefmt *mf;

	mutex_lock(&s->lock);
	y700_fill_format(s, &fmt->format);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		mf = v4l2_subdev_state_get_format(state, fmt->pad);
		if (mf)
			*mf = fmt->format;
	}
	mutex_unlock(&s->lock);
	return 0;
}

static void y700_fill_selection(struct y700_sensor *s, struct v4l2_rect *r)
{
	r->left = 0;
	r->top = 0;
	r->width = s->mode->width;
	r->height = s->mode->height;
}

static int y700_get_selection(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state,
			      struct v4l2_subdev_selection *sel)
{
	struct y700_sensor *s = to_y700(sd);

	if (sel->pad != 0)
		return -EINVAL;

	mutex_lock(&s->lock);
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		y700_fill_selection(s, &sel->r);
		break;
	default:
		mutex_unlock(&s->lock);
		return -EINVAL;
	}
	mutex_unlock(&s->lock);
	return 0;
}

static int y700_set_selection(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state,
			      struct v4l2_subdev_selection *sel)
{
	struct y700_sensor *s = to_y700(sd);

	if (sel->pad != 0 || sel->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;
	if (sel->r.left != 0 || sel->r.top != 0 ||
	    sel->r.width != s->mode->width || sel->r.height != s->mode->height)
		return -EINVAL;
	y700_fill_selection(s, &sel->r);
	return 0;
}

static int y700_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct y700_sensor *s = to_y700(sd);
	struct v4l2_mbus_framefmt *try_fmt;

	mutex_lock(&s->lock);
	try_fmt = v4l2_subdev_state_get_format(fh->state, 0);
	if (try_fmt)
		y700_fill_format(s, try_fmt);
	mutex_unlock(&s->lock);
	return 0;
}

static const struct v4l2_subdev_video_ops y700_video_ops = {
	.s_stream = y700_set_stream,
};

static const struct v4l2_subdev_pad_ops y700_pad_ops = {
	.enum_mbus_code = y700_enum_mbus_code,
	.enum_frame_size = y700_enum_frame_size,
	.get_fmt = y700_get_fmt,
	.set_fmt = y700_set_fmt,
	.get_selection = y700_get_selection,
	.set_selection = y700_set_selection,
};

static const struct v4l2_subdev_ops y700_subdev_ops = {
	.video = &y700_video_ops,
	.pad = &y700_pad_ops,
};

static const struct v4l2_subdev_internal_ops y700_internal_ops = {
	.open = y700_open,
};

static int y700_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct y700_sensor *s = container_of(ctrl->handler, struct y700_sensor,
					     ctrl_handler);
	int ret;

	if (pm_runtime_get_if_in_use(s->dev) <= 0)
		return 0;
	ret = y700_apply_controls(s);
	pm_runtime_put(s->dev);
	return ret;
}

static const struct v4l2_ctrl_ops y700_ctrl_ops = {
	.s_ctrl = y700_s_ctrl,
};

static int y700_init_controls(struct y700_sensor *s)
{
	struct v4l2_ctrl_handler *hdl = &s->ctrl_handler;
	int ret;

	s->link_freq_menu[0] = s->mode->link_freq;

	v4l2_ctrl_handler_init(hdl, 7);
	s->link_freq = v4l2_ctrl_new_int_menu(hdl, &y700_ctrl_ops,
					      V4L2_CID_LINK_FREQ, 0, 0,
					      s->link_freq_menu);
	if (s->link_freq)
		s->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	s->pixel_rate = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops,
					  V4L2_CID_PIXEL_RATE,
					  0, INT_MAX, 1, s->mode->pixel_rate);
	if (s->pixel_rate)
		s->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	s->hblank = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops, V4L2_CID_HBLANK,
				      s->mode->hblank, s->mode->hblank, 1,
				      s->mode->hblank);
	if (s->hblank)
		s->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	s->vblank = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops, V4L2_CID_VBLANK,
				      s->mode->vblank, s->mode->vblank, 1,
				      s->mode->vblank);
	if (s->vblank)
		s->vblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	if (s->variant->id == Y700_S5K4H7) {
		s->analog_gain = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops,
						   V4L2_CID_ANALOGUE_GAIN,
						   0x40, 0x200, 1, 0x100);
		s->exposure = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops,
						V4L2_CID_EXPOSURE,
						2, 2520, 1, 2);
	} else {
		s->exposure = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops,
						V4L2_CID_EXPOSURE,
						4, 3180, 1, 3088);
		s->analog_gain = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops,
						   V4L2_CID_ANALOGUE_GAIN,
						   0x80, 0x7c0, 1, 0x3e0);
		s->focus = v4l2_ctrl_new_std(hdl, &y700_ctrl_ops,
					     V4L2_CID_FOCUS_ABSOLUTE,
					     0, 1023, 1, 0x200);
	}

	ret = hdl->error;
	if (ret)
		v4l2_ctrl_handler_free(hdl);
	return ret;
}

static int y700_check_hwcfg(struct y700_sensor *s)
{
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *ep;
	unsigned int i;
	int ret = 0;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(s->dev), NULL);
	if (!ep)
		return -EPROBE_DEFER;

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != Y700_DATA_LANES) {
		dev_err(s->dev, "expected %u CSI lanes, got %u\n",
			Y700_DATA_LANES, bus_cfg.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto out_free;
	}

	for (i = 0; i < bus_cfg.nr_of_link_frequencies; i++) {
		if (bus_cfg.link_frequencies[i] == s->mode->link_freq)
			break;
	}
	if (!bus_cfg.nr_of_link_frequencies ||
	    i == bus_cfg.nr_of_link_frequencies) {
		dev_err(s->dev, "link frequency %llu is not described\n",
			s->mode->link_freq);
		ret = -EINVAL;
	}

out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int y700_get_resources(struct y700_sensor *s)
{
	static const char * const supply_names[] = {
		"avdd", "dvdd", "dovdd",
	};
	unsigned int i;
	unsigned long rate;
	int ret;

	s->mclk = devm_v4l2_sensor_clk_get(s->dev, NULL);
	if (IS_ERR(s->mclk))
		return dev_err_probe(s->dev, PTR_ERR(s->mclk),
				     "failed to get MCLK\n");

	rate = clk_get_rate(s->mclk);
	if (rate != Y700_MCLK_HZ)
		return dev_err_probe(s->dev, -EINVAL,
				     "MCLK is %lu Hz, expected %u Hz\n",
				     rate, Y700_MCLK_HZ);

	s->reset = devm_gpiod_get_optional(s->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(s->reset))
		return dev_err_probe(s->dev, PTR_ERR(s->reset),
				     "failed to get reset GPIO\n");
	if (!s->reset)
		return dev_err_probe(s->dev, -EINVAL, "missing reset GPIO\n");

	for (i = 0; i < ARRAY_SIZE(s->supplies); i++)
		s->supplies[i].supply = supply_names[i];
	ret = devm_regulator_bulk_get(s->dev, ARRAY_SIZE(s->supplies),
				      s->supplies);
	if (ret)
		return dev_err_probe(s->dev, ret, "failed to get regulators\n");

	if (s->variant->id == Y700_OV13B10) {
		s->vaf = devm_regulator_get(s->dev, "vaf");
		if (IS_ERR(s->vaf))
			return dev_err_probe(s->dev, PTR_ERR(s->vaf),
					     "failed to get VAF regulator\n");
	}

	return 0;
}

static int y700_identify(struct y700_sensor *s, bool at_probe)
{
	u32 id = 0;
	int ret;

	ret = y700_read_chip_id(s, &id);
	if (ret) {
		dev_err(s->dev, "%s: chip ID read failed: %d\n",
			s->variant->name, ret);
		return ret;
	}

	dev_info(s->dev, "%s chip ID 0x%06x\n", s->variant->name, id);
	if (s->variant->check_chip_id && id != s->variant->chip_id) {
		dev_err(s->dev, "%s: unexpected chip ID 0x%06x (expected 0x%06x)\n",
			s->variant->name, id, s->variant->chip_id);
		return -ENODEV;
	}

	/* The S5K4H7 module carries two stock values at register 0x0000
	 * (0x12 and 0x48) which are not treated as a validated ID yet.
	 */
	if (at_probe && !s->variant->check_chip_id)
		dev_info(s->dev, "%s: probe ID recorded for bring-up\n",
			 s->variant->name);
	return 0;
}

static int y700_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct y700_sensor *s;
	struct v4l2_ctrl_handler *hdl;
	bool powered = false;
	bool ctrl_ready = false;
	bool pads_ready = false;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	s->dev = dev;
	s->client = client;
	s->variant = device_get_match_data(dev);
	if (!s->variant)
		return -EINVAL;
	s->mode = s->variant->mode;
	mutex_init(&s->lock);

	ret = y700_check_hwcfg(s);
	if (ret) {
		dev_err(dev, "hardware configuration check failed: %d\n", ret);
		return ret;
	}

	v4l2_i2c_subdev_init(&s->sd, client, &y700_subdev_ops);
	hdl = &s->ctrl_handler;
	s->sd.ctrl_handler = hdl;

	ret = y700_get_resources(s);
	if (ret)
		goto err_handler;

	/* No power is applied on OF systems before a stream is requested,
	 * except for the bounded identity check below.
	 */
	ret = y700_power_on(dev);
	if (ret) {
		dev_err(dev, "failed to power on: %d\n", ret);
		goto err_handler;
	}
	powered = true;
	ret = y700_identify(s, true);
	y700_power_off(dev);
	powered = false;
	if (ret)
		goto err_handler;

	ret = y700_init_controls(s);
	if (ret)
		goto err_handler;
	ctrl_ready = true;
	s->sd.ctrl_handler = hdl;

	s->sd.internal_ops = &y700_internal_ops;
	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad);
	if (ret)
		goto err_controls;
	pads_ready = true;

	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev(&s->sd);
	if (ret)
		goto err_runtime;

	dev_info(dev, "registered %s (%ux%u@%llu link)", s->variant->name,
		 s->mode->width, s->mode->height, s->mode->link_freq);
	return 0;

err_runtime:
	pm_runtime_disable(dev);
err_controls:
	if (ctrl_ready)
		v4l2_ctrl_handler_free(&s->ctrl_handler);
err_handler:
	if (pads_ready)
		media_entity_cleanup(&s->sd.entity);
	if (powered)
		y700_power_off(dev);
	return ret;
}

static void y700_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct y700_sensor *s = to_y700(sd);

	v4l2_async_unregister_subdev(sd);
	pm_runtime_disable(s->dev);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&s->ctrl_handler);
}

static int y700_suspend(struct device *dev)
{
	return y700_power_off(dev);
}

static int y700_resume(struct device *dev)
{
	return y700_power_on(dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(y700_pm_ops, y700_suspend, y700_resume, NULL);

static const struct of_device_id y700_of_match[] = {
	{ .compatible = "samsung,s5k4h7", .data = &y700_variants[Y700_S5K4H7] },
	{ .compatible = "ovti,ov13b10", .data = &y700_variants[Y700_OV13B10] },
	{ }
};
MODULE_DEVICE_TABLE(of, y700_of_match);

static struct i2c_driver y700_camera_driver = {
	.driver = {
		.name = "y700-camera",
		.pm = pm_ptr(&y700_pm_ops),
		.of_match_table = y700_of_match,
	},
	.probe = y700_probe,
	.remove = y700_remove,
};

module_i2c_driver(y700_camera_driver);

MODULE_AUTHOR("Y700 mainline port");
MODULE_DESCRIPTION("Lenovo Y700 (TB-9707F) S5K4H7 and OV13B10 camera sensors");
MODULE_LICENSE("GPL");
