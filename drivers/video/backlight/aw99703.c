// SPDX-License-Identifier: GPL-2.0
/*
 * aw99703.c   aw99703 backlight module
 *
 * Copyright (c) 2026 Andreas Kemnade <andreas@kemnade.info>
 *
 */

#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/input.h>
#include <linux/types.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/version.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/backlight.h>
#include <linux/regmap.h>

#define AW99703_REG_MAX				0x10
#define AW99703_REG_MODE			0x02
#define AW99703_REG_LEDCUR			0x03
#define AW99703_REG_BSTCTR1			0x04
#define AW99703_REG_LEDLSB			0x06
#define AW99703_REG_LEDMSB			0x07
#define AW99703_REG_TURNCFG			0x09

/* MODE:0x02 */
#define AW99703_MODE_PDIS_MASK			BIT(4)
#define AW99703_MODE_MAP_MASK			BIT(2)
#define AW99703_MODE_WORKMODE_MASK		GENMASK(1, 0)
#define AW99703_MODE_WORKMODE_STANDBY		0
#define AW99703_MODE_WORKMODE_BACKLIGHT		BIT(0)

/* LEDCUR:0x03 */
#define AW99703_LEDCUR_BLFS_MASK		GENMASK(7, 3)
#define AW99703_LEDCUR_CHANNEL_MASK		GENMASK(2, 0)

/* BSTCTR1:0x04 */
#define AW99703_BSTCTR1_OVPSEL_MASK		GENMASK(4, 2)
#define AW99703_BSTCTR1_OCPSEL_MASK		GENMASK(1, 0)

/* BSTCTR2:0x05 */
#define AW99703_BSTCTR2_IDCTSEL_MASK		BIT(6)
#define AW99703_REG_BSTCTR2			0x05

/* TURNCFG:0x09 */
#define AW99703_TURNCFG_ON_TIM_MASK		GENMASK(7, 4)
#define AW99703_TURNCFG_OFF_TIM_MASK		GENMASK(3, 0)

#define MAX_BRIGHTNESS		(2047)

struct aw99703_data {
	struct device *dev;
	struct regmap *regmap;
	struct regulator *vin;
	unsigned int brightness;
	bool enable;
	u8 pwm_cfg;
	u8 full_scale_current;
	struct gpio_desc *hwen_gpio;
	const char *label;
	u8 ovp_level;
	u8 ocp_level;
	u8 auto_freq_high;
	u8 auto_freq_low;
	u8 full_scale_led;
	u8 channel_mask;
	u8 map_type;
	u8 inductor;

	struct backlight_device *bl_dev;
};

static int aw99703_set_channel_mask(struct aw99703_data *drvdata)
{
	int ret = 0;
	unsigned int val = FIELD_PREP(AW99703_LEDCUR_CHANNEL_MASK, drvdata->channel_mask);

	ret = regmap_update_bits(drvdata->regmap,
				 AW99703_REG_LEDCUR,
				 AW99703_LEDCUR_CHANNEL_MASK,
				 val);

	return ret;
}

static int aw99703_i2c_mode_enable(struct aw99703_data *drvdata)
{
	unsigned int v = FIELD_PREP(AW99703_MODE_PDIS_MASK, 1);

	return regmap_update_bits(drvdata->regmap, AW99703_REG_MODE,
				  AW99703_MODE_PDIS_MASK,
				  v);
}

static int aw99703_set_ovp_level(struct aw99703_data *drvdata)
{
	unsigned int v;

	v = FIELD_PREP(AW99703_BSTCTR1_OVPSEL_MASK, drvdata->ovp_level);

	return regmap_update_bits(drvdata->regmap,
				  AW99703_REG_BSTCTR1,
				  AW99703_BSTCTR1_OVPSEL_MASK, v);
}

static int aw99703_set_ocp_level(struct aw99703_data *drvdata)
{
	unsigned int v = FIELD_PREP(AW99703_BSTCTR1_OCPSEL_MASK,
				    drvdata->ocp_level);

	return regmap_update_bits(drvdata->regmap,
				  AW99703_REG_BSTCTR1,
				  AW99703_BSTCTR1_OCPSEL_MASK,
				  v);
}

static int aw99703_set_full_scale_cur(struct aw99703_data *drvdata)
{
	unsigned int v = FIELD_PREP(AW99703_LEDCUR_BLFS_MASK,
				    drvdata->full_scale_current);

	return regmap_update_bits(drvdata->regmap,
				  AW99703_REG_LEDCUR,
				  AW99703_LEDCUR_BLFS_MASK,
				  v);
}

static int aw99703_set_work_mode(struct aw99703_data *drvdata, int work_mode)
{
	int v = FIELD_PREP(AW99703_MODE_WORKMODE_MASK,
			   work_mode);

	return regmap_update_bits(drvdata->regmap,
				  AW99703_REG_MODE,
				  AW99703_MODE_WORKMODE_MASK,
				  v);
}

static int aw99703_set_inductor(struct aw99703_data *drvdata)
{
	int v = FIELD_PREP(AW99703_BSTCTR2_IDCTSEL_MASK, drvdata->inductor);

	return regmap_update_bits(drvdata->regmap,
				  AW99703_REG_BSTCTR2,
				  AW99703_BSTCTR2_IDCTSEL_MASK,
				  v);
}

static int aw99703_set_map_type(struct aw99703_data *drvdata)
{
	unsigned int v = FIELD_PREP(AW99703_MODE_MAP_MASK, drvdata->map_type);

	return regmap_update_bits(drvdata->regmap,
				  AW99703_REG_MODE,
				  AW99703_MODE_MAP_MASK,
				  v);
}

static int aw99703_set_fade(struct aw99703_data *drvdata)
{
	/* set 0x200 ms off/on time */
	unsigned int v = FIELD_PREP(AW99703_TURNCFG_ON_TIM_MASK, 10) |
			 FIELD_PREP(AW99703_TURNCFG_OFF_TIM_MASK, 10);

	return regmap_update_bits(drvdata->regmap, AW99703_REG_TURNCFG,
				  AW99703_TURNCFG_ON_TIM_MASK |
				  AW99703_TURNCFG_OFF_TIM_MASK,
				  v);
}

static int aw99703_backlight_init(struct aw99703_data *drvdata)
{
	int r;

	r = aw99703_set_ovp_level(drvdata);
	if (r)
		return r;

	r = aw99703_set_ocp_level(drvdata);
	if (r)
		return r;

	r = aw99703_set_full_scale_cur(drvdata);
	if (r)
		return r;

	r = aw99703_set_channel_mask(drvdata);
	if (r)
		return r;

	r = aw99703_set_inductor(drvdata);
	if (r)
		return r;

	r = aw99703_i2c_mode_enable(drvdata);
	if (r)
		return r;

	r = aw99703_set_map_type(drvdata);
	if (r)
		return r;

	r = aw99703_set_fade(drvdata);
	return 0;
}

static int aw99703_set_brightness(struct aw99703_data *drvdata, int brt_val)
{
	int ret;

	if (!drvdata->enable && brt_val > 0) {
		ret = pm_runtime_resume_and_get(drvdata->dev);
		if (ret < 0)
			return ret;

		drvdata->enable = true;
	}

	if (brt_val > 0) {
		regmap_write(drvdata->regmap,
			     AW99703_REG_LEDLSB,
			     brt_val & 0x07);
		regmap_write(drvdata->regmap,
			     AW99703_REG_LEDMSB,
			     (brt_val >> 3) & 0xff);
		regmap_update_bits(drvdata->regmap,
				   AW99703_REG_MODE,
				   AW99703_MODE_WORKMODE_MASK,
				   AW99703_MODE_WORKMODE_BACKLIGHT);
	} else {
		regmap_update_bits(drvdata->regmap,
				   AW99703_REG_MODE,
				   AW99703_MODE_WORKMODE_MASK,
				   AW99703_MODE_WORKMODE_STANDBY);
	}

	drvdata->brightness = brt_val;

	if (drvdata->brightness == 0) {
		/* Give the fade out mechanism in the chip some time to dim down. */
		if (drvdata->enable)
			pm_runtime_put_autosuspend(drvdata->dev);

		drvdata->enable = false;
	}

	return 0;
}

static int aw99703_bl_update_status(struct backlight_device *bl_dev)
{
	struct aw99703_data *drvdata = bl_get_data(bl_dev);
	int brt;

	brt = backlight_get_brightness(bl_dev);

	return aw99703_set_brightness(drvdata, brt);
}

static const struct backlight_ops aw99703_bl_ops = {
	.update_status = aw99703_bl_update_status,
};

static const struct regmap_config aw99703_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = AW99703_REG_MAX,
};

static void parse_dt_prop_list(struct device *dev, const char *name, u32 def,
			       const u32 *values, u8 num_values,
			       u8 *dest, int *err)
{
	int ret;
	u32 dt_val;
	u8 i;

	if (*err)
		return;

	ret = device_property_read_u32(dev, name, &dt_val);
	if (ret < 0)
		dt_val = def;

	for (i = 0; i < num_values; i++)
		if (values[i] == dt_val) {
			*dest = i;
			return;
		}

	*err = -EINVAL;
	dev_err_probe(dev, *err, "invalid value for prop %s\n", name);
}

#define PARSE_DT_LIST(name, def, values, dest, err) \
	parse_dt_prop_list(dev, name, def, values, ARRAY_SIZE(values), dest, err)

static const u32 ovp_level_vals[] = {17500000, 24000000, 310000000, 38000000, 41500000};
static const u32 ocp_level_vals[] = {900000, 1800000, 2700000, 3400000};
/* auto freq high/low */
static const u32 channel_mask_vals[] = {0, 1, 2, 3, 4, 5, 6, 7};
static const u32 map_type_vals[] = {0, 1};
static const u32 henry_vals[] = {4700, 10000};

static int aw99703_get_dt_data(struct aw99703_data *drvdata)
{
	int rc = 0;
	u32 dtval;
	struct device *dev = drvdata->dev;

	PARSE_DT_LIST("awinic,ovp-microvolt", 38000000, ovp_level_vals, &drvdata->ovp_level, &rc);
	PARSE_DT_LIST("awinic,ocp-microamp", 2700000, ocp_level_vals, &drvdata->ocp_level, &rc);
	PARSE_DT_LIST("awinic,inductor-nanohenry", 4700, henry_vals, &drvdata->inductor, &rc);

	if (rc < 0)
		return rc;

	if (device_property_read_u32(dev, "awinic,iled-max-microamp", &dtval) < 0)
		dtval = 20000;

	if ((dtval % 800) || dtval < 4800 || dtval > 29600)
		return dev_err_probe(dev, -EINVAL, "invalid value for max current\n");

	drvdata->full_scale_current = dtval / 800 - 6;

	PARSE_DT_LIST("awinic,channel-mask", 7, channel_mask_vals, &drvdata->channel_mask, &rc);
	PARSE_DT_LIST("awinic,map-type", 0, map_type_vals, &drvdata->map_type, &rc);
	if (device_property_read_string(dev, "label", &drvdata->label) < 0)
		drvdata->label = dev_name(dev);

	return rc;
}

static int aw99703_probe(struct i2c_client *client)
{
	struct aw99703_data *drvdata;
	struct backlight_device *bl_dev;
	struct backlight_properties props = {};
	int ret = 0;

	drvdata = devm_kzalloc(&client->dev, sizeof(struct aw99703_data),
			       GFP_KERNEL);
	if (!drvdata)
		return -ENOMEM;

	drvdata->dev = &client->dev;
	drvdata->brightness = 0;
	drvdata->enable = false;
	aw99703_get_dt_data(drvdata);
	i2c_set_clientdata(client, drvdata);

	drvdata->regmap = devm_regmap_init_i2c(client, &aw99703_regmap_config);
	if (IS_ERR(drvdata->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(drvdata->regmap),
				    "Failed to init regmap\n");

	drvdata->hwen_gpio = devm_gpiod_get_optional(&client->dev, "enable",
						     GPIOD_OUT_LOW);
	if (IS_ERR(drvdata->hwen_gpio))
		return dev_err_probe(&client->dev,
				     PTR_ERR(drvdata->vin),
				     "Failed to get gpio\n");

	drvdata->vin = devm_regulator_get(&client->dev, "vin");
	if (IS_ERR(drvdata->vin))
		return dev_err_probe(&client->dev,
				     PTR_ERR(drvdata->vin),
				     "Failed to get regulator\n");

	props.type = BACKLIGHT_RAW;
	props.scale = drvdata->map_type ? BACKLIGHT_SCALE_LINEAR :
					  BACKLIGHT_SCALE_NON_LINEAR;
	props.max_brightness = MAX_BRIGHTNESS;

	pm_runtime_set_autosuspend_delay(&client->dev, 3000);
	pm_runtime_use_autosuspend(&client->dev);
	ret = devm_pm_runtime_enable(&client->dev);
	if (ret)
		return ret;

	bl_dev = devm_backlight_device_register(&client->dev,
						drvdata->label,
						&client->dev, drvdata,
						&aw99703_bl_ops, &props);
	if (IS_ERR(bl_dev))
		return dev_err_probe(&client->dev, PTR_ERR(bl_dev),
				     "Failed to register backlight!\n");

	return 0;
}

static int aw99703_runtime_suspend(struct device *dev)
{
	struct aw99703_data *drvdata = dev_get_drvdata(dev);
	int ret;

	aw99703_set_work_mode(drvdata, 0);

	ret = gpiod_set_value_cansleep(drvdata->hwen_gpio, 0);
	if (ret < 0)
		return ret;

	ret = regulator_disable(drvdata->vin);
	if (ret < 0) {
		ret = gpiod_set_value_cansleep(drvdata->hwen_gpio, 1);
		return ret;
	}

	return 0;
}

static int aw99703_runtime_resume(struct device *dev)
{
	struct aw99703_data *drvdata = dev_get_drvdata(dev);
	int ret;

	ret = regulator_enable(drvdata->vin);
	if (ret < 0)
		return ret;

	ret = gpiod_set_value_cansleep(drvdata->hwen_gpio, 1);
	if (ret < 0) {
		ret = regulator_disable(drvdata->vin);
		return ret;
	}

	usleep_range(250, 1000);

	aw99703_backlight_init(drvdata);
	aw99703_set_brightness(drvdata, drvdata->brightness);
	return 0;
}

static const struct dev_pm_ops aw99703_pm_ops = {
	SET_RUNTIME_PM_OPS(aw99703_runtime_suspend, aw99703_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static const struct i2c_device_id aw99703_id[] = {
	{ "aw99703", 0},
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw99703_id);

static const struct of_device_id match_table[] = {
	{.compatible = "awinic,aw99703"},
	{ }
};
MODULE_DEVICE_TABLE(of, match_table);

static struct i2c_driver aw99703_i2c_driver = {
	.probe = aw99703_probe,
	.id_table = aw99703_id,
	.driver = {
		.name = "aw99703",
		.of_match_table = match_table,
		.pm = &aw99703_pm_ops,
	},
};

module_i2c_driver(aw99703_i2c_driver);
MODULE_DESCRIPTION("Backlight driver for aw99703");
MODULE_LICENSE("GPL");

