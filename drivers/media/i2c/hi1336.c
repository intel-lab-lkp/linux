// SPDX-License-Identifier: GPL-2.0-only
/*
 * SK Hynix HI1336 MIPI CSI-2 camera sensor
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-async.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "hi1336-regs.h"

#define HI1336_REG_CHIP_ID_H		CCI_REG8(0x0716)
#define HI1336_REG_CHIP_ID_L		CCI_REG8(0x0717)
#define HI1336_CHIP_ID			0x1336
#define HI1336_REG_STREAM		CCI_REG16(0x0b00)
#define HI1336_STREAM_ON		0x0100
#define HI1336_REG_FRAME_LENGTH	CCI_REG16(0x020e)
#define HI1336_REG_EXPOSURE		CCI_REG16(0x020a)
#define HI1336_REG_ANALOGUE_GAIN	CCI_REG8(0x0213)

#define HI1336_XCLK_RATE		24000000
#define HI1336_PIXEL_RATE		600000000
#define HI1336_LINK_FREQ		714000000
#define HI1336_WIDTH			4160
#define HI1336_HEIGHT			3120
#define HI1336_LINE_LENGTH		6004
#define HI1336_FRAME_LENGTH		3330
#define HI1336_EXPOSURE_MIN		4
#define HI1336_EXPOSURE_MARGIN		4
#define HI1336_CODE			MEDIA_BUS_FMT_SGBRG10_1X10

static const char *const hi1336_supply_names[] = {
	"vddio",
	"vdda",
	"vddd",
};

static const s64 hi1336_link_freqs[] = { HI1336_LINK_FREQ };

struct hi1336 {
	struct device *dev;
	struct clk *xclk;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[ARRAY_SIZE(hi1336_supply_names)];
	struct regmap *regmap;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *exposure;
};

static struct hi1336 *to_hi1336(struct v4l2_subdev *sd)
{
	return container_of(sd, struct hi1336, sd);
}

static int hi1336_power_on(struct device *dev)
{
	struct hi1336 *sensor = to_hi1336(dev_get_drvdata(dev));
	int i, ret;

	gpiod_set_value_cansleep(sensor->reset, 1);
	fsleep(1000);

	for (i = 0; i < ARRAY_SIZE(sensor->supplies); i++) {
		ret = regulator_enable(sensor->supplies[i].consumer);
		if (ret)
			goto disable_supplies;
		fsleep(1000);
	}

	ret = clk_prepare_enable(sensor->xclk);
	if (ret)
		goto disable_supplies;

	fsleep(1000);
	gpiod_set_value_cansleep(sensor->reset, 0);
	fsleep(3000);

	return 0;

disable_supplies:
	while (i--)
		regulator_disable(sensor->supplies[i].consumer);
	return ret;
}

static int hi1336_power_off(struct device *dev)
{
	struct hi1336 *sensor = to_hi1336(dev_get_drvdata(dev));

	gpiod_set_value_cansleep(sensor->reset, 1);
	clk_disable_unprepare(sensor->xclk);
	return regulator_bulk_disable(ARRAY_SIZE(sensor->supplies), sensor->supplies);
}

static int hi1336_identify(struct hi1336 *sensor)
{
	u64 high, low;
	int ret = 0;
	u16 id;

	cci_read(sensor->regmap, HI1336_REG_CHIP_ID_H, &high, &ret);
	cci_read(sensor->regmap, HI1336_REG_CHIP_ID_L, &low, &ret);
	if (ret)
		return ret;

	id = high << 8 | low;
	if (id != HI1336_CHIP_ID)
		return dev_err_probe(sensor->dev, -ENODEV, "unexpected chip ID %#04x\n", id);

	dev_dbg(sensor->dev, "detected sensor %#04x\n", id);
	return 0;
}

static int hi1336_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct hi1336 *sensor = container_of(ctrl->handler, struct hi1336, ctrls);
	u32 frame_length = HI1336_HEIGHT + ctrl->val;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK)
		__v4l2_ctrl_modify_range(sensor->exposure, HI1336_EXPOSURE_MIN,
					 frame_length - HI1336_EXPOSURE_MARGIN,
					 1, sensor->exposure->default_value);

	if (pm_runtime_get_if_in_use(sensor->dev) <= 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		ret = cci_write(sensor->regmap, HI1336_REG_FRAME_LENGTH, frame_length, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(sensor->regmap, HI1336_REG_EXPOSURE, ctrl->val, NULL);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(sensor->regmap, HI1336_REG_ANALOGUE_GAIN, ctrl->val, NULL);
		break;
	}

	pm_runtime_put(sensor->dev);
	return ret;
}

static const struct v4l2_ctrl_ops hi1336_ctrl_ops = {
	.s_ctrl = hi1336_set_ctrl,
};

static int hi1336_init_controls(struct hi1336 *sensor)
{
	unsigned int hblank = HI1336_LINE_LENGTH - HI1336_WIDTH;
	unsigned int vblank = HI1336_FRAME_LENGTH - HI1336_HEIGHT;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *ctrls = &sensor->ctrls;
	struct v4l2_ctrl *link_freq, *hblank_ctrl;
	int ret;

	v4l2_ctrl_handler_init(ctrls, 8);
	link_freq = v4l2_ctrl_new_int_menu(ctrls, NULL, V4L2_CID_LINK_FREQ,
					   0, 0, hi1336_link_freqs);
	if (link_freq)
		link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(ctrls, NULL, V4L2_CID_PIXEL_RATE, HI1336_PIXEL_RATE,
			  HI1336_PIXEL_RATE, 1, HI1336_PIXEL_RATE);
	hblank_ctrl = v4l2_ctrl_new_std(ctrls, NULL, V4L2_CID_HBLANK, hblank,
					hblank, 1, hblank);
	if (hblank_ctrl)
		hblank_ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(ctrls, &hi1336_ctrl_ops, V4L2_CID_VBLANK, vblank,
			  U16_MAX - HI1336_HEIGHT, 1, vblank);
	sensor->exposure = v4l2_ctrl_new_std(ctrls, &hi1336_ctrl_ops,
					     V4L2_CID_EXPOSURE, HI1336_EXPOSURE_MIN,
					     HI1336_FRAME_LENGTH - HI1336_EXPOSURE_MARGIN,
					     1, 0x100);
	v4l2_ctrl_new_std(ctrls, &hi1336_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  0, 240, 1, 0);
	if (ctrls->error)
		return ctrls->error;

	ret = v4l2_fwnode_device_parse(sensor->dev, &props);
	if (ret)
		return ret;

	ret = v4l2_ctrl_new_fwnode_properties(ctrls, &hi1336_ctrl_ops, &props);
	if (ret)
		return ret;

	sensor->sd.ctrl_handler = ctrls;
	return 0;
}

static void hi1336_fill_format(struct v4l2_mbus_framefmt *format)
{
	*format = (struct v4l2_mbus_framefmt) {
		.width = HI1336_WIDTH,
		.height = HI1336_HEIGHT,
		.code = HI1336_CODE,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_NONE,
	};
}

static int hi1336_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	hi1336_fill_format(v4l2_subdev_state_get_format(state, 0));
	return 0;
}

static int hi1336_set_fmt(struct v4l2_subdev *sd,
			  const struct v4l2_subdev_client_info *ci,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	hi1336_fill_format(&fmt->format);
	*v4l2_subdev_state_get_format(state, fmt->pad) = fmt->format;
	return 0;
}

static int hi1336_enum_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			    struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = HI1336_CODE;
	return 0;
}

static int hi1336_enum_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			    struct v4l2_subdev_frame_size_enum *size)
{
	if (size->index || size->code != HI1336_CODE)
		return -EINVAL;
	size->min_width = HI1336_WIDTH;
	size->max_width = HI1336_WIDTH;
	size->min_height = HI1336_HEIGHT;
	size->max_height = HI1336_HEIGHT;
	return 0;
}

static int hi1336_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 u32 pad, u64 mask)
{
	struct hi1336 *sensor = to_hi1336(sd);
	int ret;

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret < 0)
		return ret;

	ret = cci_multi_reg_write(sensor->regmap, hi1336_init_regs,
				  ARRAY_SIZE(hi1336_init_regs), NULL);
	cci_multi_reg_write(sensor->regmap, hi1336_4160x3120_regs,
			    ARRAY_SIZE(hi1336_4160x3120_regs), &ret);
	if (!ret)
		ret = __v4l2_ctrl_handler_setup(sd->ctrl_handler);
	cci_write(sensor->regmap, HI1336_REG_STREAM, HI1336_STREAM_ON, &ret);
	if (ret) {
		pm_runtime_put(sensor->dev);
		return ret;
	}

	fsleep(10000);
	return 0;
}

static int hi1336_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 mask)
{
	struct hi1336 *sensor = to_hi1336(sd);
	int ret;

	ret = cci_write(sensor->regmap, HI1336_REG_STREAM, 0, NULL);
	if (ret)
		dev_err(sensor->dev, "failed to stop streaming: %d\n", ret);
	fsleep(10000);
	pm_runtime_put(sensor->dev);
	return 0;
}

static const struct v4l2_subdev_video_ops hi1336_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops hi1336_pad_ops = {
	.enum_mbus_code = hi1336_enum_code,
	.enum_frame_size = hi1336_enum_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = hi1336_set_fmt,
	.enable_streams = hi1336_enable_streams,
	.disable_streams = hi1336_disable_streams,
};

static const struct v4l2_subdev_ops hi1336_ops = {
	.video = &hi1336_video_ops,
	.pad = &hi1336_pad_ops,
};

static const struct v4l2_subdev_internal_ops hi1336_internal_ops = {
	.init_state = hi1336_init_state,
};

static const struct media_entity_operations hi1336_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int hi1336_check_bus(struct device *dev)
{
	struct v4l2_fwnode_endpoint bus = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct fwnode_handle *endpoint;
	unsigned long freq_bitmap;
	int ret;

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!endpoint)
		return -EINVAL;

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus);
	fwnode_handle_put(endpoint);
	if (ret)
		return ret;

	if (bus.bus.mipi_csi2.num_data_lanes != 4)
		ret = -EINVAL;
	else
		ret = v4l2_link_freq_to_bitmap(dev, bus.link_frequencies,
					       bus.nr_of_link_frequencies,
					       hi1336_link_freqs,
					       ARRAY_SIZE(hi1336_link_freqs),
					       &freq_bitmap);
	v4l2_fwnode_endpoint_free(&bus);
	return ret;
}

static int hi1336_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct hi1336 *sensor;
	unsigned int i;
	int ret;

	ret = hi1336_check_bus(dev);
	if (ret)
		return dev_err_probe(dev, ret, "invalid CSI-2 endpoint\n");

	sensor = devm_kzalloc_obj(dev, *sensor);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = dev;
	sensor->xclk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(sensor->xclk))
		return dev_err_probe(dev, PTR_ERR(sensor->xclk), "sensor clock\n");
	if (clk_get_rate(sensor->xclk) != HI1336_XCLK_RATE)
		return dev_err_probe(dev, -EINVAL, "sensor clock must be 24 MHz\n");

	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset))
		return dev_err_probe(dev, PTR_ERR(sensor->reset), "reset GPIO\n");

	for (i = 0; i < ARRAY_SIZE(sensor->supplies); i++)
		sensor->supplies[i].supply = hi1336_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(sensor->supplies), sensor->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "sensor supplies\n");

	sensor->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sensor->regmap))
		return PTR_ERR(sensor->regmap);

	v4l2_i2c_subdev_init(&sensor->sd, client, &hi1336_ops);
	ret = hi1336_power_on(dev);
	if (ret)
		return dev_err_probe(dev, ret, "sensor power-on\n");

	ret = hi1336_identify(sensor);
	if (ret)
		goto power_off;

	ret = hi1336_init_controls(sensor);
	if (ret)
		goto free_ctrls;

	sensor->sd.internal_ops = &hi1336_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->sd.entity.ops = &hi1336_entity_ops;
	sensor->sd.state_lock = sensor->ctrls.lock;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto free_ctrls;

	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto cleanup_entity;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret)
		goto disable_pm;

	pm_runtime_idle(dev);
	return 0;

disable_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&sensor->sd);
cleanup_entity:
	media_entity_cleanup(&sensor->sd.entity);
free_ctrls:
	v4l2_ctrl_handler_free(&sensor->ctrls);
power_off:
	hi1336_power_off(dev);
	return ret;
}

static void hi1336_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct device *dev = &client->dev;

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		hi1336_power_off(dev);
	pm_runtime_set_suspended(dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(hi1336_pm_ops, hi1336_power_off, hi1336_power_on, NULL);

static const struct of_device_id hi1336_of_match[] = {
	{ .compatible = "hynix,hi1336" },
	{ }
};
MODULE_DEVICE_TABLE(of, hi1336_of_match);

static struct i2c_driver hi1336_driver = {
	.driver = {
		.name = "hi1336",
		.of_match_table = hi1336_of_match,
		.pm = pm_ptr(&hi1336_pm_ops),
	},
	.probe = hi1336_probe,
	.remove = hi1336_remove,
};
module_i2c_driver(hi1336_driver);

MODULE_DESCRIPTION("SK Hynix HI1336 camera sensor");
MODULE_LICENSE("GPL");
