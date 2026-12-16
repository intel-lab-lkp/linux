// SPDX-License-Identifier: GPL-2.0-only
/*
 * Metanoia MT2824 CFG clock gate driver
 *
 * Copyright (C) 2026 Metanoia Communications Inc.
 */

#include <linux/array_size.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/metanoia,mt2824-cfg-clk.h>

struct mt2824_gate_priv {
	spinlock_t lock; /* protects the shared gate register */
};

struct mt2824_gate_data {
	const char *name;
	const char *parent;
	unsigned long flags;
	u8 id;
	u8 bit;
};

/* CFG registers */
#define MT2824_CFG_DEVPWDN0		0x404

#define MT2824_GATE(_id, _name, _bit, _parent, _flags)	\
	{						\
		.id = (_id),				\
		.name = (_name),			\
		.bit = (_bit),				\
		.parent = (_parent),			\
		.flags = (_flags),			\
	}

static const struct mt2824_gate_data mt2824_gates[] = {
	MT2824_GATE(MT2824_CLK_GPIO,  "gpio",  0,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_DMA,   "dma",   1,  "pclk-div2", 0),
	MT2824_GATE(MT2824_CLK_QSPI,  "qspi",  2,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI0,  "spi0",  3,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI1,  "spi1",  4,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI2,  "spi2",  5,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI3,  "spi3",  6,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI4,  "spi4",  7,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI5,  "spi5",  8,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI6,  "spi6",  9,  "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_SPI7,  "spi7",  10, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_I2C0,  "i2c0",  11, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_I2C1,  "i2c1",  12, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_I2C2,  "i2c2",  13, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_UART0, "uart0", 14, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_UART1, "uart1", 15, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_UART2, "uart2", 16, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_UART3, "uart3", 17, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_LVDS0, "lvds0", 18, "pclk-div2", 0),
	MT2824_GATE(MT2824_CLK_LVDS1, "lvds1", 19, "pclk-div2", 0),
	MT2824_GATE(MT2824_CLK_IQB,   "iqb",   20, "pclk-div2", 0),
	MT2824_GATE(MT2824_CLK_DPD0,  "dpd0",  21, "pclk-div2", 0),
	MT2824_GATE(MT2824_CLK_DPD1,  "dpd1",  22, "pclk-div2", 0),
	MT2824_GATE(MT2824_CLK_OTG,   "otg",   26, "pclk-div4", 0),
	MT2824_GATE(MT2824_CLK_MSHC,  "mshc",  27, "pclk-div4", 0),
};

static int mt2824_gate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct mt2824_gate_priv *priv;
	void __iomem *base;
	unsigned int i;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	data = devm_kzalloc(dev, struct_size(data, hws, ARRAY_SIZE(mt2824_gates)),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->num = ARRAY_SIZE(mt2824_gates);
	spin_lock_init(&priv->lock);

	for (i = 0; i < ARRAY_SIZE(mt2824_gates); i++) {
		const struct mt2824_gate_data *gate = &mt2824_gates[i];
		const struct clk_parent_data parent_data = {
			.fw_name = gate->parent,
		};
		struct clk_hw *hw;

		hw = devm_clk_hw_register_gate_parent_data(dev, gate->name,
							   &parent_data,
							   gate->flags,
							   base + MT2824_CFG_DEVPWDN0,
							   gate->bit,
							   CLK_GATE_SET_TO_DISABLE,
							   &priv->lock);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw),
					     "failed to register gate %s\n",
					     gate->name);

		data->hws[gate->id] = hw;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static const struct of_device_id mt2824_gate_of_match[] = {
	{ .compatible = "metanoia,mt2824-cfg" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt2824_gate_of_match);

static struct platform_driver mt2824_gate_driver = {
	.probe = mt2824_gate_probe,
	.driver = {
		.name = "clk-mt2824-gate",
		.of_match_table = mt2824_gate_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mt2824_gate_driver);

MODULE_DESCRIPTION("Metanoia MT2824 CFG clock gate driver");
MODULE_LICENSE("GPL");
