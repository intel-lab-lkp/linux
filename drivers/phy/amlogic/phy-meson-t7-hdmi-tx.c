// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define T7_HDMI_PHY_CTRL0		0x00
#define T7_HDMI_PHY_CTRL0_ON		0x33eb4252

#define T7_HDMI_PHY_CTRL1		0x04
#define T7_HDMI_PHY_CTRL1_CFG		GENMASK(31, 16)
#define T7_HDMI_PHY_CTRL1_CFG_ON	(0x0390 << 16)
#define T7_HDMI_PHY_CTRL1_ENABLE	GENMASK(3, 1)
#define T7_HDMI_PHY_CTRL1_SOFT_RESET	BIT(0)

#define T7_HDMI_PHY_CTRL3		0x0c
#define T7_HDMI_PHY_CTRL3_ON		0x2ab0ff3b

#define T7_HDMI_PHY_CTRL5		0x14
#define T7_HDMI_PHY_CTRL5_ON		0x3

#define T7_HDMI_PHY_RESET_CYCLES	2

struct phy_meson_t7_hdmi_tx {
	struct regmap *regmap;
};

static int phy_meson_t7_hdmi_tx_power_on(struct phy *phy)
{
	struct phy_meson_t7_hdmi_tx *priv = phy_get_drvdata(phy);
	unsigned int i;

	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL0, 0);
	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL1, T7_HDMI_PHY_CTRL1_CFG_ON);

	for (i = 0; i < T7_HDMI_PHY_RESET_CYCLES; i++) {
		regmap_write(priv->regmap, T7_HDMI_PHY_CTRL1,
			     T7_HDMI_PHY_CTRL1_CFG_ON |
			     T7_HDMI_PHY_CTRL1_ENABLE |
			     T7_HDMI_PHY_CTRL1_SOFT_RESET);
		usleep_range(2000, 2500);
		regmap_write(priv->regmap, T7_HDMI_PHY_CTRL1,
			     T7_HDMI_PHY_CTRL1_CFG_ON |
			     T7_HDMI_PHY_CTRL1_ENABLE);
		usleep_range(2000, 2500);
	}

	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL5, T7_HDMI_PHY_CTRL5_ON);
	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL0, T7_HDMI_PHY_CTRL0_ON);
	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL3, T7_HDMI_PHY_CTRL3_ON);

	return 0;
}

static int phy_meson_t7_hdmi_tx_power_off(struct phy *phy)
{
	struct phy_meson_t7_hdmi_tx *priv = phy_get_drvdata(phy);

	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL0, 0);
	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL3, 0);
	regmap_write(priv->regmap, T7_HDMI_PHY_CTRL5, 0);

	return 0;
}

static const struct phy_ops phy_meson_t7_hdmi_tx_ops = {
	.power_on	= phy_meson_t7_hdmi_tx_power_on,
	.power_off	= phy_meson_t7_hdmi_tx_power_off,
	.owner		= THIS_MODULE,
};

static const struct regmap_config phy_meson_t7_hdmi_tx_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = T7_HDMI_PHY_CTRL5,
};

static int phy_meson_t7_hdmi_tx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_meson_t7_hdmi_tx *priv;
	struct phy_provider *provider;
	void __iomem *base;
	struct phy *phy;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	priv->regmap = devm_regmap_init_mmio(dev, base,
					     &phy_meson_t7_hdmi_tx_regmap_config);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);

	phy = devm_phy_create(dev, dev->of_node, &phy_meson_t7_hdmi_tx_ops);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy), "failed to create PHY\n");

	phy_set_drvdata(phy, priv);

	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);

	return PTR_ERR_OR_ZERO(provider);
}

static const struct of_device_id phy_meson_t7_hdmi_tx_of_match[] = {
	{ .compatible = "amlogic,t7-hdmi-tx-phy" },
	{ }
};
MODULE_DEVICE_TABLE(of, phy_meson_t7_hdmi_tx_of_match);

static struct platform_driver phy_meson_t7_hdmi_tx_driver = {
	.probe	= phy_meson_t7_hdmi_tx_probe,
	.driver	= {
		.name		= "phy-meson-t7-hdmi-tx",
		.of_match_table	= phy_meson_t7_hdmi_tx_of_match,
	},
};
module_platform_driver(phy_meson_t7_hdmi_tx_driver);

MODULE_AUTHOR("Lucas Tanure <tanure@linux.com>");
MODULE_DESCRIPTION("Amlogic T7 HDMI TX PHY driver");
MODULE_LICENSE("GPL");
