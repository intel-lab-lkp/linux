// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020-2026 System on Chip engineering, S.L.
 * Copyright (c) 2026 Linutronix GmbH
 * Author: Vasilij Strassheim <v.strassheim@linutronix.de>
 */

#include <linux/bitfield.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/string.h>

#include <net/dsa.h>

#include "soce-swip.h"

#define SWIP_IDENT_BASE_OFFSET			0x0000
#define SWIP_IDENT_SIZE				0x0050
#define SWIP_LIC_FEATURES_OFFSET		0x0004
#define SWIP_LIC_FEATURES_NUM_PORTS_MASK	GENMASK(31, 27)
#define SWIP_IMPL_FEATURES0_OFFSET		0x000c
#define SWIP_IMPL_FEATURES0_NUM_PORTS_MASK	GENMASK(31, 27)
#define SWIP_IMPL_FEATURES0_STP			BIT(20)
#define SWIP_IMPL_FEATURES0_DSA			BIT(23)
#define SWIP_MIN_NUM_PORTS			3

#define SWIP_DSA_BASE_OFFSET			0x1200
#define SWIP_DSA_SIZE				0x0044
#define SWIP_TAG_ALL_FRAMES_CTRL_OFFSET		0x001c
#define SWIP_TAG_ALL_FRAMES_CTRL_ENABLE		BIT(0)
#define SWIP_CUSTOM_RULES_TAGGING_OFFSET	0x0020
#define SWIP_CUSTOM_RULES_TAGGING_ENABLE	BIT(0)

#define SWIP_PORTS_BASE_OFFSET			0x3000
#define SWIP_PORTS_SIZE				0x0014
#define SWIP_PORTS_SELECTOR_OFFSET		0x0000
#define SWIP_PORTS_SELECTOR_PORT_MASK		GENMASK(7, 0)
#define SWIP_PORTS_CTRL_OFFSET			0x0004
#define SWIP_PORTS_CTRL_INGR_EN			BIT(0)
#define SWIP_PORTS_CTRL_EGR_EN			BIT(1)

#define SWIP_STP_BASE_OFFSET			0x0f00
#define SWIP_STP_SIZE				0x0040
#define SWIP_STP_CTRL_OFFSET			0x0000
#define SWIP_STP_CTRL_ENABLE			BIT(0)

static void __iomem *swip_ioremap(struct device *dev,
				  const struct resource *parent,
				  resource_size_t offset, resource_size_t size,
				  const char *name)
{
	struct resource res = {
		.name = name,
		.flags = IORESOURCE_MEM,
	};

	if (!size || offset >= resource_size(parent) ||
	    size > resource_size(parent) - offset) {
		dev_err(dev, "%s registers exceed parent resource\n", name);
		return ERR_PTR(-EINVAL);
	}

	res.start = parent->start + offset;
	res.end = res.start + size - 1;

	return devm_ioremap_resource(dev, &res);
}

static int swip_identify(struct device *dev, void __iomem *base,
			 struct swip_priv *priv)
{
	u32 implemented_ports;
	u32 licensed_ports;
	u32 regval;

	regval = readl(base + SWIP_LIC_FEATURES_OFFSET);
	licensed_ports = FIELD_GET(SWIP_LIC_FEATURES_NUM_PORTS_MASK, regval);
	regval = readl(base + SWIP_IMPL_FEATURES0_OFFSET);
	if (!(regval & SWIP_IMPL_FEATURES0_DSA))
		return dev_err_probe(dev, -ENODEV,
				     "core does not implement DSA\n");

	implemented_ports =
		FIELD_GET(SWIP_IMPL_FEATURES0_NUM_PORTS_MASK, regval);
	if (!licensed_ports || licensed_ports > SWIP_MAX_NUM_PORTS ||
	    implemented_ports < SWIP_MIN_NUM_PORTS ||
	    implemented_ports > licensed_ports)
		return dev_err_probe(dev, -EINVAL,
				     "invalid port counts\n");

	priv->features.num_ports = implemented_ports;
	priv->features.stp = regval & SWIP_IMPL_FEATURES0_STP;

	return 0;
}

static void swip_phylink_get_caps(struct dsa_switch *ds, int port,
				  struct phylink_config *config)
{
	struct dsa_port *dp = dsa_to_port(ds, port);
	phy_interface_t mode;
	int ret;

	ret = of_get_phy_mode(dp->dn, &mode);
	if (ret)
		return;

	if (phy_interface_mode_is_rgmii(mode))
		phy_interface_set_rgmii(config->supported_interfaces);
	else
		__set_bit(mode, config->supported_interfaces);

	config->mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE;

	switch (mode) {
	case PHY_INTERFACE_MODE_MII:
		config->mac_capabilities |= MAC_10 | MAC_100;
		break;
	case PHY_INTERFACE_MODE_GMII:
		config->mac_capabilities |= MAC_10 | MAC_100 | MAC_1000;
		break;
	case PHY_INTERFACE_MODE_RMII:
		config->mac_capabilities |= MAC_10 | MAC_100;
		break;
	default:
		if (phy_interface_mode_is_rgmii(mode))
			config->mac_capabilities |= MAC_10 | MAC_100 | MAC_1000;
		break;
	}
}

static void swip_enable_tagging(struct swip_dsa_local *local)
{
	void __iomem *base = local->dsa;
	u32 regval;

	/* Enabling "All Frames" tagging isolates user ports by forwarding
	 * their complete ingress traffic only to the CPU port.
	 */
	regval = readl(base + SWIP_TAG_ALL_FRAMES_CTRL_OFFSET);
	regval |= SWIP_TAG_ALL_FRAMES_CTRL_ENABLE;
	writel(regval, base + SWIP_TAG_ALL_FRAMES_CTRL_OFFSET);

	/* "All Frames" tagging needs the active custom tagging mechanism. */
	regval = readl(base + SWIP_CUSTOM_RULES_TAGGING_OFFSET);
	regval |= SWIP_CUSTOM_RULES_TAGGING_ENABLE;
	writel(regval, base + SWIP_CUSTOM_RULES_TAGGING_OFFSET);
}

static void swip_disable_tagging(struct swip_dsa_local *local)
{
	void __iomem *base = local->dsa;
	u32 regval;

	regval = readl(base + SWIP_TAG_ALL_FRAMES_CTRL_OFFSET);
	regval &= ~SWIP_TAG_ALL_FRAMES_CTRL_ENABLE;
	writel(regval, base + SWIP_TAG_ALL_FRAMES_CTRL_OFFSET);

	regval = readl(base + SWIP_CUSTOM_RULES_TAGGING_OFFSET);
	regval &= ~SWIP_CUSTOM_RULES_TAGGING_ENABLE;
	writel(regval, base + SWIP_CUSTOM_RULES_TAGGING_OFFSET);
}

static void swip_stp_disable(struct swip_dsa_local *local)
{
	void __iomem *base = local->stp;
	u32 regval;

	regval = readl(base + SWIP_STP_CTRL_OFFSET);
	regval &= ~SWIP_STP_CTRL_ENABLE;
	writel(regval, base + SWIP_STP_CTRL_OFFSET);
}

static void swip_port_select(struct swip_dsa_local *local, int port)
{
	writel(FIELD_PREP(SWIP_PORTS_SELECTOR_PORT_MASK, port),
	       local->ports + SWIP_PORTS_SELECTOR_OFFSET);
}

static void swip_port_set_enabled(struct swip_dsa_local *local, int port,
				  bool enabled)
{
	void __iomem *base = local->ports;
	u32 regval;

	swip_port_select(local, port);

	regval = readl(base + SWIP_PORTS_CTRL_OFFSET);
	if (enabled)
		regval |= SWIP_PORTS_CTRL_INGR_EN | SWIP_PORTS_CTRL_EGR_EN;
	else
		regval &= ~(SWIP_PORTS_CTRL_INGR_EN | SWIP_PORTS_CTRL_EGR_EN);
	writel(regval, base + SWIP_PORTS_CTRL_OFFSET);
}

static int swip_port_enable(struct dsa_switch *ds, int port,
			    struct phy_device *phy)
{
	struct swip_priv *priv = ds->priv;

	swip_port_set_enabled(&priv->local, port, true);

	return 0;
}

static void swip_port_disable(struct dsa_switch *ds, int port)
{
	struct swip_priv *priv = ds->priv;

	swip_port_set_enabled(&priv->local, port, false);
}

static int swip_setup(struct dsa_switch *ds)
{
	struct swip_priv *priv = ds->priv;
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, ds)
		swip_port_set_enabled(&priv->local, dp->index, false);

	/* Unconfigured hardware STP blocks frame forwarding. */
	if (priv->features.stp)
		swip_stp_disable(&priv->local);

	swip_enable_tagging(&priv->local);

	return 0;
}

static void swip_teardown(struct dsa_switch *ds)
{
	struct swip_priv *priv = ds->priv;
	struct swip_dsa_local *local;

	local = &priv->local;

	swip_disable_tagging(local);
}

static enum dsa_tag_protocol swip_get_tag_protocol(struct dsa_switch *ds,
						   int port,
						   enum dsa_tag_protocol mprop)
{
	return DSA_TAG_PROTO_SDSA;
}

static const struct dsa_switch_ops swip_switch_ops = {
	.get_tag_protocol	= swip_get_tag_protocol,
	.setup			= swip_setup,
	.teardown		= swip_teardown,
	.phylink_get_caps	= swip_phylink_get_caps,
	.port_enable		= swip_port_enable,
	.port_disable		= swip_port_disable,
};

static int swip_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct platform_device *parent;
	struct swip_dsa_local *local;
	struct swip_priv *priv;
	struct dsa_switch *ds;
	struct resource *res;
	void __iomem *base;
	int ret;

	parent = to_platform_device(dev->parent);
	res = platform_get_resource(parent, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	ds = &priv->ds;
	ds->dev = dev;
	ds->priv = priv;

	base = swip_ioremap(dev, res, SWIP_IDENT_BASE_OFFSET,
			    SWIP_IDENT_SIZE, "ident");
	if (IS_ERR(base))
		return PTR_ERR(base);
	ret = swip_identify(dev, base, priv);
	if (ret)
		return ret;

	local = &priv->local;
	local->dsa = swip_ioremap(dev, res, SWIP_DSA_BASE_OFFSET,
				  SWIP_DSA_SIZE, "dsa");
	if (IS_ERR(local->dsa))
		return PTR_ERR(local->dsa);
	local->ports = swip_ioremap(dev, res, SWIP_PORTS_BASE_OFFSET,
				    SWIP_PORTS_SIZE, "ports");
	if (IS_ERR(local->ports))
		return PTR_ERR(local->ports);
	if (priv->features.stp) {
		local->stp = swip_ioremap(dev, res, SWIP_STP_BASE_OFFSET,
					  SWIP_STP_SIZE, "stp");
		if (IS_ERR(local->stp))
			return PTR_ERR(local->stp);
	}

	ds->ops = &swip_switch_ops;
	ds->num_ports = priv->features.num_ports;

	dev_set_drvdata(dev, priv);

	ret = dsa_register_switch(ds);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register DSA switch\n");

	dev_info(dev, "probed SoC-e switch with %u ports\n",
		 priv->features.num_ports);

	return 0;
}

static void swip_remove(struct platform_device *pdev)
{
	struct swip_priv *priv = platform_get_drvdata(pdev);

	if (!priv)
		return;

	dsa_unregister_switch(&priv->ds);
	platform_set_drvdata(pdev, NULL);
}

static void swip_shutdown(struct platform_device *pdev)
{
	struct swip_priv *priv = platform_get_drvdata(pdev);

	if (!priv)
		return;

	dsa_switch_shutdown(&priv->ds);
	platform_set_drvdata(pdev, NULL);
}

static const struct of_device_id swip_of_match[] = {
	{ .compatible = "soce,swip-switch-00-04-0c-10" },
	{ /* sentinel */ }
};

static struct platform_driver swip_driver = {
	.probe = swip_probe,
	.remove = swip_remove,
	.shutdown = swip_shutdown,
	.driver = {
		.name = "soce-switch",
		.of_match_table = swip_of_match,
	},
};

module_platform_driver(swip_driver);
MODULE_DEVICE_TABLE(of, swip_of_match);
MODULE_AUTHOR("Vasilij Strassheim <v.strassheim@linutronix.de>");
MODULE_DESCRIPTION("SoC-e SWIP DSA switch driver");
MODULE_LICENSE("GPL");
