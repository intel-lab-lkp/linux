// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

#define APC_LDO_VREF_SET		0x08
#define APC_LDO_VREF			GENMASK(6, 0)
#define APC_PWR_GATE_MODE		0x18
#define APC_PWR_GATE_MODE_BHS		BIT(0)
#define APC_PWR_GATE_DLY		0x28
#define APC_PWR_GATE_DLY_MASK		GENMASK(11, 0)
#define APC_LDO_CFG			0x40
#define APC_APM_CFG			0x50
#define APC_APM_CFG_MASK		GENMASK(7, 0)
#define APC_PGSCTL_STS			0x60
#define APC_PGSCTL_STS_FSM		GENMASK(5, 4)

#define APC_PGS_SWITCH_TIMEOUT_US	10

/**
 * struct kryo_ldo_data - SoC specific LDO settings
 * @min_uV:       output at the lowest reference setting
 * @uV_step:      output change per reference step
 * @ldo_cfg:      LDO configuration
 * @apm_cfg:      cluster array power mux configuration
 * @pwr_gate_dly: power gate sequencer delays
 */
struct kryo_ldo_data {
	unsigned int min_uV;
	unsigned int uV_step;
	u32 ldo_cfg;
	u32 apm_cfg;
	u32 pwr_gate_dly;
};

/* Bypassing the LDO closes the block head switch (BHS) to the CPU rail */
static int kryo_ldo_switch(struct regmap *map, bool bhs)
{
	u32 sts;
	int ret;

	ret = regmap_update_bits(map, APC_PWR_GATE_MODE, APC_PWR_GATE_MODE_BHS,
				 bhs ? APC_PWR_GATE_MODE_BHS : 0);
	if (ret)
		return ret;

	return regmap_read_poll_timeout_atomic(map, APC_PGSCTL_STS, sts,
					       !(sts & APC_PGSCTL_STS_FSM), 1,
					       APC_PGS_SWITCH_TIMEOUT_US);
}

static int kryo_ldo_set_bypass(struct regulator_dev *rdev, bool enable)
{
	struct regmap *map = rdev_get_regmap(rdev);
	int ret;

	ret = kryo_ldo_switch(map, enable);
	if (ret) {
		dev_err(&rdev->dev, "switch to %s failed: %d\n",
			enable ? "BHS" : "LDO", ret);
		kryo_ldo_switch(map, !enable);
	}

	return ret;
}

static int kryo_ldo_get_bypass(struct regulator_dev *rdev, bool *enable)
{
	u32 val;
	int ret;

	ret = regmap_read(rdev_get_regmap(rdev), APC_PWR_GATE_MODE, &val);
	if (ret)
		return ret;

	*enable = val & APC_PWR_GATE_MODE_BHS;

	return 0;
}

static const struct regulator_ops kryo_ldo_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_bypass = kryo_ldo_set_bypass,
	.get_bypass = kryo_ldo_get_bypass,
};

static const struct regmap_config kryo_ldo_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = APC_PGSCTL_STS,
	.fast_io = true,
};

static int kryo_ldo_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct kryo_ldo_data *data;
	struct regulator_config config = { };
	struct regulator_desc *desc;
	struct regulator_dev *rdev;
	void __iomem *base;
	struct regmap *map;
	u32 val;
	int ret;

	data = of_device_get_match_data(dev);
	if (!data)
		return -EINVAL;

	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	map = devm_regmap_init_mmio(dev, base, &kryo_ldo_regmap_config);
	if (IS_ERR(map))
		return PTR_ERR(map);

	desc->name = dev_name(dev);
	desc->supply_name = "vin";
	desc->ops = &kryo_ldo_ops;
	desc->type = REGULATOR_VOLTAGE;
	desc->owner = THIS_MODULE;
	desc->min_uV = data->min_uV;
	desc->uV_step = data->uV_step;
	desc->n_voltages = FIELD_MAX(APC_LDO_VREF) + 1;
	desc->vsel_reg = APC_LDO_VREF_SET;
	desc->vsel_mask = APC_LDO_VREF;

	/*
	 * Nothing knows the voltage a bootloader left the cluster at, so
	 * start from the CPU rail.
	 */
	ret = regmap_read(map, APC_PWR_GATE_MODE, &val);
	if (ret)
		return ret;

	if (!(val & APC_PWR_GATE_MODE_BHS)) {
		dev_info(dev, "switching the cluster to the CPU rail\n");
		ret = kryo_ldo_switch(map, true);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to switch to the CPU rail\n");
	}

	regmap_write(map, APC_LDO_CFG, data->ldo_cfg);
	regmap_update_bits(map, APC_APM_CFG, APC_APM_CFG_MASK, data->apm_cfg);
	regmap_update_bits(map, APC_PWR_GATE_DLY, APC_PWR_GATE_DLY_MASK,
			   data->pwr_gate_dly);

	config.dev = dev;
	config.regmap = map;
	config.of_node = dev->of_node;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node, desc);
	if (!config.init_data)
		return -ENOMEM;

	if (!(config.init_data->constraints.valid_ops_mask &
	      REGULATOR_CHANGE_BYPASS))
		dev_warn(dev, "no regulator-allow-bypass, the cluster stays on the CPU rail\n");

	rdev = devm_regulator_register(dev, desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to register the LDO\n");

	return 0;
}

static const struct kryo_ldo_data msm8996_kryo_ldo_data = {
	.min_uV = 325285,
	.uV_step = 4466,
	.ldo_cfg = 0xf1f0e471,
	.apm_cfg = 0,
	.pwr_gate_dly = 0x101,
};

static const struct of_device_id kryo_ldo_match_table[] = {
	{ .compatible = "qcom,msm8996-kryo-ldo", .data = &msm8996_kryo_ldo_data },
	{ }
};
MODULE_DEVICE_TABLE(of, kryo_ldo_match_table);

static struct platform_driver kryo_ldo_driver = {
	.probe = kryo_ldo_probe,
	.driver = {
		.name = "qcom-kryo-ldo",
		.of_match_table = kryo_ldo_match_table,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};
module_platform_driver(kryo_ldo_driver);

MODULE_DESCRIPTION("Qualcomm Kryo CPU cluster LDO driver");
MODULE_LICENSE("GPL");
