// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2015 - 2016 Samsung Electronics Co., Ltd.
 *
 * Authors: Inha Song <ideal.song@samsung.com>
 *          Sylwester Nawrocki <s.nawrocki@samsung.com>
 *
 * Samsung Exynos SoC series Low Power Audio Subsystem driver.
 *
 * This module provides regmap for the Top SFR region and instantiates
 * devices for IP blocks like DMAC, I2S, UART.
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/soc/samsung/exynos-regs-pmu.h>
#include <linux/types.h>

/* LPASS Top register definitions */
#define SFR_LPASS_CORE_SW_RESET		0x08
#define  LPASS_SB_SW_RESET		BIT(11)
#define  LPASS_UART_SW_RESET		BIT(10)
#define  LPASS_PCM_SW_RESET		BIT(9)
#define  LPASS_I2S_SW_RESET		BIT(8)
#define  LPASS_WDT1_SW_RESET		BIT(4)
#define  LPASS_WDT0_SW_RESET		BIT(3)
#define  LPASS_TIMER_SW_RESET		BIT(2)
#define  LPASS_MEM_SW_RESET		BIT(1)
#define  LPASS_DMA_SW_RESET		BIT(0)

#define SFR_LPASS_INTR_CA5_MASK		0x48
#define SFR_LPASS_INTR_CPU_MASK		0x58
#define  LPASS_INTR_APM			BIT(9)
#define  LPASS_INTR_MIF			BIT(8)
#define  LPASS_INTR_TIMER		BIT(7)
#define  LPASS_INTR_DMA			BIT(6)
#define  LPASS_INTR_GPIO		BIT(5)
#define  LPASS_INTR_I2S			BIT(4)
#define  LPASS_INTR_PCM			BIT(3)
#define  LPASS_INTR_SLIMBUS		BIT(2)
#define  LPASS_INTR_UART		BIT(1)
#define  LPASS_INTR_SFR			BIT(0)

struct exynos_lpass_data {
	const char *clk_name;
	const char *dma_reset_clk_name;
	u32 intr_ca5_mask;
	u32 intr_cpu_mask;
	u32 resets[4];
};

static const struct exynos_lpass_data exynos5433_lpass_data = {
	.clk_name = "sfr0_ctrl",
	.intr_ca5_mask = LPASS_INTR_SFR | LPASS_INTR_DMA | LPASS_INTR_I2S,
	.intr_cpu_mask = LPASS_INTR_SFR | LPASS_INTR_DMA | LPASS_INTR_I2S |
			 LPASS_INTR_UART,
	.resets = { LPASS_I2S_SW_RESET, LPASS_DMA_SW_RESET, LPASS_MEM_SW_RESET,
		    LPASS_UART_SW_RESET },
};

static const struct exynos_lpass_data exynos7420_lpass_data = {
	.clk_name = "sramc",
	.dma_reset_clk_name = "dmac",
	.intr_ca5_mask = LPASS_INTR_SFR,
	.intr_cpu_mask = LPASS_INTR_SFR | LPASS_INTR_DMA | LPASS_INTR_I2S |
			 LPASS_INTR_PCM | LPASS_INTR_SLIMBUS | LPASS_INTR_UART,
	/* Release SRAM before the DMA controller can access it. */
	.resets = { LPASS_MEM_SW_RESET, LPASS_I2S_SW_RESET, LPASS_DMA_SW_RESET },
};

struct exynos_lpass {
	struct regmap *top;
	struct clk *clk;
	struct clk *dma_reset_clk;
	const struct exynos_lpass_data *data;
};

static int exynos_lpass_core_sw_reset(struct exynos_lpass *lpass, u32 mask)
{
	int ret;

	ret = regmap_clear_bits(lpass->top, SFR_LPASS_CORE_SW_RESET, mask);
	if (ret)
		return ret;

	usleep_range(100, 150);

	return regmap_set_bits(lpass->top, SFR_LPASS_CORE_SW_RESET, mask);
}

static void exynos_lpass_disable(struct exynos_lpass *lpass)
{
	/* Mask any unmasked IP interrupt sources */
	regmap_write(lpass->top, SFR_LPASS_INTR_CPU_MASK, 0);
	regmap_write(lpass->top, SFR_LPASS_INTR_CA5_MASK, 0);

	clk_disable_unprepare(lpass->clk);
}

static int exynos_lpass_enable(struct exynos_lpass *lpass)
{
	const struct exynos_lpass_data *data = lpass->data;
	unsigned int i;
	int ret;

	ret = clk_prepare_enable(lpass->clk);
	if (ret)
		return ret;

	ret = regmap_write(lpass->top, SFR_LPASS_INTR_CA5_MASK,
			   data->intr_ca5_mask);
	if (ret)
		goto err_disable;

	ret = regmap_write(lpass->top, SFR_LPASS_INTR_CPU_MASK,
			   data->intr_cpu_mask);
	if (ret)
		goto err_disable;

	for (i = 0; i < ARRAY_SIZE(data->resets) && data->resets[i]; i++) {
		bool wrap_dmac = lpass->dma_reset_clk &&
				 (data->resets[i] & LPASS_DMA_SW_RESET);

		/*
		 * Tighten Samsung's universal7420 lpass.c (which wraps
		 * MEM/I2S/DMA resets): enable dmac only around the DMA
		 * software reset pulse, then release it immediately.
		 */
		if (wrap_dmac) {
			ret = clk_prepare_enable(lpass->dma_reset_clk);
			if (ret)
				goto err_disable;
		}
		ret = exynos_lpass_core_sw_reset(lpass, data->resets[i]);
		if (wrap_dmac)
			clk_disable_unprepare(lpass->dma_reset_clk);
		if (ret)
			goto err_disable;
	}

	return 0;

err_disable:
	exynos_lpass_disable(lpass);
	return ret;
}

static const struct regmap_config exynos_lpass_reg_conf = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0xfc,
};

static void exynos_lpass_disable_lpass(void *data)
{
	struct platform_device *pdev = data;
	struct exynos_lpass *lpass = platform_get_drvdata(pdev);

	pm_runtime_disable(&pdev->dev);
	if (!pm_runtime_status_suspended(&pdev->dev))
		exynos_lpass_disable(lpass);
}

static int exynos_lpass_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos_lpass *lpass;
	void __iomem *base_top;
	int ret;

	lpass = devm_kzalloc_obj(dev, *lpass);
	if (!lpass)
		return -ENOMEM;

	lpass->data = device_get_match_data(dev);
	if (!lpass->data)
		return -EINVAL;

	base_top = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base_top))
		return PTR_ERR(base_top);

	lpass->clk = devm_clk_get(dev, lpass->data->clk_name);
	if (IS_ERR(lpass->clk))
		return dev_err_probe(dev, PTR_ERR(lpass->clk),
				     "Failed to get LPASS clock %s\n",
				     lpass->data->clk_name);

	if (lpass->data->dma_reset_clk_name) {
		lpass->dma_reset_clk = devm_clk_get(dev,
						    lpass->data->dma_reset_clk_name);
		if (IS_ERR(lpass->dma_reset_clk))
			return dev_err_probe(dev, PTR_ERR(lpass->dma_reset_clk),
					     "Failed to get LPASS clock %s\n",
					     lpass->data->dma_reset_clk_name);
	}

	lpass->top = devm_regmap_init_mmio(dev, base_top,
					   &exynos_lpass_reg_conf);
	if (IS_ERR(lpass->top)) {
		dev_err(dev, "LPASS top regmap initialization failed\n");
		return PTR_ERR(lpass->top);
	}

	platform_set_drvdata(pdev, lpass);
	ret = exynos_lpass_enable(lpass);
	if (ret)
		return ret;

	ret = pm_runtime_set_active(dev);
	if (ret) {
		exynos_lpass_disable(lpass);
		return ret;
	}
	pm_runtime_enable(dev);

	ret = devm_add_action_or_reset(dev, exynos_lpass_disable_lpass, pdev);
	if (ret)
		return ret;

	return devm_of_platform_populate(dev);
}

static int __maybe_unused exynos_lpass_suspend(struct device *dev)
{
	struct exynos_lpass *lpass = dev_get_drvdata(dev);

	exynos_lpass_disable(lpass);

	return 0;
}

static int __maybe_unused exynos_lpass_resume(struct device *dev)
{
	struct exynos_lpass *lpass = dev_get_drvdata(dev);

	return exynos_lpass_enable(lpass);
}

static const struct dev_pm_ops lpass_pm_ops = {
	SET_RUNTIME_PM_OPS(exynos_lpass_suspend, exynos_lpass_resume, NULL)
	SET_LATE_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				     pm_runtime_force_resume)
};

static const struct of_device_id exynos_lpass_of_match[] = {
	{
		.compatible = "samsung,exynos7420-lpass",
		.data = &exynos7420_lpass_data,
	},
	{
		.compatible = "samsung,exynos5433-lpass",
		.data = &exynos5433_lpass_data,
	},
	{ },
};
MODULE_DEVICE_TABLE(of, exynos_lpass_of_match);

static struct platform_driver exynos_lpass_driver = {
	.driver	= {
		.name		= "exynos-lpass",
		.pm		= &lpass_pm_ops,
		.of_match_table	= exynos_lpass_of_match,
	},
	.probe	= exynos_lpass_probe,
};
module_platform_driver(exynos_lpass_driver);

MODULE_DESCRIPTION("Samsung Low Power Audio Subsystem driver");
MODULE_LICENSE("GPL v2");
