// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Synaptics Incorporated
 *
 * Synaptics SL2610 reset driver
 *
 * Author: Jisheng Zhang <jszhang@kernel.org>
 */

#include <dt-bindings/reset/syna,sl2610-reset.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset-controller.h>
#include <linux/slab.h>
#include <linux/types.h>

/* SL2610 ACPU subsystem */
#define SL2610_GBL_PERIFRESET			0x350
#define SL2610_GBL_PERIFSTICKYRESET		0x360
#define SL2610_GBL_APBPERIFRESET		0x370
#define SL2610_GBL_TOPSTICKYRESET		0x378
#define SL2610_GBL_AVIOSTICKYRESET		0x37c

/* SL2610 system subsystem */
#define SL2610_SMGBL_STICKYRST0			0x400

#define SL2610_RESET(id, reg, bit, sticky)[id] = { reg, BIT(bit), sticky }

struct sl2610_reset_cfg {
	u32 reg;
	u32 bit;
	bool sticky;
};

struct sl2610_reset_data {
	const struct sl2610_reset_cfg *cfgs;
	size_t num;
};

struct sl2610_reset_priv {
	struct regmap *regmap;
	const struct sl2610_reset_cfg *cfgs;
	struct reset_controller_dev rcdev;
};

static inline struct sl2610_reset_priv *
to_sl2610_reset_priv(struct reset_controller_dev *rcdev)
{
	return container_of(rcdev, struct sl2610_reset_priv, rcdev);
}

static const struct sl2610_reset_cfg sl2610_reset_cfgs[] = {
	SL2610_RESET(RST_SOC_SDIO0, SL2610_GBL_PERIFRESET, 2, false),
	SL2610_RESET(RST_SOC_USB0, SL2610_GBL_PERIFRESET, 4, false),
	SL2610_RESET(RST_SOC_EMMC, SL2610_GBL_PERIFRESET, 5, false),
	SL2610_RESET(RST_SOC_GETH0, SL2610_GBL_PERIFRESET, 6, false),
	SL2610_RESET(RST_SOC_SDIO1, SL2610_GBL_PERIFRESET, 7, false),
	SL2610_RESET(RST_SOC_USB1, SL2610_GBL_PERIFRESET, 8, false),
	SL2610_RESET(RST_SOC_GETH1, SL2610_GBL_PERIFRESET, 9, false),
	SL2610_RESET(RST_SOC_USB0PHY, SL2610_GBL_PERIFSTICKYRESET, 0, true),
	SL2610_RESET(RST_SOC_USB0CORE, SL2610_GBL_PERIFSTICKYRESET, 1, true),
	SL2610_RESET(RST_SOC_USB0MAHB, SL2610_GBL_PERIFSTICKYRESET, 2, true),
	SL2610_RESET(RST_SOC_USB1PHY, SL2610_GBL_PERIFSTICKYRESET, 3, true),
	SL2610_RESET(RST_SOC_USB1CORE, SL2610_GBL_PERIFSTICKYRESET, 4, true),
	SL2610_RESET(RST_SOC_USB1MAHB, SL2610_GBL_PERIFSTICKYRESET, 5, true),
	SL2610_RESET(RST_SOC_UART0, SL2610_GBL_APBPERIFRESET, 0, false),
	SL2610_RESET(RST_SOC_UART1, SL2610_GBL_APBPERIFRESET, 1, false),
	SL2610_RESET(RST_SOC_UART2, SL2610_GBL_APBPERIFRESET, 2, false),
	SL2610_RESET(RST_SOC_UART3, SL2610_GBL_APBPERIFRESET, 3, false),
	SL2610_RESET(RST_SOC_I2C0, SL2610_GBL_APBPERIFRESET, 4, false),
	SL2610_RESET(RST_SOC_I2C1, SL2610_GBL_APBPERIFRESET, 5, false),
	SL2610_RESET(RST_SOC_SPI0, SL2610_GBL_APBPERIFRESET, 6, false),
	SL2610_RESET(RST_SOC_SPI1, SL2610_GBL_APBPERIFRESET, 7, false),
	SL2610_RESET(RST_SOC_SPI2, SL2610_GBL_APBPERIFRESET, 8, false),
	SL2610_RESET(RST_SOC_SPI3, SL2610_GBL_APBPERIFRESET, 9, false),
	SL2610_RESET(RST_SOC_APBTIMERS, SL2610_GBL_APBPERIFRESET, 10, false),
	SL2610_RESET(RST_SOC_APBSYSCNT, SL2610_GBL_APBPERIFRESET, 11, false),
	SL2610_RESET(RST_SOC_APBWDT, SL2610_GBL_APBPERIFRESET, 12, false),
	SL2610_RESET(RST_SOC_APBGPIO, SL2610_GBL_APBPERIFRESET, 13, false),
	SL2610_RESET(RST_SOC_APBDMA, SL2610_GBL_APBPERIFRESET, 14, false),
	SL2610_RESET(RST_SOC_GPUCORE, SL2610_GBL_TOPSTICKYRESET, 0, true),
	SL2610_RESET(RST_SOC_NPUCORE, SL2610_GBL_TOPSTICKYRESET, 1, true),
	SL2610_RESET(RST_SOC_AVIOAIOG, SL2610_GBL_AVIOSTICKYRESET, 0, true),
	SL2610_RESET(RST_SOC_AVIOVPPG, SL2610_GBL_AVIOSTICKYRESET, 1, true),
	SL2610_RESET(RST_SOC_AVIOVIPG, SL2610_GBL_AVIOSTICKYRESET, 2, true),
};

static const struct sl2610_reset_cfg sl2610_system_reset_cfgs[] = {
	SL2610_RESET(RST_SM_ADCCORE, SL2610_SMGBL_STICKYRST0, 0, true),
	SL2610_RESET(RST_SM_ADCPRST, SL2610_SMGBL_STICKYRST0, 1, true),
	SL2610_RESET(RST_SM_CAN0PRST, SL2610_SMGBL_STICKYRST0, 2, true),
	SL2610_RESET(RST_SM_CAN0SRST, SL2610_SMGBL_STICKYRST0, 3, true),
	SL2610_RESET(RST_SM_CAN1PRST, SL2610_SMGBL_STICKYRST0, 4, true),
	SL2610_RESET(RST_SM_CAN1SRST, SL2610_SMGBL_STICKYRST0, 5, true),
	SL2610_RESET(RST_SM_GPIOPRST, SL2610_SMGBL_STICKYRST0, 6, true),
	SL2610_RESET(RST_SM_GPIOSRST, SL2610_SMGBL_STICKYRST0, 7, true),
	SL2610_RESET(RST_SM_I2CM0PRST, SL2610_SMGBL_STICKYRST0, 8, true),
	SL2610_RESET(RST_SM_I2CM0SRST, SL2610_SMGBL_STICKYRST0, 9, true),
	SL2610_RESET(RST_SM_I2CM1PRST, SL2610_SMGBL_STICKYRST0, 10, true),
	SL2610_RESET(RST_SM_I2CM1SRST, SL2610_SMGBL_STICKYRST0, 11, true),
	SL2610_RESET(RST_SM_I3CPRST, SL2610_SMGBL_STICKYRST0, 12, true),
	SL2610_RESET(RST_SM_I3CSRST, SL2610_SMGBL_STICKYRST0, 13, true),
	SL2610_RESET(RST_SM_PDMPRST, SL2610_SMGBL_STICKYRST0, 14, true),
	SL2610_RESET(RST_SM_PDMSRST, SL2610_SMGBL_STICKYRST0, 15, true),
	SL2610_RESET(RST_SM_PVTHSRST, SL2610_SMGBL_STICKYRST0, 16, true),
	SL2610_RESET(RST_SM_PVTPRST, SL2610_SMGBL_STICKYRST0, 17, true),
	SL2610_RESET(RST_SM_PWMPERIRST, SL2610_SMGBL_STICKYRST0, 18, true),
	SL2610_RESET(RST_SM_PWMPRST, SL2610_SMGBL_STICKYRST0, 19, true),
	SL2610_RESET(RST_SM_SPIMPRST, SL2610_SMGBL_STICKYRST0, 20, true),
	SL2610_RESET(RST_SM_SPIMSRST, SL2610_SMGBL_STICKYRST0, 21, true),
	SL2610_RESET(RST_SM_SPISPRST, SL2610_SMGBL_STICKYRST0, 22, true),
	SL2610_RESET(RST_SM_SPISSRST, SL2610_SMGBL_STICKYRST0, 23, true),
	SL2610_RESET(RST_SM_UART0PRST, SL2610_SMGBL_STICKYRST0, 24, true),
	SL2610_RESET(RST_SM_UART0SRST, SL2610_SMGBL_STICKYRST0, 25, true),
	SL2610_RESET(RST_SM_UART1PRST, SL2610_SMGBL_STICKYRST0, 26, true),
	SL2610_RESET(RST_SM_UART1SRST, SL2610_SMGBL_STICKYRST0, 27, true),
	SL2610_RESET(RST_SM_UART2PRST, SL2610_SMGBL_STICKYRST0, 28, true),
	SL2610_RESET(RST_SM_UART2SRST, SL2610_SMGBL_STICKYRST0, 29, true),
	SL2610_RESET(RST_SM_UART3PRST, SL2610_SMGBL_STICKYRST0, 30, true),
	SL2610_RESET(RST_SM_UART3SRST, SL2610_SMGBL_STICKYRST0, 31, true),
};

static const struct sl2610_reset_data sl2610_reset_data = {
	.cfgs = sl2610_reset_cfgs,
	.num = ARRAY_SIZE(sl2610_reset_cfgs),
};

static const struct sl2610_reset_data sl2610_system_reset_data = {
	.cfgs = sl2610_system_reset_cfgs,
	.num = ARRAY_SIZE(sl2610_system_reset_cfgs),
};

static int sl2610_reset_assert(struct reset_controller_dev *rcdev,
			       unsigned long id)
{
	struct sl2610_reset_priv *priv = to_sl2610_reset_priv(rcdev);
	const struct sl2610_reset_cfg *cfg = &priv->cfgs[id];

	if (!cfg->sticky)
		return -ENOTSUPP;

	return regmap_clear_bits(priv->regmap, cfg->reg, cfg->bit);
}

static int sl2610_reset_deassert(struct reset_controller_dev *rcdev,
				 unsigned long id)
{
	struct sl2610_reset_priv *priv = to_sl2610_reset_priv(rcdev);
	const struct sl2610_reset_cfg *cfg = &priv->cfgs[id];

	if (!cfg->sticky)
		return 0;

	return regmap_set_bits(priv->regmap, cfg->reg, cfg->bit);
}

static int sl2610_reset_reset(struct reset_controller_dev *rcdev,
			      unsigned long id)
{
	struct sl2610_reset_priv *priv = to_sl2610_reset_priv(rcdev);
	const struct sl2610_reset_cfg *cfg = &priv->cfgs[id];

	if (cfg->sticky)
		return -ENOTSUPP;

	return regmap_write(priv->regmap, cfg->reg, cfg->bit);
}

static const struct reset_control_ops sl2610_reset_ops = {
	.reset	= sl2610_reset_reset,
	.assert = sl2610_reset_assert,
	.deassert = sl2610_reset_deassert,
};

static int sl2610_reset_probe(struct platform_device *pdev)
{
	const struct platform_device_id *id = platform_get_device_id(pdev);
	const struct sl2610_reset_data *data;
	struct device_node *parent_np;
	struct sl2610_reset_priv *priv;

	if (!id)
		return -ENODEV;

	data = (void *)id->driver_data;
	parent_np = pdev->dev.parent->of_node;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->regmap = syscon_node_to_regmap(parent_np);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);

	priv->rcdev.owner = THIS_MODULE;
	priv->rcdev.ops = &sl2610_reset_ops;
	priv->rcdev.dev = &pdev->dev;
	priv->rcdev.of_node = parent_np;
	priv->rcdev.nr_resets = data->num;
	priv->cfgs = data->cfgs;

	return devm_reset_controller_register(&pdev->dev, &priv->rcdev);
}

static const struct platform_device_id sl2610_reset_ids[] = {
	{ "sl2610-soc-reset", (kernel_ulong_t)&sl2610_reset_data },
	{ "sl2610-mcu-reset", (kernel_ulong_t)&sl2610_system_reset_data },
	{ }
};
MODULE_DEVICE_TABLE(platform, sl2610_reset_ids);

static struct platform_driver sl2610_reset_driver = {
	.probe = sl2610_reset_probe,
	.id_table = sl2610_reset_ids,
	.driver = {
		.name = "sl2610-reset",
	},
};
module_platform_driver(sl2610_reset_driver);

MODULE_AUTHOR("Jisheng Zhang <jszhang@kernel.org>");
MODULE_DESCRIPTION("Synaptics SL2610 reset controller");
MODULE_LICENSE("GPL");
