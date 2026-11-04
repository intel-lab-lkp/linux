// SPDX-License-Identifier: GPL-2.0-only
/*
 * linux/drivers/regulator/aat2870-regulator.c
 *
 * Copyright (c) 2011, NVIDIA Corporation.
 * Author: Jin Park <jinyoungp@nvidia.com>
 */

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/mfd/aat2870.h>
#include <linux/regulator/of_regulator.h>

#define AAT2870_LDO_AB_A_MASK    GENMASK(7, 4)
#define AAT2870_LDO_AB_B_MASK    GENMASK(3, 0)
#define AAT2870_LDO_CD_C_MASK    GENMASK(7, 4)
#define AAT2870_LDO_CD_D_MASK    GENMASK(3, 0)

/* Device IDs */
enum aat2870_regulator_id {
	AAT2870_ID_LDOA,
	AAT2870_ID_LDOB,
	AAT2870_ID_LDOC,
	AAT2870_ID_LDOD
};

static int aat2870_ldo_set_voltage_sel(struct regulator_dev *rdev,
				       unsigned selector)
{
	struct aat2870_data *aat2870 = rdev_get_drvdata(rdev);
	const struct regulator_desc *rdesc = rdev->desc;

	return aat2870->update(aat2870, rdesc->vsel_reg, rdesc->vsel_mask,
			       (selector << __ffs(rdesc->vsel_mask)) & rdesc->vsel_mask);
}

static int aat2870_ldo_get_voltage_sel(struct regulator_dev *rdev)
{
	struct aat2870_data *aat2870 = rdev_get_drvdata(rdev);
	const struct regulator_desc *rdesc = rdev->desc;
	u8 val;
	int ret;

	ret = aat2870->read(aat2870, rdesc->vsel_reg, &val);
	if (ret)
		return ret;

	return (val & rdesc->vsel_mask) >> __ffs(rdesc->vsel_mask);
}

static int aat2870_ldo_enable(struct regulator_dev *rdev)
{
	struct aat2870_data *aat2870 = rdev_get_drvdata(rdev);
	const struct regulator_desc *rdesc = rdev->desc;

	return aat2870->update(aat2870, rdesc->enable_reg, rdesc->enable_mask,
			       rdesc->enable_mask);
}

static int aat2870_ldo_disable(struct regulator_dev *rdev)
{
	struct aat2870_data *aat2870 = rdev_get_drvdata(rdev);
	const struct regulator_desc *rdesc = rdev->desc;

	return aat2870->update(aat2870, rdesc->enable_reg, rdesc->enable_mask, 0);
}

static int aat2870_ldo_is_enabled(struct regulator_dev *rdev)
{
	struct aat2870_data *aat2870 = rdev_get_drvdata(rdev);
	const struct regulator_desc *rdesc = rdev->desc;
	u8 val;
	int ret;

	ret = aat2870->read(aat2870, rdesc->enable_reg, &val);
	if (ret)
		return ret;

	return (val & rdesc->enable_mask) >> __ffs(rdesc->enable_mask);
}

static const struct regulator_ops aat2870_ldo_ops = {
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_ascend,
	.set_voltage_sel = aat2870_ldo_set_voltage_sel,
	.get_voltage_sel = aat2870_ldo_get_voltage_sel,
	.enable = aat2870_ldo_enable,
	.disable = aat2870_ldo_disable,
	.is_enabled = aat2870_ldo_is_enabled,
};

static const unsigned int aat2870_ldo_voltages[] = {
	1200000, 1300000, 1500000, 1600000,
	1800000, 2000000, 2200000, 2500000,
	2600000, 2700000, 2800000, 2900000,
	3000000, 3100000, 3200000, 3300000,
};

#define AAT2870_LDO(ids, match, vsel, vmask) {		\
	.name = #ids,					\
	.of_match = (match),				\
	.supply_name = "in-ldo",			\
	.id = AAT2870_ID_##ids,				\
	.n_voltages = ARRAY_SIZE(aat2870_ldo_voltages),	\
	.volt_table = aat2870_ldo_voltages,		\
	.ops = &aat2870_ldo_ops,			\
	.type = REGULATOR_VOLTAGE,			\
	.owner = THIS_MODULE,				\
	.vsel_reg = (vsel),				\
	.vsel_mask = (vmask),				\
	.enable_reg = AAT2870_LDO_EN,			\
	.enable_mask = BIT(AAT2870_ID_##ids),		\
}

static const struct regulator_desc aat2870_regulators[] = {
	AAT2870_LDO(LDOA, "ldo-a", AAT2870_LDO_AB, AAT2870_LDO_AB_A_MASK),
	AAT2870_LDO(LDOB, "ldo-b", AAT2870_LDO_AB, AAT2870_LDO_AB_B_MASK),
	AAT2870_LDO(LDOC, "ldo-c", AAT2870_LDO_CD, AAT2870_LDO_CD_C_MASK),
	AAT2870_LDO(LDOD, "ldo-d", AAT2870_LDO_CD, AAT2870_LDO_CD_D_MASK),
};

static int aat2870_regulator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = { };
	struct regulator_dev *rdev;

	config.dev = dev;
	config.driver_data = dev_get_drvdata(dev->parent);

	for (int i = 0; i < ARRAY_SIZE(aat2870_regulators); i++) {
		rdev = devm_regulator_register(dev, &aat2870_regulators[i], &config);
		if (IS_ERR(rdev)) {
			return dev_err_probe(dev, PTR_ERR(rdev),
					     "Failed to register regulator %s\n",
					     aat2870_regulators[i].name);
		}
	}

	return 0;
}

static const struct of_device_id aat2870_regulator_match_table[] = {
	{ .compatible = "skyworks,aat2870-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, aat2870_regulator_match_table);

static struct platform_driver aat2870_regulator_driver = {
	.driver = {
		.name	= "aat2870-regulator",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.of_match_table = aat2870_regulator_match_table,
	},
	.probe	= aat2870_regulator_probe,
};

static int __init aat2870_regulator_init(void)
{
	return platform_driver_register(&aat2870_regulator_driver);
}
subsys_initcall(aat2870_regulator_init);

static void __exit aat2870_regulator_exit(void)
{
	platform_driver_unregister(&aat2870_regulator_driver);
}
module_exit(aat2870_regulator_exit);

MODULE_DESCRIPTION("AnalogicTech AAT2870 Regulator");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jin Park <jinyoungp@nvidia.com>");
MODULE_ALIAS("platform:aat2870-regulator");
