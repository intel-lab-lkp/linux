// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2022-2026 Intel Corporation.

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/units.h>

#include <media/mipi-csi2.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define to_isx031(_sd)	container_of(_sd, struct isx031, sd)

#define ISX031_OTP_TYPE_NAME		CCI_REG16_LE(0x7E8A)
#define ISX031_OTP_TYPE_NAME_MASK	0x0FFF
#define ISX031_OTP_MODULE_ID_L		0x031

#define ISX031_REG_MODE_SET_F		CCI_REG8(0x8A01)
#define ISX031_MODE_STANDBY		0x00
#define ISX031_MODE_STREAMING		0x80

#define ISX031_REG_SENSOR_STATE		CCI_REG8(0x6005)
#define ISX031_STATE_STREAMING		0x05
#define ISX031_STATE_STARTUP		0x02

#define ISX031_REG_MODE_SET_F_LOCK	CCI_REG8(0xBEF0)
#define ISX031_MODE_UNLOCK		0x53

#define ISX031_REG_MODE_SELECT		CCI_REG8(0x8A00)
#define ISX031_MODE_4LANES_30FPS	0x17

#define ISX031_NUM_LANES		4

#define ISX031_PIXEL_ARRAY_WIDTH	1920
#define ISX031_PIXEL_ARRAY_HEIGHT	1536
#define ISX031_MIN_WIDTH		64
#define ISX031_MIN_HEIGHT		64

#define ISX031_MBUS_CODE		MEDIA_BUS_FMT_UYVY8_1X16
#define ISX031_FPS			30

/* Crop sizes and offsets must be multiples of two */
#define ISX031_REG_DCROP_ON		CCI_REG8(0x8AA8)
#define ISX031_REG_DCROP_HSIZE		CCI_REG16_LE(0x8AAA)
#define ISX031_REG_DCROP_HOFFSET	CCI_REG16_LE(0x8AAC)
#define ISX031_REG_DCROP_VSIZE		CCI_REG16_LE(0x8AAE)
#define ISX031_REG_DCROP_VOFFSET	CCI_REG16_LE(0x8AB0)
#define ISX031_REG_DCROP_DATA_SEL	CCI_REG8(0x8ADA)
#define ISX031_DCROP_DATA_SEL		0x03

/* Compared against the DCROP_* registers by the Application Lock function */
#define ISX031_REG_DCROP_ON_APL		CCI_REG8(0xBF04)
#define ISX031_REG_DCROP_HSIZE_APL	CCI_REG16_LE(0xBF06)
#define ISX031_REG_DCROP_HOFFSET_APL	CCI_REG16_LE(0xBF08)
#define ISX031_REG_DCROP_VSIZE_APL	CCI_REG16_LE(0xBF0A)
#define ISX031_REG_DCROP_VOFFSET_APL	CCI_REG16_LE(0xBF0C)

#define ISX031_REG_AEMODE		CCI_REG8(0xABC0)
#define ISX031_AEMODE_AUTO		0x00
#define ISX031_AEMODE_FULL_ME		0x03
#define ISX031_REG_FME_SHTVAL		CCI_REG32_LE(0xABEC)
#define ISX031_REG_FME_SHTVAL_UNIT	CCI_REG8(0xABF0)
#define ISX031_REG_FME_SHTVAL_S1	CCI_REG32_LE(0xABF4)
#define ISX031_REG_FME_SHTVAL_S1_UNIT	CCI_REG8(0xABF8)
#define ISX031_FME_SHTVAL_UNIT_USEC	0x03

/* Exposure time applied by the sensor in either AE mode, in 100 us units */
#define ISX031_REG_SHT_TIME_SP1		CCI_REG16_LE(0x61A2)
#define ISX031_SHT_TIME_SP1_UNIT_USEC	100

#define ISX031_INCK_FREQ		(24 * HZ_PER_MHZ)

#define ISX031_READ_REG_RETRY_TIMEOUT	50
#define ISX031_REG_SLEEP_50MS		50

/*
 * Exposure is in microseconds. Full manual exposure (Full ME, AEMODE=3) is
 * limited to one frame period so it does not lower the frame rate.
 */
#define ISX031_EXPOSURE_MIN		1200
#define ISX031_EXPOSURE_MAX		(USEC_PER_SEC / ISX031_FPS)
#define ISX031_EXPOSURE_STEP		1
#define ISX031_EXPOSURE_DEF		ISX031_EXPOSURE_MIN

struct isx031 {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *ctrl_exposure_auto;
	struct v4l2_ctrl *ctrl_exposure;

	struct device *dev;
	struct regmap *regmap;

	struct gpio_desc *reset_gpio;
	struct gpio_desc *fsin_gpio;
	struct media_pad pad;
};

static const s64 isx031_link_frequencies[] = {
	288 * HZ_PER_MHZ,	/* 576 Mbps/lane DDR */
};

static const struct cci_reg_sequence isx031_init_reg[] = {
	{CCI_REG8(0xFFFF), 0x00}, /* Select mode */
	{CCI_REG8(0x0171), 0x00}, /* Close F_EBD */
	{CCI_REG8(0x0172), 0x00}, /* Close R_EBD */
	{CCI_REG8(0xBF14), 0x00}, /* SG_MODE_APL */
	{CCI_REG8(0x8AF0), 0x00}, /* Internal sync */
};

static int isx031_set_crop(struct isx031 *isx031, const struct v4l2_rect *crop)
{
	struct regmap *regmap = isx031->regmap;
	int ret = 0;

	cci_write(regmap, ISX031_REG_DCROP_ON, 1, &ret);
	cci_write(regmap, ISX031_REG_DCROP_HSIZE, crop->width, &ret);
	cci_write(regmap, ISX031_REG_DCROP_HOFFSET, crop->left, &ret);
	cci_write(regmap, ISX031_REG_DCROP_VSIZE, crop->height, &ret);
	cci_write(regmap, ISX031_REG_DCROP_VOFFSET, crop->top, &ret);
	cci_write(regmap, ISX031_REG_DCROP_DATA_SEL, ISX031_DCROP_DATA_SEL,
		  &ret);
	cci_write(regmap, ISX031_REG_DCROP_ON_APL, 1, &ret);
	cci_write(regmap, ISX031_REG_DCROP_HSIZE_APL, crop->width, &ret);
	cci_write(regmap, ISX031_REG_DCROP_HOFFSET_APL, crop->left, &ret);
	cci_write(regmap, ISX031_REG_DCROP_VSIZE_APL, crop->height, &ret);
	cci_write(regmap, ISX031_REG_DCROP_VOFFSET_APL, crop->top, &ret);

	return ret;
}

static int isx031_wait_state(struct isx031 *isx031, u32 state)
{
	u64 val = 0;
	int read_ret;
	int ret;

	/*
	 * read_poll_timeout() retries the read itself; the register value has
	 * to be checked here so that a refused transition is reported.
	 */
	ret = read_poll_timeout(cci_read, read_ret,
				!read_ret && val == state,
				10 * USEC_PER_MSEC,
				ISX031_READ_REG_RETRY_TIMEOUT * 10 * USEC_PER_MSEC,
				false, isx031->regmap,
				ISX031_REG_SENSOR_STATE, &val, NULL);
	/* The state register can lag the actual transition, so only warn */
	if (ret)
		dev_warn(isx031->dev,
			 "Sensor state 0x%02llx, expected 0x%02x, continuing\n",
			 val, state);

	return 0;
}

static int isx031_mode_transit(struct isx031 *isx031, int state)
{
	struct device *dev = isx031->dev;
	int ret;
	u32 mode;

	if (state == ISX031_STATE_STARTUP)
		mode = ISX031_MODE_STANDBY;
	else if (state == ISX031_STATE_STREAMING)
		mode = ISX031_MODE_STREAMING;
	else
		return -EINVAL;

	ret = cci_write(isx031->regmap, ISX031_REG_MODE_SELECT,
			ISX031_MODE_4LANES_30FPS, NULL);
	if (ret) {
		dev_err(dev, "Failed to set drive mode\n");
		return ret;
	}

	ret = cci_write(isx031->regmap, ISX031_REG_MODE_SET_F_LOCK,
			ISX031_MODE_UNLOCK, NULL);
	if (ret) {
		dev_err(dev, "Failed to unlock mode\n");
		return ret;
	}

	ret = cci_write(isx031->regmap, ISX031_REG_MODE_SET_F, mode, NULL);
	if (ret) {
		dev_err(dev, "Failed to set mode 0x%x\n", mode);
		return ret;
	}

	return isx031_wait_state(isx031, state);
}

static int isx031_identify_module(struct isx031 *isx031)
{
	struct device *dev = isx031->dev;
	u64 name = 0;
	int read_ret;
	int ret;

	/* After reset the sensor first NAKs, then reads 0xffff until OTP is loaded */
	ret = read_poll_timeout(cci_read, read_ret,
				!read_ret && (name & ISX031_OTP_TYPE_NAME_MASK) ==
					     ISX031_OTP_MODULE_ID_L,
				10 * USEC_PER_MSEC,
				ISX031_READ_REG_RETRY_TIMEOUT * 10 * USEC_PER_MSEC,
				false, isx031->regmap, ISX031_OTP_TYPE_NAME,
				&name, NULL);
	if (read_ret) {
		dev_err(dev, "Failed to read OTP type name register\n");
		return read_ret;
	}
	if (ret) {
		dev_err(dev,
			"Invalid module ID: expected 0x%04x, got 0x%04llx\n",
			ISX031_OTP_MODULE_ID_L,
			name & ISX031_OTP_TYPE_NAME_MASK);
		return -ENODEV;
	}

	return 0;
}

static void isx031_update_pad_format(struct v4l2_mbus_framefmt *fmt,
				     u32 width, u32 height)
{
	fmt->width = width;
	fmt->height = height;
	fmt->code = ISX031_MBUS_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_SRGB;
	fmt->ycbcr_enc = V4L2_MAP_YCBCR_ENC_DEFAULT(V4L2_COLORSPACE_SRGB);
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_MAP_XFER_FUNC_DEFAULT(V4L2_COLORSPACE_SRGB);
}

static int isx031_parse_endpoint(struct device *dev)
{
	struct fwnode_handle *endpoint;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	unsigned long link_freq_bitmap;
	int ret;

	endpoint =
		fwnode_graph_get_endpoint_by_id(dev_fwnode(dev),
						0, 0,
						FWNODE_GRAPH_ENDPOINT_NEXT);
	if (!endpoint)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "waiting for fwnode graph endpoint\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus_cfg);
	fwnode_handle_put(endpoint);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to parse endpoint node\n");

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != ISX031_NUM_LANES) {
		dev_err(dev, "Only %u data lanes are supported\n",
			ISX031_NUM_LANES);
		ret = -EINVAL;
		goto out_err;
	}

	ret = v4l2_link_freq_to_bitmap(dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       isx031_link_frequencies,
				       ARRAY_SIZE(isx031_link_frequencies),
				       &link_freq_bitmap);

out_err:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int isx031_enable_streams(struct v4l2_subdev *subdev,
				 struct v4l2_subdev_state *state,
				 u32 pad, u64 streams_mask)
{
	struct isx031 *isx031 = to_isx031(subdev);
	struct device *dev = isx031->dev;
	const struct v4l2_rect *crop = v4l2_subdev_state_get_crop(state, 0);
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;

	/* Mode registers must be reprogrammed in standby */
	cci_write(isx031->regmap, ISX031_REG_MODE_SET_F_LOCK,
		  ISX031_MODE_UNLOCK, &ret);
	cci_write(isx031->regmap, ISX031_REG_MODE_SET_F,
		  ISX031_MODE_STANDBY, &ret);
	if (ret) {
		dev_err(dev, "Failed to enter standby: %d\n", ret);
		goto err_put;
	}
	msleep(ISX031_REG_SLEEP_50MS);

	ret = isx031_set_crop(isx031, crop);
	if (ret) {
		dev_err(dev, "Failed to set crop: %d\n", ret);
		goto err_put;
	}

	ret = isx031_mode_transit(isx031, ISX031_STATE_STREAMING);
	if (ret) {
		dev_err(dev, "Failed to start streaming: %d\n", ret);
		goto err_stop;
	}

	cci_write(isx031->regmap, ISX031_REG_FME_SHTVAL_UNIT,
		  ISX031_FME_SHTVAL_UNIT_USEC, &ret);
	cci_write(isx031->regmap, ISX031_REG_FME_SHTVAL_S1_UNIT,
		  ISX031_FME_SHTVAL_UNIT_USEC, &ret);
	if (ret) {
		dev_err(dev, "Failed to set exposure unit: %d\n", ret);
		goto err_stop;
	}

	/*
	 * The STREAMING transition resets the AE registers, so re-apply the
	 * cached control values once the sensor runs. This runs with the state
	 * lock held, which v4l2_subdev_enable_streams() also uses as the
	 * control handler lock, as required by __v4l2_ctrl_handler_setup().
	 */
	ret = __v4l2_ctrl_handler_setup(&isx031->ctrls);
	if (ret) {
		dev_err(dev, "Failed to apply controls, stopping stream: %d\n",
			ret);
		goto err_stop;
	}

	/* AEMODE must not be changed while streaming */
	__v4l2_ctrl_grab(isx031->ctrl_exposure_auto, true);

	return 0;

err_stop:
	isx031_mode_transit(isx031, ISX031_STATE_STARTUP);
err_put:
	pm_runtime_put_autosuspend(dev);

	return ret;
}

static int isx031_disable_streams(struct v4l2_subdev *subdev,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 streams_mask)
{
	struct isx031 *isx031 = to_isx031(subdev);
	int ret;

	__v4l2_ctrl_grab(isx031->ctrl_exposure_auto, false);

	ret = isx031_mode_transit(isx031, ISX031_STATE_STARTUP);
	if (ret)
		dev_err(isx031->dev, "Failed to stop streaming: %d\n", ret);

	pm_runtime_put_autosuspend(isx031->dev);

	return 0;
}

static void isx031_power_off(struct isx031 *isx031)
{
	/* Without a reset line, standby is the only way to stop the sensor */
	if (!isx031->reset_gpio)
		isx031_mode_transit(isx031, ISX031_STATE_STARTUP);

	/* Active low gpio reset, set 1 to power off sensor */
	gpiod_set_value_cansleep(isx031->reset_gpio, 1);
}

static int isx031_power_on(struct isx031 *isx031)
{
	u64 val = 0;
	int read_ret;
	int ret;

	/* Active low gpio reset */
	gpiod_set_value_cansleep(isx031->reset_gpio, 0);

	/* S4 clears the GPIO bias/config, so re-set fsin direction and level */
	gpiod_direction_output(isx031->fsin_gpio, 0);

	/* Without a reset line the sensor was never reset, so has nothing to boot */
	if (!isx031->reset_gpio)
		return 0;

	/* After reset the sensor first NAKs, then reads 0xffff until OTP is loaded */
	ret = read_poll_timeout(cci_read, read_ret,
				!read_ret && val != 0xffff,
				10 * USEC_PER_MSEC,
				ISX031_READ_REG_RETRY_TIMEOUT * 10 * USEC_PER_MSEC,
				false, isx031->regmap,
				ISX031_OTP_TYPE_NAME, &val, NULL);
	if (ret)
		dev_err(isx031->dev, "Sensor did not boot: OTP 0x%04llx\n", val);

	return ret;
}

static int isx031_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);

	isx031_power_off(to_isx031(sd));

	return 0;
}

static int isx031_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct isx031 *isx031 = to_isx031(sd);
	int ret;

	ret = isx031_power_on(isx031);
	if (ret)
		return ret;

	return cci_multi_reg_write(isx031->regmap, isx031_init_reg,
				   ARRAY_SIZE(isx031_init_reg), NULL);
}

static int isx031_get_frame_desc(struct v4l2_subdev *sd,
				 unsigned int pad,
				 struct v4l2_mbus_frame_desc *desc)
{
	desc->type = V4L2_MBUS_FRAME_DESC_TYPE_CSI2;
	desc->num_entries = 1;
	desc->entry[0].pixelcode = ISX031_MBUS_CODE;
	desc->entry[0].stream = 0;
	desc->entry[0].bus.csi2.vc = 0;
	desc->entry[0].bus.csi2.dt = MIPI_CSI2_DT_YUV422_8B;
	return 0;
}

/* The output is the crop rectangle unscaled; the sensor has no scaler */
static void isx031_update_crop(struct v4l2_subdev_state *sd_state, u32 pad,
			       const struct v4l2_rect *crop)
{
	*v4l2_subdev_state_get_crop(sd_state, pad) = *crop;
	isx031_update_pad_format(v4l2_subdev_state_get_format(sd_state, pad),
				 crop->width, crop->height);
}

static int isx031_set_format(struct v4l2_subdev *sd,
			     const struct v4l2_subdev_client_info *ci,
			     struct v4l2_subdev_state *sd_state,
			     struct v4l2_subdev_format *fmt)
{
	struct v4l2_rect crop;

	/* The sensor keeps the old crop until the next stream start. */
	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE &&
	    media_entity_is_streaming(&sd->entity))
		return -EBUSY;

	crop.width = clamp_t(u32, round_down(fmt->format.width, 2),
			     ISX031_MIN_WIDTH, ISX031_PIXEL_ARRAY_WIDTH);
	crop.height = clamp_t(u32, round_down(fmt->format.height, 2),
			      ISX031_MIN_HEIGHT, ISX031_PIXEL_ARRAY_HEIGHT);
	crop.left = round_down((ISX031_PIXEL_ARRAY_WIDTH - crop.width) / 2, 2);
	crop.top = round_down((ISX031_PIXEL_ARRAY_HEIGHT - crop.height) / 2, 2);

	isx031_update_crop(sd_state, fmt->pad, &crop);
	fmt->format = *v4l2_subdev_state_get_format(sd_state, fmt->pad);

	return 0;
}

static int isx031_get_selection(struct v4l2_subdev *sd,
				const struct v4l2_subdev_client_info *ci,
				struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = *v4l2_subdev_state_get_crop(sd_state, sel->pad);
		return 0;
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = ISX031_PIXEL_ARRAY_WIDTH;
		sel->r.height = ISX031_PIXEL_ARRAY_HEIGHT;
		return 0;
	default:
		return -EINVAL;
	}
}

static int isx031_set_selection(struct v4l2_subdev *sd,
				const struct v4l2_subdev_client_info *ci,
				struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_selection *sel)
{
	struct v4l2_rect crop;

	if (sel->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;

	if (sel->which == V4L2_SUBDEV_FORMAT_ACTIVE &&
	    media_entity_is_streaming(&sd->entity))
		return -EBUSY;

	crop.width = clamp_t(u32, round_down(sel->r.width, 2),
			     ISX031_MIN_WIDTH, ISX031_PIXEL_ARRAY_WIDTH);
	crop.height = clamp_t(u32, round_down(sel->r.height, 2),
			      ISX031_MIN_HEIGHT, ISX031_PIXEL_ARRAY_HEIGHT);
	crop.left = clamp_t(s32, round_down(sel->r.left, 2), 0,
			    ISX031_PIXEL_ARRAY_WIDTH - crop.width);
	crop.top = clamp_t(s32, round_down(sel->r.top, 2), 0,
			   ISX031_PIXEL_ARRAY_HEIGHT - crop.height);

	isx031_update_crop(sd_state, sel->pad, &crop);
	sel->r = crop;

	return 0;
}

static int isx031_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state)
{
	struct v4l2_fract *interval = v4l2_subdev_state_get_interval(sd_state, 0);
	const struct v4l2_rect crop = {
		.width = ISX031_PIXEL_ARRAY_WIDTH,
		.height = ISX031_PIXEL_ARRAY_HEIGHT,
	};

	isx031_update_crop(sd_state, 0, &crop);
	interval->numerator = 1;
	interval->denominator = ISX031_FPS;

	return 0;
}

static int isx031_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = ISX031_MBUS_CODE;

	return 0;
}

static int isx031_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0 || fse->code != ISX031_MBUS_CODE)
		return -EINVAL;

	fse->min_width = ISX031_MIN_WIDTH;
	fse->max_width = ISX031_PIXEL_ARRAY_WIDTH;
	fse->min_height = ISX031_MIN_HEIGHT;
	fse->max_height = ISX031_PIXEL_ARRAY_HEIGHT;

	return 0;
}

static int isx031_enum_frame_interval(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *sd_state,
				      struct v4l2_subdev_frame_interval_enum *fie)
{
	if (fie->index > 0 || fie->code != ISX031_MBUS_CODE ||
	    fie->width < ISX031_MIN_WIDTH ||
	    fie->width > ISX031_PIXEL_ARRAY_WIDTH ||
	    fie->height < ISX031_MIN_HEIGHT ||
	    fie->height > ISX031_PIXEL_ARRAY_HEIGHT)
		return -EINVAL;

	fie->interval.numerator = 1;
	fie->interval.denominator = ISX031_FPS;

	return 0;
}

/* The frame rate is fixed regardless of the crop */
static int isx031_set_frame_interval(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *sd_state,
				     struct v4l2_subdev_frame_interval *fi)
{
	fi->interval = *v4l2_subdev_state_get_interval(sd_state, fi->pad);

	return 0;
}

static const struct v4l2_subdev_video_ops isx031_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops isx031_pad_ops = {
	.set_fmt = isx031_set_format,
	.get_fmt = v4l2_subdev_get_fmt,
	.get_selection = isx031_get_selection,
	.set_selection = isx031_set_selection,
	.get_frame_desc = isx031_get_frame_desc,
	.enable_streams = isx031_enable_streams,
	.disable_streams = isx031_disable_streams,
	.enum_mbus_code = isx031_enum_mbus_code,
	.enum_frame_size = isx031_enum_frame_size,
	.enum_frame_interval = isx031_enum_frame_interval,
	.get_frame_interval = v4l2_subdev_get_frame_interval,
	.set_frame_interval = isx031_set_frame_interval,
};

static const struct v4l2_subdev_ops isx031_subdev_ops = {
	.video = &isx031_video_ops,
	.pad = &isx031_pad_ops,
};

static const struct v4l2_subdev_internal_ops isx031_internal_ops = {
	.init_state = isx031_init_state,
};

static int isx031_set_exposure_value(struct isx031 *isx031, u32 val)
{
	int ret = 0;

	cci_write(isx031->regmap, ISX031_REG_FME_SHTVAL, val, &ret);
	cci_write(isx031->regmap, ISX031_REG_FME_SHTVAL_S1, val, &ret);

	return ret;
}

static int isx031_apply_ctrls(struct isx031 *isx031)
{
	struct device *dev = isx031->dev;
	bool manual = isx031->ctrl_exposure_auto->val == V4L2_EXPOSURE_MANUAL;
	u32 val;
	int ret = 0;

	val = manual ? ISX031_AEMODE_FULL_ME : ISX031_AEMODE_AUTO;

	cci_write(isx031->regmap, ISX031_REG_AEMODE, val, &ret);
	if (ret) {
		dev_err(dev, "Failed to write AEMODE=0x%02x: %d\n", val, ret);
		return ret;
	}

	if (manual)
		return isx031_set_exposure_value(isx031,
						 isx031->ctrl_exposure->val);

	return 0;
}

static int isx031_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct isx031 *isx031 = container_of(ctrl->handler,
					     struct isx031, ctrls);
	struct device *dev = isx031->dev;
	int ret;

	/* Cached values are applied by __v4l2_ctrl_handler_setup() at stream start */
	ret = pm_runtime_get_if_in_use(dev);
	if (ret <= 0)
		return 0;

	ret = isx031_apply_ctrls(isx031);

	pm_runtime_put_autosuspend(dev);

	return ret;
}

static int isx031_get_ctrl(struct v4l2_ctrl *ctrl)
{
	struct isx031 *isx031 = container_of(ctrl->handler,
					     struct isx031, ctrls);
	struct device *dev = isx031->dev;
	struct v4l2_ctrl *exposure;
	u64 val;
	int ret;

	/* If not powered up, the framework falls back to cur.val */
	ret = pm_runtime_get_if_in_use(dev);
	if (ret <= 0)
		return 0;

	/*
	 * FME_SHTVAL only applies in Full ME mode and keeps the last manual
	 * value under AE, so report the exposure the sensor actually applies.
	 * This is called on the cluster master, so update the exposure control.
	 */
	ret = cci_read(isx031->regmap, ISX031_REG_SHT_TIME_SP1, &val, NULL);
	if (ret) {
		dev_err(dev, "Failed to read SHT_TIME_SP1: %d\n", ret);
		goto out;
	}
	exposure = isx031->ctrl_exposure;
	exposure->val = clamp_t(s64, val * ISX031_SHT_TIME_SP1_UNIT_USEC,
				exposure->minimum, exposure->maximum);

out:
	pm_runtime_put_autosuspend(dev);

	return ret;
}

static const struct v4l2_ctrl_ops isx031_ctrl_ops = {
	.s_ctrl = isx031_set_ctrl,
	.g_volatile_ctrl = isx031_get_ctrl,
};

static int isx031_ctrls_init(struct isx031 *sensor)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl_handler *hdl = &sensor->ctrls;
	int ret;

	ret = v4l2_fwnode_device_parse(sensor->dev, &props);
	if (ret)
		return ret;

	v4l2_ctrl_handler_init(hdl, 5);

	/* There's a need to set the link frequency because IPU6 dictates it. */
	link_freq = v4l2_ctrl_new_int_menu(hdl, &isx031_ctrl_ops,
					   V4L2_CID_LINK_FREQ,
					   ARRAY_SIZE(isx031_link_frequencies) - 1, 0,
					   isx031_link_frequencies);

	sensor->ctrl_exposure_auto =
		v4l2_ctrl_new_std_menu(hdl, &isx031_ctrl_ops,
				       V4L2_CID_EXPOSURE_AUTO,
				       V4L2_EXPOSURE_MANUAL, 0,
				       V4L2_EXPOSURE_AUTO);

	sensor->ctrl_exposure =
		v4l2_ctrl_new_std(hdl, &isx031_ctrl_ops, V4L2_CID_EXPOSURE,
				  ISX031_EXPOSURE_MIN,
				  ISX031_EXPOSURE_MAX,
				  ISX031_EXPOSURE_STEP, ISX031_EXPOSURE_DEF);

	/* Expose the orientation/rotation properties of the module. */
	v4l2_ctrl_new_fwnode_properties(hdl, &isx031_ctrl_ops, &props);
	if (hdl->error) {
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	sensor->ctrl_exposure_auto->flags |= V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
	sensor->ctrl_exposure->flags |= V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;

	/*
	 * Exposure is read back from the sensor in auto mode, so it has to be
	 * part of an auto cluster: that makes the core mark it volatile (and
	 * inactive) while auto exposure is selected.
	 */
	v4l2_ctrl_auto_cluster(2, &sensor->ctrl_exposure_auto,
			       V4L2_EXPOSURE_MANUAL, true);

	sensor->sd.ctrl_handler = hdl;

	return 0;
}

static void isx031_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct isx031 *isx031 = to_isx031(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&isx031->ctrls);

	pm_runtime_disable(&client->dev);
	pm_runtime_dont_use_autosuspend(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev)) {
		isx031_power_off(isx031);
		pm_runtime_set_suspended(&client->dev);
	}
}

static int isx031_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct v4l2_subdev *sd;
	struct isx031 *isx031;
	unsigned long freq;
	struct clk *clk;
	int ret;

	isx031 = devm_kzalloc_obj(dev, *isx031);
	if (!isx031)
		return -ENOMEM;

	isx031->dev = dev;

	ret = isx031_parse_endpoint(dev);
	if (ret)
		return ret;

	clk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "Failed to get clock\n");

	freq = clk_get_rate(clk);
	if (freq != ISX031_INCK_FREQ)
		return dev_err_probe(dev, -EINVAL,
				     "External clock %lu Hz not supported\n",
				     freq);

	isx031->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(isx031->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(isx031->reset_gpio),
				     "Failed to get reset gpio\n");

	isx031->fsin_gpio = devm_gpiod_get_optional(dev, "fsin", GPIOD_OUT_LOW);
	if (IS_ERR(isx031->fsin_gpio))
		return dev_err_probe(dev, PTR_ERR(isx031->fsin_gpio),
				     "Failed to get fsin gpio\n");

	isx031->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(isx031->regmap))
		return dev_err_probe(dev, PTR_ERR(isx031->regmap),
				     "Failed to init regmap\n");

	/* Initialize subdevice */
	sd = &isx031->sd;
	v4l2_i2c_subdev_init(sd, client, &isx031_subdev_ops);

	/* The sensor may not be in reset at this point, so reset it explicitly */
	isx031_power_off(isx031);
	if (isx031->reset_gpio)
		msleep(ISX031_REG_SLEEP_50MS);

	ret = isx031_power_on(isx031);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to power on sensor\n");
		goto err_power_off;
	}

	ret = isx031_identify_module(isx031);
	if (ret)
		goto err_power_off;

	ret = cci_multi_reg_write(isx031->regmap, isx031_init_reg,
				  ARRAY_SIZE(isx031_init_reg), NULL);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to initialize sensor\n");
		goto err_power_off;
	}

	ret = isx031_ctrls_init(isx031);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to init sensor ctrls\n");
		goto err_power_off;
	}

	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sd->internal_ops = &isx031_internal_ops;
	sd->entity.function = MEDIA_ENT_F_CAM_SENSOR;

	/* Initialize subdev media pad */
	isx031->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sd->entity, 1, &isx031->pad);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to init entity pads\n");
		goto err_ctrl_free;
	}

	isx031->sd.state_lock = isx031->sd.ctrl_handler->lock;
	ret = v4l2_subdev_init_finalize(&isx031->sd);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to finalize V4L2 subdev\n");
		goto err_media_cleanup;
	}

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	/* Booting the sensor out of reset is slow, so avoid it between streams */
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);

	ret = v4l2_async_register_subdev_sensor(&isx031->sd);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to register V4L2 subdev\n");
		goto err_pm_disable;
	}

	pm_runtime_idle(dev);

	return 0;

err_pm_disable:
	pm_runtime_disable(dev);
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&isx031->sd);
err_media_cleanup:
	media_entity_cleanup(&isx031->sd.entity);
err_ctrl_free:
	v4l2_ctrl_handler_free(&isx031->ctrls);
err_power_off:
	isx031_power_off(isx031);

	return ret;
}

static DEFINE_RUNTIME_DEV_PM_OPS(isx031_pm_ops, isx031_suspend,
				 isx031_resume, NULL);

static const struct acpi_device_id isx031_acpi_ids[] = {
	{ "INTC113C" },
	{}
};

MODULE_DEVICE_TABLE(acpi, isx031_acpi_ids);

static struct i2c_driver isx031_i2c_driver = {
	.driver = {
		.name = "isx031",
		.acpi_match_table = isx031_acpi_ids,
		.pm = pm_sleep_ptr(&isx031_pm_ops),
	},
	.probe = isx031_probe,
	.remove = isx031_remove,
};

module_i2c_driver(isx031_i2c_driver);

MODULE_DESCRIPTION("isx031 sensor driver");
MODULE_AUTHOR("Hao Yao <hao.yao@intel.com>");
MODULE_AUTHOR("Jonathan Lui <jonathan.ming.jun.lui@intel.com>");
MODULE_AUTHOR("Wei Khang, Goh <wei.khang1.goh@intel.com>");
MODULE_AUTHOR("Yew Chang Ching <chang.ching.yew@intel.com>");
MODULE_LICENSE("GPL");
