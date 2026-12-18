// SPDX-License-Identifier: GPL-2.0
/*
 * BQ257XX Battery Charger Driver
 * Copyright (C) 2025 Chris Morgan <macromorgan@hotmail.com>
 */

#include <linux/bitfield.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/bq257xx.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

struct bq257xx_reg_data {
	struct regulator_dev *bq257xx_reg;
	struct gpio_desc *otg_en_gpio;
	struct regulator_desc desc;
	/* Highest voltage the OTG low range can produce */
	unsigned int otg_low_max_uv;
};

static int bq25703_vbus_get_cur_limit(struct regulator_dev *rdev)
{
	struct regmap *regmap = rdev_get_regmap(rdev);
	int ret;
	unsigned int reg;

	ret = regmap_read(regmap, BQ25703_OTG_CURRENT, &reg);
	if (ret)
		return ret;
	return FIELD_GET(BQ25703_OTG_CUR_MASK, reg) * BQ25703_OTG_CUR_STEP_UA;
}

/*
 * Check if the minimum current and maximum current requested are
 * sane values, then set the register accordingly.
 */
static int bq25703_vbus_set_cur_limit(struct regulator_dev *rdev,
				      int min_uA, int max_uA)
{
	struct regmap *regmap = rdev_get_regmap(rdev);
	unsigned int reg;

	if ((min_uA > BQ25703_OTG_CUR_MAX_UA) || (max_uA < 0))
		return -EINVAL;

	reg = (max_uA / BQ25703_OTG_CUR_STEP_UA);

	/* Catch rounding errors since our step is 50000uA. */
	if ((reg * BQ25703_OTG_CUR_STEP_UA) < min_uA)
		return -EINVAL;

	return regmap_write(regmap, BQ25703_OTG_CURRENT,
			    FIELD_PREP(BQ25703_OTG_CUR_MASK, reg));
}

static int bq25703_vbus_enable(struct regulator_dev *rdev)
{
	struct bq257xx_reg_data *pdata = rdev_get_drvdata(rdev);

	if (pdata->otg_en_gpio)
		gpiod_set_value_cansleep(pdata->otg_en_gpio, 1);
	return regulator_enable_regmap(rdev);
}

static int bq25703_vbus_disable(struct regulator_dev *rdev)
{
	struct bq257xx_reg_data *pdata = rdev_get_drvdata(rdev);

	if (pdata->otg_en_gpio)
		gpiod_set_value_cansleep(pdata->otg_en_gpio, 0);
	return regulator_disable_regmap(rdev);
}

/*
 * The SC8886/SC8886S OTG voltage DAC has an extra range-select bit:
 * depending on it, the programmed value either maps directly to the output
 * voltage or is offset by a fixed DC voltage. The setter translates the
 * regulator selector to the DAC field; the getter returns the actual output
 * voltage.
 */
static int sc8886_vbus_get_voltage(struct regulator_dev *rdev)
{
	struct bq257xx_reg_data *pdata = rdev_get_drvdata(rdev);
	struct regmap *regmap = rdev_get_regmap(rdev);
	unsigned int field, option3;
	int ret;

	ret = regmap_read(regmap, BQ25703_OTG_VOLT, &field);
	if (ret)
		return ret;
	field = FIELD_GET(SC8886_OTG_VOLT_MASK, field);

	/*
	 * The hardware ignores out-of-range DAC commands, including the
	 * 0x00 reset value. Both ranges use the same valid field window
	 * because the offset shifts the output voltage, not the code range.
	 */
	if (field < SC8886_OTG_VOLT_MIN_UV / SC8886_OTG_VOLT_STEP_UV ||
	    field > pdata->otg_low_max_uv / SC8886_OTG_VOLT_STEP_UV)
		return -ENOTRECOVERABLE;

	ret = regmap_read(regmap, BQ25703_CHARGE_OPTION_3, &option3);
	if (ret)
		return ret;

	/*
	 * The low range stores the voltage directly in DAC steps; the high
	 * range stores it relative to the fixed offset.
	 */
	if (option3 & SC8886_OTG_RANGE_LOW)
		return field * SC8886_OTG_VOLT_STEP_UV;

	return SC8886_OTG_VOLT_OFFSET_UV +
	       field * SC8886_OTG_VOLT_STEP_UV;
}

static int sc8886_vbus_set_voltage_sel(struct regulator_dev *rdev,
				       unsigned int sel)
{
	struct bq257xx_reg_data *pdata = rdev_get_drvdata(rdev);
	struct regmap *regmap = rdev_get_regmap(rdev);
	unsigned int vout_mv, option3, old_field, field;
	bool low_range, new_low_range;
	int ret;

	vout_mv = SC8886_OTG_VOLT_MIN_UV / 1000 +
		  sel * (SC8886_OTG_VOLT_STEP_UV / 1000);

	ret = regmap_read(regmap, BQ25703_CHARGE_OPTION_3, &option3);
	if (ret)
		return ret;
	ret = regmap_read(regmap, BQ25703_OTG_VOLT, &old_field);
	if (ret)
		return ret;
	old_field = FIELD_GET(SC8886_OTG_VOLT_MASK, old_field);
	low_range = !!(option3 & SC8886_OTG_RANGE_LOW);

	/*
	 * Keep the current range whenever it can produce the requested
	 * voltage: the ranges overlap between SC8886_OTG_VOLT_MIN_UV +
	 * SC8886_OTG_VOLT_OFFSET_UV and the low range maximum, and changing
	 * the range while OTG is enabled makes the output jump by the
	 * SC8886_OTG_VOLT_OFFSET_UV offset.
	 */
	if (vout_mv > pdata->otg_low_max_uv / 1000)
		new_low_range = false;
	else if (vout_mv < (SC8886_OTG_VOLT_MIN_UV +
			    SC8886_OTG_VOLT_OFFSET_UV) / 1000)
		new_low_range = true;
	else
		new_low_range = low_range;

	if (new_low_range)
		field = vout_mv / (SC8886_OTG_VOLT_STEP_UV / 1000);
	else
		field = (vout_mv - SC8886_OTG_VOLT_OFFSET_UV / 1000) /
			(SC8886_OTG_VOLT_STEP_UV / 1000);

	if (new_low_range == low_range) {
		if (field == old_field)
			return 0;

		return regmap_update_bits(regmap, BQ25703_OTG_VOLT,
					  SC8886_OTG_VOLT_MASK,
					  FIELD_PREP(SC8886_OTG_VOLT_MASK,
						     field));
	}

	if (!new_low_range) {
		/*
		 * Moving to the high range: write the DAC first so the
		 * intermediate voltage is 1.28 V below the target instead of
		 * 1.28 V above the old output.
		 */
		ret = regmap_update_bits(regmap, BQ25703_OTG_VOLT,
					 SC8886_OTG_VOLT_MASK,
					 FIELD_PREP(SC8886_OTG_VOLT_MASK,
						    field));
		if (ret)
			return ret;

		ret = regmap_update_bits(regmap, BQ25703_CHARGE_OPTION_3,
					 SC8886_OTG_RANGE_LOW, 0);
		if (ret)
			goto restore_field;

		return 0;
	}

	/*
	 * Moving to the low range: change the range bit first so the
	 * intermediate voltage is 1.28 V below the old output instead of
	 * 1.28 V above the target.
	 */
	ret = regmap_update_bits(regmap, BQ25703_CHARGE_OPTION_3,
				 SC8886_OTG_RANGE_LOW,
				 SC8886_OTG_RANGE_LOW);
	if (ret)
		return ret;

	ret = regmap_update_bits(regmap, BQ25703_OTG_VOLT,
				 SC8886_OTG_VOLT_MASK,
				 FIELD_PREP(SC8886_OTG_VOLT_MASK, field));
	if (ret)
		goto restore_range;

	return 0;

restore_range:
	regmap_update_bits(regmap, BQ25703_CHARGE_OPTION_3,
			   SC8886_OTG_RANGE_LOW, 0);
	return ret;

restore_field:
	regmap_update_bits(regmap, BQ25703_OTG_VOLT,
			   SC8886_OTG_VOLT_MASK,
			   FIELD_PREP(SC8886_OTG_VOLT_MASK, old_field));
	return ret;
}

static const struct regulator_ops bq25703_vbus_ops = {
	.enable = bq25703_vbus_enable,
	.disable = bq25703_vbus_disable,
	.is_enabled = regulator_is_enabled_regmap,
	.list_voltage = regulator_list_voltage_linear,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_current_limit = bq25703_vbus_get_cur_limit,
	.set_current_limit = bq25703_vbus_set_cur_limit,
};

static const struct regulator_desc bq25703_vbus_desc = {
	.name = "vbus",
	.of_match = of_match_ptr("vbus"),
	.regulators_node = of_match_ptr("regulators"),
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &bq25703_vbus_ops,
	.min_uV = BQ25703_OTG_VOLT_MIN_UV,
	.uV_step = BQ25703_OTG_VOLT_STEP_UV,
	.n_voltages = BQ25703_OTG_VOLT_NUM_VOLT,
	.enable_mask = BQ25703_EN_OTG_MASK,
	.enable_reg = BQ25703_CHARGE_OPTION_3,
	.enable_val = BQ25703_EN_OTG_MASK,
	.disable_val = 0,
	.vsel_reg = BQ25703_OTG_VOLT,
	.vsel_mask = BQ25703_OTG_VOLT_MASK,
};

static const struct regulator_ops sc8886_vbus_ops = {
	.enable = bq25703_vbus_enable,
	.disable = bq25703_vbus_disable,
	.is_enabled = regulator_is_enabled_regmap,
	.list_voltage = regulator_list_voltage_linear,
	.get_voltage = sc8886_vbus_get_voltage,
	.set_voltage_sel = sc8886_vbus_set_voltage_sel,
	.get_current_limit = bq25703_vbus_get_cur_limit,
	.set_current_limit = bq25703_vbus_set_cur_limit,
};

static const struct regulator_desc sc8886_vbus_desc = {
	.name = "vbus",
	.of_match = of_match_ptr("vbus"),
	.regulators_node = of_match_ptr("regulators"),
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &sc8886_vbus_ops,
	.min_uV = SC8886_OTG_VOLT_MIN_UV,
	.uV_step = SC8886_OTG_VOLT_STEP_UV,
	.n_voltages = SC8886_OTG_VOLT_NUM_VOLT,
	.enable_mask = BQ25703_EN_OTG_MASK,
	.enable_reg = BQ25703_CHARGE_OPTION_3,
	.enable_val = BQ25703_EN_OTG_MASK,
	.disable_val = 0,
	.vsel_reg = BQ25703_OTG_VOLT,
	.vsel_mask = SC8886_OTG_VOLT_MASK,
};

static const struct regulator_desc sc8886s_vbus_desc = {
	.name = "vbus",
	.of_match = of_match_ptr("vbus"),
	.regulators_node = of_match_ptr("regulators"),
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &sc8886_vbus_ops,
	.min_uV = SC8886_OTG_VOLT_MIN_UV,
	.uV_step = SC8886_OTG_VOLT_STEP_UV,
	.n_voltages = SC8886S_OTG_VOLT_NUM_VOLT,
	.enable_mask = BQ25703_EN_OTG_MASK,
	.enable_reg = BQ25703_CHARGE_OPTION_3,
	.enable_val = BQ25703_EN_OTG_MASK,
	.disable_val = 0,
	.vsel_reg = BQ25703_OTG_VOLT,
	.vsel_mask = SC8886_OTG_VOLT_MASK,
};

/* Get optional GPIO for OTG regulator enable. */
static void bq257xx_reg_dt_parse_gpio(struct platform_device *pdev)
{
	struct device_node *child, *subchild;
	struct bq257xx_reg_data *pdata = platform_get_drvdata(pdev);

	child = of_get_child_by_name(pdev->dev.of_node,
				     pdata->desc.regulators_node);
	if (!child)
		return;

	subchild = of_get_child_by_name(child, pdata->desc.of_match);
	of_node_put(child);
	if (!subchild)
		return;

	pdata->otg_en_gpio = devm_fwnode_gpiod_get_index(&pdev->dev,
							 of_fwnode_handle(subchild),
							 "enable", 0,
							 GPIOD_OUT_LOW,
							 pdata->desc.of_match);

	of_node_put(subchild);

	if (IS_ERR(pdata->otg_en_gpio)) {
		if (PTR_ERR(pdata->otg_en_gpio) == -ENOENT) {
			/* No GPIO, will only use register writes for OTG */
			pdata->otg_en_gpio = NULL;
			return;
		}

		dev_err(&pdev->dev, "Error getting enable gpio: %ld\n",
			PTR_ERR(pdata->otg_en_gpio));
		return;
	}
}

static int bq257xx_regulator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bq257xx_device *bq = dev_get_drvdata(pdev->dev.parent);
	struct bq257xx_reg_data *pdata;
	struct regulator_config cfg = {};

	device_set_of_node_from_dev(&pdev->dev, pdev->dev.parent);

	pdata = devm_kzalloc(&pdev->dev, sizeof(struct bq257xx_reg_data), GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	switch (bq->type) {
	case BQ25703A:
	case BQ25792:
		pdata->desc = bq25703_vbus_desc;
		break;
	case SC8886:
		pdata->desc = sc8886_vbus_desc;
		pdata->otg_low_max_uv = SC8886_OTG_VOLT_LOW_MAX_UV;
		break;
	case SC8886S:
		pdata->desc = sc8886s_vbus_desc;
		pdata->otg_low_max_uv = SC8886S_OTG_VOLT_LOW_MAX_UV;
		break;
	default:
		return dev_err_probe(dev, -EINVAL, "Unknown chip type\n");
	}

	platform_set_drvdata(pdev, pdata);
	bq257xx_reg_dt_parse_gpio(pdev);

	cfg.dev = &pdev->dev;
	cfg.driver_data = pdata;
	cfg.regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!cfg.regmap)
		return -ENODEV;

	pdata->bq257xx_reg = devm_regulator_register(dev, &pdata->desc, &cfg);
	if (IS_ERR(pdata->bq257xx_reg)) {
		return dev_err_probe(&pdev->dev, PTR_ERR(pdata->bq257xx_reg),
				     "error registering bq257xx regulator");
	}

	return 0;
}

static const struct platform_device_id bq257xx_reg_id[] = {
	{ .name = "bq257xx-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(platform, bq257xx_reg_id);

static struct platform_driver bq257xx_reg_driver = {
	.driver = {
		.name = "bq257xx-regulator",
	},
	.probe = bq257xx_regulator_probe,
	.id_table = bq257xx_reg_id,
};

module_platform_driver(bq257xx_reg_driver);

MODULE_DESCRIPTION("bq257xx regulator driver");
MODULE_AUTHOR("Chris Morgan <macromorgan@hotmail.com>");
MODULE_LICENSE("GPL");
