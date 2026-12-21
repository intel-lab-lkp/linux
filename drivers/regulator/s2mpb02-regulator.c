// SPDX-License-Identifier: GPL-2.0-only
/*
 * Regulator driver for the Samsung S2MPB02 companion PMIC.
 */

#include <linux/bits.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>

#define S2MPB02_REG_B1CTRL1		0x0b
#define S2MPB02_REG_B1CTRL2		0x0c
#define S2MPB02_REG_B2CTRL1		0x0d
#define S2MPB02_REG_B2CTRL2		0x0e
#define S2MPB02_REG_BB1CTRL1		0x0f
#define S2MPB02_REG_BB1CTRL2		0x10
#define S2MPB02_REG_LDO1		0x1e
#define S2MPB02_REG_LDO2		0x1f
#define S2MPB02_REG_LDO3		0x20
#define S2MPB02_REG_LDO4		0x21
#define S2MPB02_REG_LDO5		0x22
#define S2MPB02_REG_LDO6		0x23
#define S2MPB02_REG_LDO7		0x24
#define S2MPB02_REG_LDO8		0x25
#define S2MPB02_REG_LDO9		0x26
#define S2MPB02_REG_LDO10		0x27
#define S2MPB02_REG_LDO11		0x28
#define S2MPB02_REG_LDO12		0x29
#define S2MPB02_REG_LDO13		0x2a
#define S2MPB02_REG_LDO14		0x2b
#define S2MPB02_REG_LDO15		0x2c
#define S2MPB02_REG_LDO16		0x2d
#define S2MPB02_REG_LDO17		0x2e
#define S2MPB02_REG_LDO18		0x2f

#define S2MPB02_BUCK_ENABLE_MASK	GENMASK(7, 6)
#define S2MPB02_LDO_VSEL_MASK		GENMASK(6, 0)
#define S2MPB02_LDO_ENABLE_MASK		BIT(7)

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
				  S2MPB02_BUCK_ENABLE_MASK, *mode);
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
	.id = (n),							\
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
	.id = 18 + (n),							\
	.ops = &s2mpb02_buck_ops,					\
	.type = REGULATOR_VOLTAGE,					\
	.owner = THIS_MODULE,						\
	.min_uV = 400000,						\
	.uV_step = 6250,						\
	.n_voltages = 256,						\
	.vsel_reg = S2MPB02_REG_B##n##CTRL2,				\
	.vsel_mask = 0xff,						\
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
		.id = 21,
		.ops = &s2mpb02_buck_ops,
		.type = REGULATOR_VOLTAGE,
		.owner = THIS_MODULE,
		.min_uV = 2600000,
		.uV_step = 12500,
		.n_voltages = 256,
		.vsel_reg = S2MPB02_REG_BB1CTRL2,
		.vsel_mask = 0xff,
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
