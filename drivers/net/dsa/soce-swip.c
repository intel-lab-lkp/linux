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
#define SWIP_IMPL_FEATURES0_PORT_VLAN		BIT(9)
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

#define SWIP_VLAN_BASE_OFFSET			0x0d00
#define SWIP_VLAN_SIZE				0x0044
#define SWIP_VLAN_CTRL_OFFSET			0x0000
#define SWIP_VLAN_CTRL_ENABLE			BIT(0)
#define SWIP_VLAN_RESET_OFFSET			0x0004
#define SWIP_VLAN_RESET_CMD			BIT(0)
#define SWIP_VLAN_PORT_SEL_OFFSET		0x0010
#define SWIP_VLAN_PORT_SEL_PORT_MASK		GENMASK(7, 0)
#define SWIP_VLAN_PORT_MODE_OFFSET		0x0014
#define SWIP_VLAN_PORT_MODE_HYBRID		0x2
#define SWIP_VLAN_PORT_TYPE_OFFSET		0x0018
#define SWIP_VLAN_PORT_TYPE_UNAWARE		0x0
#define SWIP_VLAN_PORT_VLAN_OFFSET		0x001c
#define SWIP_VLAN_PORT_VLAN_PVID_MASK		GENMASK(11, 0)
#define SWIP_VLAN_PORT_INGR_FILTER_OFFSET	0x0020
#define SWIP_VLAN_PORT_INGR_ACCEPT_OFFSET	0x0024
#define SWIP_VLAN_PORT_INGR_ACCEPT_ALL		0x0
#define SWIP_VLAN_PORT_EGR_TAG_OFFSET		0x0028
#define SWIP_VLAN_PORT_EGR_TAG_MASK		GENMASK(1, 0)
#define SWIP_VLAN_PORT_EGR_TAG_UNTAG_PORT	0x0
#define SWIP_VLAN_VID_SEL_OFFSET		0x002c
#define SWIP_VLAN_VID_SEL_VID_MASK		GENMASK(11, 0)
#define SWIP_VLAN_MEMBER_CTRL_OFFSET		0x0030
#define SWIP_VLAN_MEMBER_CTRL_WRITE		BIT(0)
#define SWIP_VLAN_MEMBER_PORTS_OFFSET		0x0034
#define SWIP_VLAN_UNTAG_CTRL_OFFSET		0x003c
#define SWIP_VLAN_UNTAG_CTRL_WRITE		BIT(0)
#define SWIP_VLAN_UNTAG_PORTS_OFFSET		0x0040
#define SWIP_VLAN_CMD_TIMEOUT_US		1000
#define SWIP_STANDALONE_PVID			1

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
	priv->features.port_vlan = regval & SWIP_IMPL_FEATURES0_PORT_VLAN;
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

static void swip_vlan_set_enabled(struct swip_dsa_local *local, bool enabled)
{
	void __iomem *base = local->vlan;
	u32 regval;

	regval = readl(base + SWIP_VLAN_CTRL_OFFSET);
	if (enabled)
		regval |= SWIP_VLAN_CTRL_ENABLE;
	else
		regval &= ~SWIP_VLAN_CTRL_ENABLE;
	writel(regval, base + SWIP_VLAN_CTRL_OFFSET);
}

static int swip_vlan_reset(struct swip_dsa_local *local)
{
	void __iomem *base = local->vlan;
	u32 regval;

	writel(SWIP_VLAN_RESET_CMD, base + SWIP_VLAN_RESET_OFFSET);

	return readl_poll_timeout(base + SWIP_VLAN_RESET_OFFSET,
				  regval, !(regval & SWIP_VLAN_RESET_CMD), 10,
				  SWIP_VLAN_CMD_TIMEOUT_US);
}

static int swip_vlan_wait_for_write(struct swip_dsa_local *local, u32 offset,
				    u32 mask)
{
	void __iomem *base = local->vlan;
	u32 regval;

	return readl_poll_timeout(base + offset, regval,
				  !(regval & mask), 10,
				  SWIP_VLAN_CMD_TIMEOUT_US);
}

static void swip_vlan_select_port(struct swip_dsa_local *local, int port)
{
	writel(FIELD_PREP(SWIP_VLAN_PORT_SEL_PORT_MASK, port),
	       local->vlan + SWIP_VLAN_PORT_SEL_OFFSET);
}

static void swip_vlan_select_vid(struct swip_dsa_local *local, u16 vid)
{
	writel(FIELD_PREP(SWIP_VLAN_VID_SEL_VID_MASK, vid),
	       local->vlan + SWIP_VLAN_VID_SEL_OFFSET);
}

static void swip_vlan_config_port(struct swip_priv *priv, int port)
{
	struct swip_dsa_local *local = &priv->local;
	void __iomem *base = local->vlan;
	u32 regval;

	swip_vlan_select_port(local, port);
	writel(SWIP_VLAN_PORT_MODE_HYBRID, base + SWIP_VLAN_PORT_MODE_OFFSET);
	writel(SWIP_VLAN_PORT_TYPE_UNAWARE, base + SWIP_VLAN_PORT_TYPE_OFFSET);
	writel(FIELD_PREP(SWIP_VLAN_PORT_VLAN_PVID_MASK,
			  SWIP_STANDALONE_PVID),
	       base + SWIP_VLAN_PORT_VLAN_OFFSET);
	writel(0, base + SWIP_VLAN_PORT_INGR_FILTER_OFFSET);
	writel(SWIP_VLAN_PORT_INGR_ACCEPT_ALL,
	       base + SWIP_VLAN_PORT_INGR_ACCEPT_OFFSET);

	regval = readl(base + SWIP_VLAN_PORT_EGR_TAG_OFFSET);
	regval &= ~SWIP_VLAN_PORT_EGR_TAG_MASK;
	regval |= FIELD_PREP(SWIP_VLAN_PORT_EGR_TAG_MASK,
			     SWIP_VLAN_PORT_EGR_TAG_UNTAG_PORT);
	writel(regval, base + SWIP_VLAN_PORT_EGR_TAG_OFFSET);
}

static int swip_vlan_write_entry(struct swip_priv *priv, u16 vid)
{
	struct swip_dsa_local *local = &priv->local;
	void __iomem *base = local->vlan;
	struct dsa_port *dp;
	u32 standalone = 0;
	u32 cpu_ports;
	u32 untagged;
	u32 members;
	int ret;

	cpu_ports = dsa_cpu_ports(&priv->ds);
	/* Bridge VLAN deletion must not remove standalone membership. */
	if (vid == SWIP_STANDALONE_PVID) {
		dsa_switch_for_each_user_port(dp, &priv->ds) {
			if (!dsa_port_bridge_dev_get(dp))
				standalone |= BIT(dp->index);
		}
	}
	members = priv->vlan_members[vid] | standalone;
	/* CPU membership preserves VLAN delivery to the conduit. */
	if (members)
		members |= cpu_ports;
	/* Explicit VLAN configuration takes precedence over default untagging. */
	untagged = standalone & ~priv->vlan_members[vid] & ~cpu_ports;

	/* A timed-out command may still be using the shared VID selector. */
	ret = swip_vlan_wait_for_write(local, SWIP_VLAN_MEMBER_CTRL_OFFSET,
				       SWIP_VLAN_MEMBER_CTRL_WRITE);
	if (ret)
		return ret;
	ret = swip_vlan_wait_for_write(local, SWIP_VLAN_UNTAG_CTRL_OFFSET,
				       SWIP_VLAN_UNTAG_CTRL_WRITE);
	if (ret)
		return ret;

	swip_vlan_select_vid(local, vid);
	writel(members, base + SWIP_VLAN_MEMBER_PORTS_OFFSET);
	writel(SWIP_VLAN_MEMBER_CTRL_WRITE,
	       base + SWIP_VLAN_MEMBER_CTRL_OFFSET);
	ret = swip_vlan_wait_for_write(local, SWIP_VLAN_MEMBER_CTRL_OFFSET,
				       SWIP_VLAN_MEMBER_CTRL_WRITE);
	if (ret)
		return ret;

	writel(untagged, base + SWIP_VLAN_UNTAG_PORTS_OFFSET);
	writel(SWIP_VLAN_UNTAG_CTRL_WRITE,
	       base + SWIP_VLAN_UNTAG_CTRL_OFFSET);

	return swip_vlan_wait_for_write(local, SWIP_VLAN_UNTAG_CTRL_OFFSET,
					SWIP_VLAN_UNTAG_CTRL_WRITE);
}

static int swip_vlan_setup(struct dsa_switch *ds)
{
	struct swip_priv *priv = ds->priv;
	struct swip_dsa_local *local;
	struct dsa_port *dp;
	int ret;

	local = &priv->local;

	if (!priv->features.port_vlan)
		return 0;

	ret = swip_vlan_reset(local);
	if (ret) {
		dev_err(ds->dev, "failed to reset VLAN configuration: %d\n",
			ret);
		return ret;
	}

	memset(priv->vlan_members, 0,
	       sizeof(*priv->vlan_members) * VLAN_N_VID);

	ret = swip_vlan_write_entry(priv, SWIP_STANDALONE_PVID);
	if (ret) {
		dev_err(ds->dev, "failed to set up standalone VLAN: %d\n",
			ret);
		return ret;
	}

	dsa_switch_for_each_available_port(dp, ds)
		swip_vlan_config_port(priv, dp->index);

	swip_vlan_set_enabled(local, true);

	return 0;
}

static void swip_vlan_teardown(struct swip_priv *priv)
{
	struct swip_dsa_local *local = &priv->local;
	int ret;

	if (!priv->features.port_vlan)
		return;

	scoped_guard(mutex, &priv->feature_lock) {
		ret = swip_vlan_reset(local);
		if (ret)
			dev_warn(priv->ds.dev,
				 "failed to reset VLAN configuration during teardown: %d\n",
				 ret);
		swip_vlan_set_enabled(local, false);
	}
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
	int ret;

	dsa_switch_for_each_user_port(dp, ds)
		swip_port_set_enabled(&priv->local, dp->index, false);

	ret = swip_vlan_setup(ds);
	if (ret)
		return ret;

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
	swip_vlan_teardown(priv);
}

static enum dsa_tag_protocol swip_get_tag_protocol(struct dsa_switch *ds,
						   int port,
						   enum dsa_tag_protocol mprop)
{
	return DSA_TAG_PROTO_SDSA;
}

static int swip_port_vlan_add(struct dsa_switch *ds, int port,
			      const struct switchdev_obj_port_vlan *vlan,
			      struct netlink_ext_ack *extack)
{
	struct swip_priv *priv = ds->priv;
	u32 port_mask = BIT(port);
	int rollback_ret;
	u32 old_members;
	u32 *members;
	int ret;

	members = priv->vlan_members;

	if (!vlan->vid)
		return 0;

	if (!priv->features.port_vlan) {
		NL_SET_ERR_MSG_MOD(extack,
				   "Port VLAN support is not implemented in the switch core");
		return -EINVAL;
	}

	scoped_guard(mutex, &priv->feature_lock) {
		old_members = members[vlan->vid];

		members[vlan->vid] |= port_mask;

		ret = swip_vlan_write_entry(priv, vlan->vid);
		if (ret) {
			NL_SET_ERR_MSG_MOD(extack,
					   "failed to update VLAN hardware tables");
			dev_err(ds->dev,
				"failed to add VLAN %u on port %d: %d\n",
				vlan->vid, port, ret);
			members[vlan->vid] = old_members;
			/* Best-effort: restore the previous hardware entry. */
			rollback_ret = swip_vlan_write_entry(priv, vlan->vid);
			if (rollback_ret)
				dev_err(ds->dev,
					"failed to restore VLAN %u on port %d: %d\n",
					vlan->vid, port, rollback_ret);
			return ret;
		}
	}

	return ret;
}

static int swip_port_vlan_del(struct dsa_switch *ds, int port,
			      const struct switchdev_obj_port_vlan *vlan)
{
	struct swip_priv *priv = ds->priv;
	u32 port_mask = BIT(port);
	int rollback_ret;
	u32 old_members;
	u32 *members;
	int ret;

	members = priv->vlan_members;

	if (!vlan->vid)
		return 0;

	if (!priv->features.port_vlan)
		return -EOPNOTSUPP;

	scoped_guard(mutex, &priv->feature_lock) {
		old_members = members[vlan->vid];
		members[vlan->vid] &= ~port_mask;
		ret = swip_vlan_write_entry(priv, vlan->vid);
		if (ret) {
			dev_err(ds->dev,
				"failed to delete VLAN %u from port %d: %d\n",
				vlan->vid, port, ret);
			members[vlan->vid] = old_members;
			/* Best-effort: restore the previous hardware entry. */
			rollback_ret = swip_vlan_write_entry(priv, vlan->vid);
			if (rollback_ret)
				dev_err(ds->dev,
					"failed to restore VLAN %u on port %d: %d\n",
					vlan->vid, port, rollback_ret);
			return ret;
		}
	}

	return ret;
}

static int
swip_port_prechangeupper(struct dsa_switch *ds, int port,
			 struct netdev_notifier_changeupper_info *info)
{
	struct swip_priv *priv = ds->priv;
	struct netlink_ext_ack *extack;

	if (!info->linking || !is_vlan_dev(info->upper_dev) ||
	    priv->features.port_vlan)
		return 0;

	extack = netdev_notifier_info_to_extack(&info->info);
	NL_SET_ERR_MSG_MOD(extack,
			   "VLAN uppers require Port VLAN support in the switch core");
	return -EOPNOTSUPP;
}

static const struct dsa_switch_ops swip_switch_ops = {
	.get_tag_protocol	= swip_get_tag_protocol,
	.setup			= swip_setup,
	.teardown		= swip_teardown,
	.phylink_get_caps	= swip_phylink_get_caps,
	.port_enable		= swip_port_enable,
	.port_disable		= swip_port_disable,
	.port_vlan_add		= swip_port_vlan_add,
	.port_vlan_del		= swip_port_vlan_del,
	.port_prechangeupper	= swip_port_prechangeupper,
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
	ret = devm_mutex_init(dev, &priv->feature_lock);
	if (ret)
		return ret;

	if (priv->features.port_vlan) {
		local->vlan = swip_ioremap(dev, res, SWIP_VLAN_BASE_OFFSET,
					   SWIP_VLAN_SIZE, "vlan");
		if (IS_ERR(local->vlan))
			return PTR_ERR(local->vlan);

		priv->vlan_members =
			devm_kcalloc(dev, VLAN_N_VID,
				     sizeof(*priv->vlan_members), GFP_KERNEL);
		if (!priv->vlan_members)
			return -ENOMEM;

	} else {
		dev_warn(dev,
			 "No Port VLAN: tagged CPU ingress loses VLAN IDs. VLAN-aware bridge unsupported\n");
	}

	ds->ops = &swip_switch_ops;
	ds->num_ports = priv->features.num_ports;

	ds->needs_standalone_vlan_filtering = priv->features.port_vlan;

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
