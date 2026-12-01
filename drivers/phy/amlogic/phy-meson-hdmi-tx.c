// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic Meson HDMI TX PHY driver
 * (Meson8/8b/8m2, GXBB / GXL / GXM / G12A)
 *
 * Copyright (C) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (C) 2026 Ronald Claveau <linux-kernel-dev@aliel.fr>
 *
 * GXBB+ support Based on meson_dw_hdmi.c:
 * Copyright (C) 2016 BayLibre, SAS
 * Author: Neil Armstrong <narmstrong@baylibre.com>
 * Copyright (C) 2015 Amlogic, Inc. All rights reserved.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/phy/phy-hdmi.h>
#include <linux/phy/phy-meson-hdmi-tx.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

/*
 * Unfortunately there is no detailed documentation available for the
 * HHI_HDMI_PHY_CNTL0 register. CTL0 and CTL1 is all we know about.
 * Magic register values in the driver below are taken from the vendor
 * BSP / kernel.
 */
#define HHI_HDMI_PHY_CNTL0	0x3a0 /* 0xe8 */
#define HHI_HDMI_PHY_CNTL1	0x3a4 /* 0xe9 */
#define  PHY_CNTL1_INIT		0x03900000
#define  PHY_INVERT		BIT(17)
#define  PHY_CNTL1_SOFT_RESET	BIT(0)
#define  PHY_CNTL1_CLOCK_EN	BIT(1)
#define  PHY_CNTL1_FIFO_EN	BIT(2)	/* GXBB and newer */
#define  PHY_CNTL1_FIFO_WR_EN	BIT(3)	/* GXBB and newer */

#define HHI_HDMI_PHY_CNTL2	0x3a8 /* 0xea */
#define HHI_HDMI_PHY_CNTL3	0x3ac /* 0xeb, GXBB and newer */
#define HHI_HDMI_PHY_CNTL4	0x3b0 /* 0xec */
#define HHI_HDMI_PHY_CNTL5	0x3b4 /* 0xed, G12A */

/* The code resets the PHY 3 times in a row */
#define PHY_RESET_COUNT		3

struct meson_hdmi_phy_rate {
	unsigned int min_rate;	/* TMDS character rate, in Hz */
	u32 cntl0;
	u32 cntl3;		/* only used if has_cntl3 */
	u32 cntl5;		/* only used if has_cntl5 */
};

struct meson_hdmi_phy_data {
	const struct meson_hdmi_phy_rate *rates;
	unsigned int num_rates;
	unsigned int max_rate;	/* Hz, TMDS character rate maximum */
	bool has_tmds_clk;	/* Meson8 only */
	bool has_cntl3;
	bool has_cntl5;
	u32 cntl0_init;
	u32 cntl1_init;
	u32 cntl1_en;		/* CNTL1 enable bits (clock, fifo, ...) */
};

struct meson_hdmi_phy {
	struct regmap *hhi;
	struct clk *tmds_clk;	/* optional, Meson8 only */
	const struct meson_hdmi_phy_data *data;
};

/* Meson8, Meson8b, Meson8m2 */
static const struct meson_hdmi_phy_rate meson8_rates[] = {
	/* 2.97Gbps */
	{ 297000000, 0x08c31e8b },
	/* below 2.97Gbps, down to 250Mbps */
	{ 25000000,  0x08c34d0b },
};

/* GXBB */
static const struct meson_hdmi_phy_rate gxbb_rates[] = {
	/* 5.94Gbps, 3.7125Gbps */
	{ 371250000, 0x33353245, 0x2100115b },
	/* 2.97Gbps */
	{ 297000000, 0x33634283, 0xb000115b },
	/* 1.485Gbps, down to 159Mbps */
	{ 15900000,  0x33632122, 0x2000115b },
};

/* GXL / GXM */
static const struct meson_hdmi_phy_rate gxl_rates[] = {
	/* 5.94Gbps, 3.7125Gbps */
	{ 371250000, 0x333d3282, 0x2136315b },
	/* 2.97Gbps */
	{ 297000000, 0x33303382, 0x2036315b },
	/* 1.485Gbps */
	{ 148500000, 0x33303362, 0x2016315b },
	/* 742.5Mbps, down to 159Mbps */
	{ 15900000,  0x33604142, 0x0016315b },
};

/* G12A */
static const struct meson_hdmi_phy_rate g12a_rates[] = {
	/* 5.94Gbps, 3.7125Gbps */
	{ 371250000, 0x37eb65c4, 0x2ab0ff3b, 0x0000080b },
	/* 2.97Gbps */
	{ 297000000, 0x33eb6262, 0x2ab0ff3b, 0x00000003 },
	/* 1.485Gbps, down to 159Mbps */
	{ 15900000,  0x33eb4242, 0x2ab0ff3b, 0x00000003 },
};

static const struct meson_hdmi_phy_data meson8_data = {
	.rates = meson8_rates,
	.num_rates = ARRAY_SIZE(meson8_rates),
	.max_rate = 297000000, /* HDMI 1.4b limited to 4k@30 */
	.has_tmds_clk = true,
	.cntl0_init = 0x08418d00,
	.cntl1_init = 0x0,
	.cntl1_en = PHY_CNTL1_CLOCK_EN,
};

static const struct meson_hdmi_phy_data gxbb_data = {
	.rates = gxbb_rates,
	.num_rates = ARRAY_SIZE(gxbb_rates),
	.max_rate  = 600000000, /* HDMI 2.0 */
	.has_cntl3 = true,
	.cntl0_init = 0x0,
	.cntl1_init = PHY_CNTL1_INIT | PHY_INVERT,
	.cntl1_en = PHY_CNTL1_CLOCK_EN | PHY_CNTL1_FIFO_EN |
		    PHY_CNTL1_FIFO_WR_EN,
};

static const struct meson_hdmi_phy_data gxl_data = {
	.rates = gxl_rates,
	.num_rates = ARRAY_SIZE(gxl_rates),
	.max_rate  = 600000000, /* HDMI 2.0 */
	.has_cntl3 = true,
	.cntl0_init = 0x0,
	.cntl1_init = PHY_CNTL1_INIT,
	.cntl1_en = PHY_CNTL1_CLOCK_EN | PHY_CNTL1_FIFO_EN |
		    PHY_CNTL1_FIFO_WR_EN,
};

static const struct meson_hdmi_phy_data g12a_data = {
	.rates = g12a_rates,
	.num_rates = ARRAY_SIZE(g12a_rates),
	.max_rate  = 600000000, /* HDMI 2.0 */
	.has_cntl3 = true,
	.has_cntl5 = true,
	.cntl0_init = 0x000b4242, /* Bandgap */
	.cntl1_init = PHY_CNTL1_INIT,
	.cntl1_en = PHY_CNTL1_CLOCK_EN | PHY_CNTL1_FIFO_EN |
		    PHY_CNTL1_FIFO_WR_EN,
};

static const struct meson_hdmi_phy_rate *
meson_hdmi_phy_find_rate(const struct meson_hdmi_phy_data *data, u64 rate)
{
	unsigned int i;

	if (rate > data->max_rate)
		return NULL;

	for (i = 0; i < data->num_rates; i++)
		if (rate >= data->rates[i].min_rate)
			return &data->rates[i];

	return NULL;
}

/* Fallback to init mode: CNTL1 first, then CNTL0 (order matters) */
static void meson_hdmi_phy_set_init_state(struct meson_hdmi_phy *priv)
{
	regmap_write(priv->hhi, HHI_HDMI_PHY_CNTL1, priv->data->cntl1_init);
	regmap_write(priv->hhi, HHI_HDMI_PHY_CNTL0, priv->data->cntl0_init);
}

static int meson_hdmi_phy_init(struct phy *phy)
{
	struct meson_hdmi_phy *priv = phy_get_drvdata(phy);
	int ret;

	/* No-op if there is no clock (GXBB and newer) */
	ret = clk_prepare_enable(priv->tmds_clk);
	if (ret)
		return ret;

	meson_hdmi_phy_set_init_state(priv);

	return 0;
}

static int meson_hdmi_phy_exit(struct phy *phy)
{
	struct meson_hdmi_phy *priv = phy_get_drvdata(phy);

	clk_disable_unprepare(priv->tmds_clk);

	return 0;
}

static int meson_hdmi_phy_configure(struct phy *phy,
				    union phy_configure_opts *opts)
{
	struct meson_hdmi_phy *priv = phy_get_drvdata(phy);
	const struct meson_hdmi_phy_rate *r;

	r = meson_hdmi_phy_find_rate(priv->data, opts->hdmi.tmds_char_rate);
	if (!r)
		return -EINVAL;

	regmap_write(priv->hhi, HHI_HDMI_PHY_CNTL0, r->cntl0);
	if (priv->data->has_cntl3)
		regmap_write(priv->hhi, HHI_HDMI_PHY_CNTL3, r->cntl3);
	if (priv->data->has_cntl5)
		regmap_write(priv->hhi, HHI_HDMI_PHY_CNTL5, r->cntl5);

	/* Disable clock, (and fifo, fifo_wr where present), release reset */
	regmap_update_bits(priv->hhi, HHI_HDMI_PHY_CNTL1,
			   priv->data->cntl1_en | PHY_CNTL1_SOFT_RESET, 0);

	return 0;
}

static int meson_hdmi_phy_validate(struct phy *phy, enum phy_mode mode,
				   int submode, union phy_configure_opts *opts)
{
	struct meson_hdmi_phy *priv = phy_get_drvdata(phy);

	if (mode != PHY_MODE_HDMI || submode != PHY_HDMI_MODE_TMDS)
		return -EINVAL;

	if (opts->hdmi.bpc != 8)
		return -EINVAL;

	if (!meson_hdmi_phy_find_rate(priv->data, opts->hdmi.tmds_char_rate))
		return -EINVAL;

	return 0;
}

static int meson_hdmi_phy_power_on(struct phy *phy)
{
	struct meson_hdmi_phy *priv = phy_get_drvdata(phy);
	u32 en = priv->data->cntl1_en;
	u32 mask = en | PHY_CNTL1_SOFT_RESET;
	int i;

	/* Reset PHY 3 times in a row */
	for (i = 0; i < PHY_RESET_COUNT; i++) {
		/* Enable and software reset */
		regmap_update_bits(priv->hhi, HHI_HDMI_PHY_CNTL1,
				   mask, mask);
		fsleep(2000);

		/* Enable and unreset */
		regmap_update_bits(priv->hhi, HHI_HDMI_PHY_CNTL1,
				   mask, en);
		fsleep(2000);
	}

	return 0;
}

static int meson_hdmi_phy_power_off(struct phy *phy)
{
	struct meson_hdmi_phy *priv = phy_get_drvdata(phy);

	meson_hdmi_phy_set_init_state(priv);

	return 0;
}

static const struct phy_ops meson_hdmi_phy_ops = {
	.init		= meson_hdmi_phy_init,
	.exit		= meson_hdmi_phy_exit,
	.configure	= meson_hdmi_phy_configure,
	.validate	= meson_hdmi_phy_validate,
	.power_on	= meson_hdmi_phy_power_on,
	.power_off	= meson_hdmi_phy_power_off,
	.owner		= THIS_MODULE,
};

static struct phy *meson_hdmi_phy_alloc(struct device *dev,
					struct device_node *provider_node,
					struct regmap *hhi,
					struct clk *tmds_clk,
					const struct meson_hdmi_phy_data *data)
{
	struct meson_hdmi_phy *priv;
	struct phy *phy;

	priv = devm_kzalloc_obj(dev, *priv);
	if (!priv)
		return ERR_PTR(-ENOMEM);

	priv->hhi = hhi;
	priv->tmds_clk = tmds_clk;
	priv->data = data;

	phy = devm_phy_create(dev, provider_node, &meson_hdmi_phy_ops);
	if (IS_ERR(phy))
		return phy;

	phy_set_drvdata(phy, priv);

	return phy;
}

/*
 * DEPRECATED: only for DTs without a "phys" property on the HDMI TX node.
 * Remove together with the fallback in meson_dw_hdmi.c.
 */
struct phy *meson_hdmi_phy_create_legacy(struct device *dev,
					 struct regmap *hhi,
					 enum meson_hdmi_phy_soc soc)
{
	static const struct meson_hdmi_phy_data *const soc_data[] = {
		[MESON_HDMI_PHY_GXBB] = &gxbb_data,
		[MESON_HDMI_PHY_GXL]  = &gxl_data,
		[MESON_HDMI_PHY_G12A] = &g12a_data,
	};

	if (soc >= ARRAY_SIZE(soc_data))
		return ERR_PTR(-EINVAL);

	return meson_hdmi_phy_alloc(dev, NULL, hhi, NULL, soc_data[soc]);
}
EXPORT_SYMBOL_GPL(meson_hdmi_phy_create_legacy);

static int meson_hdmi_phy_aux_probe(struct auxiliary_device *auxdev,
				    const struct auxiliary_device_id *id)
{
	const struct meson_hdmi_phy_data *data;
	struct device *dev = &auxdev->dev;
	struct device_node *parent_np = dev->parent->of_node;
	struct regmap *hhi;
	struct phy *phy;

	data = (const struct meson_hdmi_phy_data *)id->driver_data;
	if (!data)
		return -EINVAL;

	hhi = syscon_node_to_regmap(parent_np);
	if (IS_ERR(hhi))
		return dev_err_probe(dev, PTR_ERR(hhi),
				     "failed to get HHI regmap\n");

	phy = meson_hdmi_phy_alloc(dev, parent_np, hhi, NULL, data);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy),
				     "failed to create PHY\n");

	return 0;
}

static const struct auxiliary_device_id meson_hdmi_phy_aux_id_table[] = {
	{ .name = "meson_gx_hhi_sysctrl.gxbb-hdmi-phy", .driver_data = (kernel_ulong_t)&gxbb_data },
	{ .name = "meson_gx_hhi_sysctrl.gxl-hdmi-phy",  .driver_data = (kernel_ulong_t)&gxl_data },
	{ .name = "meson_gx_hhi_sysctrl.g12a-hdmi-phy", .driver_data = (kernel_ulong_t)&g12a_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(auxiliary, meson_hdmi_phy_aux_id_table);

static struct auxiliary_driver meson_hdmi_phy_aux_driver = {
	.probe = meson_hdmi_phy_aux_probe,
	.name = "meson-hdmi-tx-phy",
	.id_table = meson_hdmi_phy_aux_id_table,
};

static int meson_hdmi_phy_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct meson_hdmi_phy_data *data;
	struct phy_provider *phy_provider;
	struct clk *tmds_clk = NULL;
	struct regmap *hhi;
	struct phy *phy;

	data = of_device_get_match_data(dev);
	if (!data)
		return -EINVAL;

	/* The PHY node is a child of the HHI syscon */
	hhi = syscon_node_to_regmap(dev->of_node->parent);
	if (IS_ERR(hhi))
		return dev_err_probe(dev, PTR_ERR(hhi),
				     "failed to get HHI regmap\n");

	if (data->has_tmds_clk) {
		tmds_clk = devm_clk_get(dev, NULL);
		if (IS_ERR(tmds_clk))
			return dev_err_probe(dev, PTR_ERR(tmds_clk),
					     "failed to get TMDS clock\n");
	}

	phy = meson_hdmi_phy_alloc(dev, NULL, hhi, tmds_clk, data);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy),
				     "failed to create PHY\n");

	phy_provider = devm_of_phy_provider_register(&pdev->dev,
						     of_phy_simple_xlate);

	return PTR_ERR_OR_ZERO(phy_provider);
}

static const struct of_device_id meson_hdmi_phy_of_match[] = {
	{ .compatible = "amlogic,meson8-hdmi-tx-phy", .data = &meson8_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, meson_hdmi_phy_of_match);

static struct platform_driver meson_hdmi_phy_platform_driver = {
	.probe	= meson_hdmi_phy_platform_probe,
	.driver	= {
		.name		= "meson-hdmi-tx-phy",
		.of_match_table	= meson_hdmi_phy_of_match,
	},
};

static int __init meson_hdmi_phy_register(void)
{
	int ret;

	ret = auxiliary_driver_register(&meson_hdmi_phy_aux_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&meson_hdmi_phy_platform_driver);
	if (ret) {
		auxiliary_driver_unregister(&meson_hdmi_phy_aux_driver);
		return ret;
	}

	return 0;
}
module_init(meson_hdmi_phy_register);

static void __exit meson_hdmi_phy_unregister(void)
{
	platform_driver_unregister(&meson_hdmi_phy_platform_driver);
	auxiliary_driver_unregister(&meson_hdmi_phy_aux_driver);
}
module_exit(meson_hdmi_phy_unregister);

MODULE_AUTHOR("Martin Blumenstingl <martin.blumenstingl@googlemail.com>");
MODULE_DESCRIPTION("Amlogic Meson HDMI TX PHY driver");
MODULE_LICENSE("GPL v2");
