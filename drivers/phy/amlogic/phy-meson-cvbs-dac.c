// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2016 BayLibre, SAS
 * Copyright (C) 2021-2025 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (C) 2026 Amlogic, Inc.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/mfd/syscon.h>
#include <linux/nvmem-consumer.h>

enum phy_meson_cvbs_dac_reg {
	MESON_CDAC_CTRL_RESV1,
	MESON_CDAC_CTRL_RESV2,
	MESON_CDAC_VREF_ADJ,
	MESON_CDAC_RL_ADJ,
	MESON_CDAC_CLK_PHASE_SEL,
	MESON_CDAC_DRIVER_ADJ,
	MESON_CDAC_EXT_VREF_EN,
	MESON_CDAC_BIAS_C,
	MESON_VDAC_CNTL0_RESERVED,
	MESON_CDAC_GSW,
	MESON_CDAC_PWD,
	MESON_VDAC_CNTL1_RESERVED,
	MESON_CVBS_DAC_NUM_REGS
};

struct phy_meson_cvbs_dac_data {
	const struct reg_field	*reg_fields;
	u8	cdac_ctrl_resv1_enable_val;
	u8	cdac_ctrl_resv2_enable_val;
	u8	cdac_vref_adj_enable_val;
	u8	cdac_rl_adj_enable_val;
	u8	cdac_pwd_disable_val;
	u8	cdac_gsw_enable_val;
	u8	cdac_pwd_enable_val;
	u8	cdac_vdac_cntl1_reserved_val;
	bool	needs_cvbs_trimming_nvmem_cell;
	bool	own_regmap;
};

struct phy_meson_cvbs_dac_priv {
	struct device				*dev;
	struct regmap_field			*regs[MESON_CVBS_DAC_NUM_REGS];
	const struct phy_meson_cvbs_dac_data	*data;
	u8					cdac_gsw_enable_val;
};

#define MESON_CVBS_DAC_REG_FIELDS(base)\
	[MESON_CDAC_CTRL_RESV1] =	REG_FIELD(base + 0, 0, 7),	\
	[MESON_CDAC_CTRL_RESV2] =	REG_FIELD(base + 0, 8, 15),	\
	[MESON_CDAC_VREF_ADJ] =		REG_FIELD(base + 0, 16, 20),	\
	[MESON_CDAC_RL_ADJ] =		REG_FIELD(base + 0, 21, 23),	\
	[MESON_CDAC_CLK_PHASE_SEL] =	REG_FIELD(base + 0, 24, 24),	\
	[MESON_CDAC_DRIVER_ADJ] =	REG_FIELD(base + 0, 25, 25),	\
	[MESON_CDAC_EXT_VREF_EN] =	REG_FIELD(base + 0, 26, 26),	\
	[MESON_CDAC_BIAS_C] =		REG_FIELD(base + 0, 27, 27),	\
	[MESON_VDAC_CNTL0_RESERVED] =	REG_FIELD(base + 0, 28, 31),	\
	[MESON_CDAC_GSW] =		REG_FIELD(base + 4, 0, 2),	\
	[MESON_CDAC_PWD] =		REG_FIELD(base + 4, 3, 3),	\
	[MESON_VDAC_CNTL1_RESERVED] =	REG_FIELD(base + 4, 4, 31)

static const struct reg_field phy_meson_cvbs_dac_reg_fields_2f4[MESON_CVBS_DAC_NUM_REGS] = {
	MESON_CVBS_DAC_REG_FIELDS(0x2f4),
};

static const struct reg_field phy_meson_cvbs_dac_reg_fields_2ec[MESON_CVBS_DAC_NUM_REGS] = {
	MESON_CVBS_DAC_REG_FIELDS(0x2ec),
};

/*
 * The S4 VDAC registers live in the ANACTRL register area, outside of the
 * HHI register block. The node describes the two VDAC registers directly
 * (CTRL0 at 0xfe0082c0, CTRL1 at 0xfe0082c4). The CTRL0 layout matches
 * G12A, but the power down bit moved from CTRL1 bit 3 to CTRL1 bit 7.
 * CTRL1 bits 8..31 are reserved and left untouched.
 */
static const struct reg_field phy_meson_cvbs_dac_reg_fields_s4[MESON_CVBS_DAC_NUM_REGS] = {
	[MESON_CDAC_CTRL_RESV1] =	REG_FIELD(0x0, 0, 7),
	[MESON_CDAC_CTRL_RESV2] =	REG_FIELD(0x0, 8, 15),
	[MESON_CDAC_VREF_ADJ] =		REG_FIELD(0x0, 16, 20),
	[MESON_CDAC_RL_ADJ] =		REG_FIELD(0x0, 21, 23),
	[MESON_CDAC_CLK_PHASE_SEL] =	REG_FIELD(0x0, 24, 24),
	[MESON_CDAC_DRIVER_ADJ] =	REG_FIELD(0x0, 25, 25),
	[MESON_CDAC_EXT_VREF_EN] =	REG_FIELD(0x0, 26, 26),
	[MESON_CDAC_BIAS_C] =		REG_FIELD(0x0, 27, 27),
	[MESON_VDAC_CNTL0_RESERVED] =	REG_FIELD(0x0, 28, 31),
	[MESON_CDAC_GSW] =		REG_FIELD(0x4, 0, 2),
	[MESON_CDAC_PWD] =		REG_FIELD(0x4, 7, 7),
	[MESON_VDAC_CNTL1_RESERVED] =	REG_FIELD(0x4, 3, 6),
};

static const struct regmap_config phy_meson_cvbs_dac_regmap_config = {
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= 0x4,
};

static const struct phy_meson_cvbs_dac_data phy_meson8_cvbs_dac_data = {
	.reg_fields			= phy_meson_cvbs_dac_reg_fields_2f4,
	.cdac_ctrl_resv1_enable_val	= 0x1,
	.cdac_ctrl_resv2_enable_val	= 0x0,
	.cdac_vref_adj_enable_val	= 0x0,
	.cdac_rl_adj_enable_val		= 0x0,
	.cdac_pwd_disable_val		= 0x1,
	.needs_cvbs_trimming_nvmem_cell	= true,
};

static const struct phy_meson_cvbs_dac_data phy_meson_gxbb_cvbs_dac_data = {
	.reg_fields			= phy_meson_cvbs_dac_reg_fields_2f4,
	.cdac_ctrl_resv1_enable_val	= 0x1,
	.cdac_ctrl_resv2_enable_val	= 0x0,
	.cdac_vref_adj_enable_val	= 0x0,
	.cdac_rl_adj_enable_val		= 0x0,
	.cdac_pwd_disable_val		= 0x1,
	.needs_cvbs_trimming_nvmem_cell	= false,
};

static const struct phy_meson_cvbs_dac_data phy_meson_gxl_cvbs_dac_data = {
	.reg_fields			= phy_meson_cvbs_dac_reg_fields_2f4,
	.cdac_ctrl_resv1_enable_val	= 0x1,
	.cdac_ctrl_resv2_enable_val	= 0x0,
	.cdac_vref_adj_enable_val	= 0xf,
	.cdac_rl_adj_enable_val		= 0x0,
	.cdac_pwd_disable_val		= 0x1,
	.needs_cvbs_trimming_nvmem_cell	= false,
};

static const struct phy_meson_cvbs_dac_data phy_meson_g12a_cvbs_dac_data = {
	.reg_fields			= phy_meson_cvbs_dac_reg_fields_2ec,
	.cdac_ctrl_resv1_enable_val	= 0x1,
	.cdac_ctrl_resv2_enable_val	= 0x60,
	.cdac_vref_adj_enable_val	= 0x10,
	.cdac_rl_adj_enable_val		= 0x4,
	.cdac_pwd_disable_val		= 0x0,
	.needs_cvbs_trimming_nvmem_cell	= false,
};

/*
 * Vendor enable sequence (vdac_config.c): byp_bias = 1 (CTRL_RESV2),
 * clk_delay_adj = 2 (CTRL_RESV1), and the DAC is enabled by setting the
 * PWD bit. rl_adj is set to 2, vref_adj to 0 as in the vendor table.
 */
static const struct phy_meson_cvbs_dac_data phy_meson_s4_cvbs_dac_data = {
	.reg_fields			= phy_meson_cvbs_dac_reg_fields_s4,
	.cdac_ctrl_resv1_enable_val	= 0x2,
	.cdac_ctrl_resv2_enable_val	= 0x68,
	.cdac_vref_adj_enable_val	= 0x0,
	.cdac_rl_adj_enable_val		= 0x2,
	.cdac_gsw_enable_val		= 0x6,
	.cdac_pwd_enable_val		= 0x1,
	.cdac_vdac_cntl1_reserved_val	= 0xa,
	.cdac_pwd_disable_val		= 0x0,
	.needs_cvbs_trimming_nvmem_cell	= false,
	.own_regmap			= true,
};

static int phy_meson_cvbs_dac_write(struct phy_meson_cvbs_dac_priv *priv,
				    enum phy_meson_cvbs_dac_reg reg, u32 val)
{
	int ret;

	ret = regmap_field_write(priv->regs[reg], val);
	if (ret)
		dev_err(priv->dev, "Failed to write register field %d: %d\n",
			reg, ret);

	return ret;
}

static int phy_meson_cvbs_dac_power_on(struct phy *phy)
{
	struct phy_meson_cvbs_dac_priv *priv = phy_get_drvdata(phy);
	u8 gsw = priv->data->cdac_gsw_enable_val;
	int ret;

	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_CTRL_RESV1,
				       priv->data->cdac_ctrl_resv1_enable_val);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_CTRL_RESV2,
				       priv->data->cdac_ctrl_resv2_enable_val);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_VREF_ADJ,
				       priv->data->cdac_vref_adj_enable_val);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_RL_ADJ,
				       priv->data->cdac_rl_adj_enable_val);
	if (ret)
		return ret;
	if (!gsw)
		gsw = priv->cdac_gsw_enable_val;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_GSW, gsw);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_VDAC_CNTL1_RESERVED,
				       priv->data->cdac_vdac_cntl1_reserved_val);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_PWD,
				       priv->data->cdac_pwd_enable_val);
	if (ret)
		return ret;

	return 0;
}

static int phy_meson_cvbs_dac_power_off(struct phy *phy)
{
	struct phy_meson_cvbs_dac_priv *priv = phy_get_drvdata(phy);
	int ret;

	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_CTRL_RESV1, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_CTRL_RESV2, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_VREF_ADJ, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_RL_ADJ, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_GSW, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_VDAC_CNTL1_RESERVED, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_PWD,
				       priv->data->cdac_pwd_disable_val);
	if (ret)
		return ret;

	return 0;
}

static int phy_meson_cvbs_dac_init(struct phy *phy)
{
	struct phy_meson_cvbs_dac_priv *priv = phy_get_drvdata(phy);
	int ret;

	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_CLK_PHASE_SEL, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_DRIVER_ADJ, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_EXT_VREF_EN, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_CDAC_BIAS_C, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_VDAC_CNTL0_RESERVED, 0x0);
	if (ret)
		return ret;
	ret = phy_meson_cvbs_dac_write(priv, MESON_VDAC_CNTL1_RESERVED, 0x0);
	if (ret)
		return ret;

	return phy_meson_cvbs_dac_power_off(phy);
}

static const struct phy_ops phy_meson_cvbs_dac_ops = {
	.init		= phy_meson_cvbs_dac_init,
	.power_on	= phy_meson_cvbs_dac_power_on,
	.power_off	= phy_meson_cvbs_dac_power_off,
	.owner		= THIS_MODULE,
};

static u8 phy_meson_cvbs_trimming_version(u8 trimming1)
{
	if ((trimming1 & 0xf0) == 0xa0)
		return 5;
	else if ((trimming1 & 0xf0) == 0x40)
		return 2;
	else if ((trimming1 & 0xc0) == 0x80)
		return 1;
	else if ((trimming1 & 0xc0) == 0x00)
		return 0;
	else
		return 0xff;
}

static int phy_meson_cvbs_read_trimming(struct device *dev,
					struct phy_meson_cvbs_dac_priv *priv)
{
	struct nvmem_cell *cell;
	u8 *trimming;
	size_t len;

	cell = nvmem_cell_get(dev, "cvbs_trimming");
	if (IS_ERR(cell)) {
		if (PTR_ERR(cell) == -EPROBE_DEFER)
			return -EPROBE_DEFER;

		dev_warn(dev,
			 "Failed to get the 'cvbs_trimming' nvmem-cell - falling back to a default value\n");
		priv->cdac_gsw_enable_val = 0x0;
		return 0;
	}

	trimming = nvmem_cell_read(cell, &len);
	if (IS_ERR(trimming)) {
		/*
		 * TrustZone firmware may block access to the CVBS trimming
		 * data stored in the eFuse. On those devices the trimming data
		 * is stored in the u-boot environment. However, the known
		 * examples of trimming data in the u-boot environment are all
		 * zero.
		 */
		dev_dbg(dev,
			"Failed to read the 'cvbs_trimming' nvmem-cell - falling back to a default value\n");
		priv->cdac_gsw_enable_val = 0x0;
		nvmem_cell_put(cell);
		return 0;
	}

	if (len != 2) {
		dev_warn(dev,
			 "Read the 'cvbs_trimming' nvmem-cell with invalid length - falling back to a default value\n");
		priv->cdac_gsw_enable_val = 0x0;
		kfree(trimming);
		nvmem_cell_put(cell);
		return 0;
	}

	switch (phy_meson_cvbs_trimming_version(trimming[1])) {
	case 1:
	case 2:
	case 5:
		priv->cdac_gsw_enable_val = trimming[0] & 0x7;
		break;
	default:
		priv->cdac_gsw_enable_val = 0x0;
		break;
	}

	kfree(trimming);
	nvmem_cell_put(cell);

	return 0;
}

static void phy_meson_cvbs_dac_remove_lookup(void *data)
{
	struct phy *phy = data;

	phy_remove_lookup(phy, "cvbs-dac", "cvbs-dac");
}

static int phy_meson_cvbs_dac_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct phy_meson_cvbs_dac_priv *priv;
	struct phy_provider *phy_provider;
	struct device *dev = &pdev->dev;
	struct regmap *hhi;
	struct phy *phy;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;

	if (np) {
		priv->data = device_get_match_data(dev);
		if (!priv->data)
			return dev_err_probe(dev, -EINVAL,
					     "Could not find the OF match data\n");

		if (priv->data->own_regmap) {
			void __iomem *base;

			base = devm_platform_ioremap_resource(pdev, 0);
			if (IS_ERR(base))
				return dev_err_probe(dev, PTR_ERR(base),
						     "Failed to map the CVBS DAC registers\n");

			hhi = devm_regmap_init_mmio(dev, base,
						    &phy_meson_cvbs_dac_regmap_config);
			if (IS_ERR(hhi))
				return dev_err_probe(dev, PTR_ERR(hhi),
						     "Failed to create the regmap\n");
		} else {
			hhi = syscon_node_to_regmap(np->parent);
			if (IS_ERR(hhi))
				return dev_err_probe(dev, PTR_ERR(hhi),
						     "Failed to get the parent syscon\n");
		}
	} else {
		const struct platform_device_id *pdev_id;

		pdev_id = platform_get_device_id(pdev);
		if (!pdev_id)
			return dev_err_probe(dev, -EINVAL,
					     "Failed to find platform device ID\n");

		priv->data = (void *)pdev_id->driver_data;
		if (!priv->data)
			return dev_err_probe(dev, -EINVAL,
					     "Could not find the platform driver data\n");

		hhi = syscon_regmap_lookup_by_compatible("amlogic,meson-gx-hhi-sysctrl");
		if (IS_ERR(hhi))
			return dev_err_probe(dev, PTR_ERR(hhi),
					     "Failed to get the \"amlogic,meson-gx-hhi-sysctrl\" syscon\n");
	}

	ret = devm_regmap_field_bulk_alloc(dev, hhi, priv->regs,
					   priv->data->reg_fields,
					   MESON_CVBS_DAC_NUM_REGS);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to create regmap fields\n");

	if (priv->data->needs_cvbs_trimming_nvmem_cell) {
		ret = phy_meson_cvbs_read_trimming(dev, priv);
		if (ret)
			return ret;
	}

	phy = devm_phy_create(dev, np, &phy_meson_cvbs_dac_ops);
	if (IS_ERR(phy))
		return PTR_ERR(phy);

	phy_set_drvdata(phy, priv);

	if (np) {
		phy_provider = devm_of_phy_provider_register(dev,
							     of_phy_simple_xlate);
		ret = PTR_ERR_OR_ZERO(phy_provider);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to register PHY provider\n");
	} else {
		ret = phy_create_lookup(phy, "cvbs-dac", "cvbs-dac");
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to create PHY lookup\n");

		ret = devm_add_action_or_reset(dev,
					       phy_meson_cvbs_dac_remove_lookup,
					       phy);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct of_device_id phy_meson_cvbs_dac_of_match[] = {
	{
		.compatible = "amlogic,meson8-cvbs-dac",
		.data = &phy_meson8_cvbs_dac_data,
	},
	{
		.compatible = "amlogic,meson8b-cvbs-dac",
		.data = &phy_meson8_cvbs_dac_data,
	},
	{
		.compatible = "amlogic,meson-gxbb-cvbs-dac",
		.data = &phy_meson_gxbb_cvbs_dac_data,
	},
	{
		.compatible = "amlogic,meson-gxl-cvbs-dac",
		.data = &phy_meson_gxl_cvbs_dac_data,
	},
	{
		.compatible = "amlogic,meson-g12a-cvbs-dac",
		.data = &phy_meson_g12a_cvbs_dac_data,
	},
	{
		.compatible = "amlogic,meson-s4-cvbs-dac",
		.data = &phy_meson_s4_cvbs_dac_data,
	},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, phy_meson_cvbs_dac_of_match);

/*
 * The platform_device_id table is used for backwards compatibility with old
 * .dtbs which don't have a CVBS DAC node (where the VPU DRM driver registers
 * this as a platform device. Support for additional SoCs should only be added
 * to the of_device_id table above.
 */
static const struct platform_device_id phy_meson_cvbs_dac_device_ids[] = {
	{
		.name = "meson-gxbb-cvbs-dac",
		.driver_data = (kernel_ulong_t)&phy_meson_gxbb_cvbs_dac_data,
	},
	{
		.name = "meson-gxl-cvbs-dac",
		.driver_data = (kernel_ulong_t)&phy_meson_gxl_cvbs_dac_data,
	},
	{
		.name = "meson-g12a-cvbs-dac",
		.driver_data = (kernel_ulong_t)&phy_meson_g12a_cvbs_dac_data,
	},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(platform, phy_meson_cvbs_dac_device_ids);

static struct platform_driver phy_meson_cvbs_dac_driver = {
	.driver = {
		.name = "phy-meson-cvbs-dac",
		.of_match_table = phy_meson_cvbs_dac_of_match,
	},
	.id_table = phy_meson_cvbs_dac_device_ids,
	.probe = phy_meson_cvbs_dac_probe,
};
module_platform_driver(phy_meson_cvbs_dac_driver);

MODULE_AUTHOR("Martin Blumenstingl <martin.blumenstingl@googlemail.com>");
MODULE_DESCRIPTION("Amlogic Meson CVBS DAC driver");
MODULE_LICENSE("GPL");
