// SPDX-License-Identifier: GPL-2.0-only
/*
 * Regulator driver for the Samsung S2MPB02 companion PMIC.
 */

#include <linux/array_size.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/device/devres.h>
#include <linux/err.h>
#include <linux/mfd/samsung/s2mpb02.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>

static const struct regulator_ops s2mpb02_ldo_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
};

static int s2mpb02_buck_enable(struct regulator_dev *rdev)
{
	const unsigned int *mode = rdev_get_drvdata(rdev);

	return regmap_update_bits(rdev->regmap, rdev->desc->enable_reg,
				  rdev->desc->enable_mask, *mode);
}

static const struct regulator_ops s2mpb02_buck_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.enable = s2mpb02_buck_enable,
	.disable = regulator_disable_regmap,
};

#define S2MPB02_LDO(n, step) {						\
	.name = "LDO" #n,						\
	.of_match = "ldo" #n,						\
	.regulators_node = "regulators",				\
	.id = S2MPB02_LDO##n,						\
	.ops = &s2mpb02_ldo_ops,					\
	.type = REGULATOR_VOLTAGE,					\
	.owner = THIS_MODULE,						\
	.min_uV = 600000,						\
	.uV_step = (step),						\
	.n_voltages = 128,						\
	.vsel_reg = S2MPB02_REG_LDO##n,					\
	.vsel_mask = S2MPB02_LDO_VSEL_MASK,				\
	.enable_reg = S2MPB02_REG_LDO##n,				\
	.enable_mask = S2MPB02_LDO_ENABLE_MASK,				\
	.ramp_delay = 12000,						\
	.enable_time = 180,						\
}

#define S2MPB02_BUCK(n) {						\
	.name = "BUCK" #n,						\
	.of_match = "buck" #n,						\
	.regulators_node = "regulators",				\
	.id = S2MPB02_BUCK##n,						\
	.ops = &s2mpb02_buck_ops,					\
	.type = REGULATOR_VOLTAGE,					\
	.owner = THIS_MODULE,						\
	.min_uV = 400000,						\
	.uV_step = 6250,						\
	.n_voltages = 256,						\
	.vsel_reg = S2MPB02_REG_B##n##CTRL2,				\
	.vsel_mask = S2MPB02_BUCK_VSEL_MASK,				\
	.enable_reg = S2MPB02_REG_B##n##CTRL1,				\
	.enable_mask = S2MPB02_BUCK_ENABLE_MASK,			\
	.ramp_delay = 12000,						\
	.enable_time = 100,						\
}

static const struct regulator_desc s2mpb02_regulators[] = {
	S2MPB02_BUCK(1),
	S2MPB02_BUCK(2),
	{
		.name = "BB1",
		.of_match = "bb1",
		.regulators_node = "regulators",
		.id = S2MPB02_BB1,
		.ops = &s2mpb02_buck_ops,
		.type = REGULATOR_VOLTAGE,
		.owner = THIS_MODULE,
		.min_uV = 2600000,
		.uV_step = 12500,
		.n_voltages = 256,
		.vsel_reg = S2MPB02_REG_BB1CTRL2,
		.vsel_mask = S2MPB02_BUCK_VSEL_MASK,
		.enable_reg = S2MPB02_REG_BB1CTRL1,
		.enable_mask = S2MPB02_BUCK_ENABLE_MASK,
		.ramp_delay = 12000,
		.enable_time = 210,
	},
	S2MPB02_LDO(1, 12500),
	S2MPB02_LDO(2, 12500),
	S2MPB02_LDO(3, 12500),
	S2MPB02_LDO(4, 12500),
	S2MPB02_LDO(5, 12500),
	S2MPB02_LDO(6, 25000),
	S2MPB02_LDO(7, 25000),
	S2MPB02_LDO(8, 25000),
	S2MPB02_LDO(9, 25000),
	S2MPB02_LDO(10, 25000),
	S2MPB02_LDO(11, 25000),
	S2MPB02_LDO(12, 25000),
	S2MPB02_LDO(13, 25000),
	S2MPB02_LDO(14, 25000),
	S2MPB02_LDO(15, 25000),
	S2MPB02_LDO(16, 25000),
	S2MPB02_LDO(17, 25000),
	S2MPB02_LDO(18, 25000),
};

static int s2mpb02_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = { .dev = dev->parent };
	struct regulator_dev *rdev;
	unsigned int i;
	int ret;

	config.regmap = dev_get_regmap(dev->parent, NULL);
	if (!config.regmap)
		return dev_err_probe(dev, -ENODEV, "Missing PMIC regmap\n");

	for (i = 0; i < ARRAY_SIZE(s2mpb02_regulators); i++) {
		const struct regulator_desc *desc = &s2mpb02_regulators[i];

		config.driver_data = NULL;
		if (desc->ops == &s2mpb02_buck_ops) {
			unsigned int *mode;

			mode = devm_kmalloc_obj(dev, *mode);
			if (!mode)
				return -ENOMEM;

			ret = regmap_read(config.regmap, desc->enable_reg, mode);
			if (ret)
				return dev_err_probe(dev, ret, "Failed to read %s mode\n",
						     desc->name);

			/*
			 * Disabling clears both mode bits. Setting both bits on
			 * enable would force a PWREN-controlled rail on even
			 * when the SoC deasserts PWREN during sleep.
			 */
			*mode &= desc->enable_mask;
			if (!*mode)
				*mode = desc->enable_mask;
			config.driver_data = mode;
		}

		rdev = devm_regulator_register(dev, desc, &config);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev),
					     "failed to register %s\n",
					     desc->name);
	}

	return 0;
}

static const struct platform_device_id s2mpb02_id[] = {
	{ .name = "s2mpb02-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(platform, s2mpb02_id);

static struct platform_driver s2mpb02_driver = {
	.driver = {
		.name = "s2mpb02-regulator",
	},
	.probe = s2mpb02_probe,
	.id_table = s2mpb02_id,
};
module_platform_driver(s2mpb02_driver);

MODULE_AUTHOR("Jiang Tianyou <jiangtianyou189@gmail.com>");
MODULE_DESCRIPTION("Samsung S2MPB02 regulator driver");
MODULE_LICENSE("GPL");
