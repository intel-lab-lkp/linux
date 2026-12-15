// SPDX-License-Identifier: GPL-2.0-only OR BSD-3-Clause
/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries. */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/sizes.h>

/* The registers of the integrated EPHY are mapped into the AHB register
 * window, with one 16-bit register per 32-bit word. The offset of a
 * register in the window is composed as follows:
 *
 *   bit[20:18]: MMD index (0: MMD1, 1: MMD3, 2: MMD7, 3: MMD31,
 *               4: debug port, 5: analog debug port)
 *   bit[17:2]:  EPHY register address
 *   bit[1:0]:   reserved, offsets are 32-bit aligned
 *
 * Only the standard MMDs are exposed; the debug ports are not.
 *
 * The PHY address is not part of the offset. The bus serves a single
 * Clause 45 PHY, which must be at address 0.
 */
#define IPQ5210_AHB_MDIO_SIZE		SZ_2M
#define IPQ5210_AHB_MDIO_PHY_ADDR	0

#define IPQ5210_AHB_MMD_MASK		GENMASK(20, 18)
#define IPQ5210_AHB_REG_MASK		GENMASK(17, 2)

/* MMD index values */
#define IPQ5210_AHB_MMD1		0	/* PMA/PMD */
#define IPQ5210_AHB_MMD3		1	/* PCS */
#define IPQ5210_AHB_MMD7		2	/* AN */
#define IPQ5210_AHB_MMD31		3	/* Vendor specific 2 */

struct ipq5210_ahb_mdio {
	void __iomem *base;
};

static int ipq5210_ahb_mdio_offset(int mmd, int reg)
{
	u32 index;

	switch (mmd) {
	case MDIO_MMD_PMAPMD:
		index = IPQ5210_AHB_MMD1;
		break;
	case MDIO_MMD_PCS:
		index = IPQ5210_AHB_MMD3;
		break;
	case MDIO_MMD_AN:
		index = IPQ5210_AHB_MMD7;
		break;
	case MDIO_MMD_VEND2:
		index = IPQ5210_AHB_MMD31;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return FIELD_PREP(IPQ5210_AHB_MMD_MASK, index) |
	       FIELD_PREP(IPQ5210_AHB_REG_MASK, reg & 0xffff);
}

static int ipq5210_ahb_mdio_read_c45(struct mii_bus *bus, int addr, int mmd,
				     int reg)
{
	struct ipq5210_ahb_mdio *priv = bus->priv;
	int offset;

	if (addr != IPQ5210_AHB_MDIO_PHY_ADDR)
		return -ENODEV;

	/* Unmapped MMDs read as all ones so that they appear absent,
	 * which lets the Clause 45 PHY ID scan move on.
	 */
	offset = ipq5210_ahb_mdio_offset(mmd, reg);
	if (offset < 0)
		return 0xffff;

	return readl(priv->base + offset) & 0xffff;
}

static int ipq5210_ahb_mdio_write_c45(struct mii_bus *bus, int addr, int mmd,
				      int reg, u16 val)
{
	struct ipq5210_ahb_mdio *priv = bus->priv;
	int offset;

	if (addr != IPQ5210_AHB_MDIO_PHY_ADDR)
		return -ENODEV;

	offset = ipq5210_ahb_mdio_offset(mmd, reg);
	if (offset < 0)
		return offset;

	writel(val, priv->base + offset);

	return 0;
}

static int ipq5210_ahb_mdio_check_phy(struct device *dev)
{
	unsigned int count = 0;
	int addr = -ENODEV;

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		addr = of_mdio_parse_addr(dev, child);
		if (addr < 0)
			return addr;
		count++;
	}

	if (!count)
		return dev_err_probe(dev, -ENODEV, "no PHY node found\n");

	if (count > 1)
		return dev_err_probe(dev, -EINVAL,
				     "only one PHY node is supported\n");

	if (addr != IPQ5210_AHB_MDIO_PHY_ADDR)
		return dev_err_probe(dev, -EINVAL,
				     "unsupported PHY address %d, only %d is supported\n",
				     addr, IPQ5210_AHB_MDIO_PHY_ADDR);

	return 0;
}

static void ipq5210_ahb_mdio_assert_reset(void *data)
{
	reset_control_assert(data);
}

static int ipq5210_ahb_mdio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ipq5210_ahb_mdio *priv;
	struct reset_control *rst;
	struct resource *res;
	struct mii_bus *bus;
	struct clk *clk;
	int ret;

	bus = devm_mdiobus_alloc_size(dev, sizeof(*priv));
	if (!bus)
		return -ENOMEM;

	priv = bus->priv;

	priv->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	if (resource_size(res) != IPQ5210_AHB_MDIO_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "unexpected register window %pR\n", res);

	ret = ipq5210_ahb_mdio_check_phy(dev);
	if (ret)
		return ret;

	clk = devm_clk_get_enabled(dev, "ahb");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to get AHB clock\n");

	rst = devm_reset_control_get_exclusive_deasserted(dev, "ahb");
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "failed to get AHB reset\n");

	/* The register window is not accessible until the sys clock is
	 * enabled and the sys reset is deasserted, so bring them up before
	 * the bus is registered.
	 */
	clk = devm_clk_get_enabled(dev, "sys");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to get sys clock\n");

	rst = devm_reset_control_get_exclusive(dev, "sys");
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "failed to get sys reset\n");

	ret = reset_control_reset(rst);
	if (ret)
		return dev_err_probe(dev, ret, "failed to reset sys\n");

	ret = devm_add_action_or_reset(dev, ipq5210_ahb_mdio_assert_reset, rst);
	if (ret)
		return ret;

	/* Wait for the logic to be ready after reset. */
	usleep_range(1000, 1100);

	bus->name = "ipq5210_ahb_mdio";
	bus->read_c45 = ipq5210_ahb_mdio_read_c45;
	bus->write_c45 = ipq5210_ahb_mdio_write_c45;
	bus->parent = dev;
	snprintf(bus->id, MII_BUS_ID_SIZE, "%s", dev_name(dev));

	return devm_of_mdiobus_register(dev, bus, dev->of_node);
}

static const struct of_device_id ipq5210_ahb_mdio_of_match[] = {
	{ .compatible = "qcom,ipq5210-mdio-ahb" },
	{ }
};
MODULE_DEVICE_TABLE(of, ipq5210_ahb_mdio_of_match);

static struct platform_driver ipq5210_ahb_mdio_driver = {
	.probe = ipq5210_ahb_mdio_probe,
	.driver = {
		.name = "qcom-ipq5210-mdio-ahb",
		.of_match_table = ipq5210_ahb_mdio_of_match,
	},
};
module_platform_driver(ipq5210_ahb_mdio_driver);

MODULE_DESCRIPTION("Qualcomm IPQ5210 AHB MDIO driver");
MODULE_AUTHOR("Luo Jie <jie.luo@oss.qualcomm.com>");
MODULE_LICENSE("Dual BSD/GPL");
