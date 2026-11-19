// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/clk.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/spi/spi.h>
#include <linux/interrupt.h>

#include "spi-dw-g2.h"

struct dw_spi_g2_mmio {
	struct dw_spi_g2	dws;
	struct clk		*clk;
	struct clk		*pclk;
	struct reset_control	*rstc;
};

static int dw_spi_g2_mmio_probe(struct platform_device *pdev)
{
	struct dw_spi_g2_mmio *dwsmmio;
	struct dw_spi_g2 *dws;
	struct resource *mem;
	struct spi_controller *ctlr;
	u32 num_cs;
	int ret;

	ctlr = spi_alloc_host(&pdev->dev, sizeof(*dwsmmio));
	if (!ctlr)
		return -ENOMEM;

	platform_set_drvdata(pdev, ctlr);

	dwsmmio = spi_controller_get_devdata(ctlr);
	dws = &dwsmmio->dws;

	dws->dev = &pdev->dev;
	dws->ctlr = ctlr;

	/* MMIO */
	mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	dws->regs = devm_ioremap_resource(&pdev->dev, mem);
	if (IS_ERR(dws->regs)) {
		ret = PTR_ERR(dws->regs);
		goto err_put;
	}

	/*
	 * IRQ.
	 *
	 * The DWC SSI Gen2 IP exposes per-source interrupt outputs
	 * alongside a combined ssi_intr. SoC integrators may route
	 * either the combined line, the individual lines, or any
	 * subset. We accept both DT forms:
	 *
	 *  - Named-line DT: one entry per output, with interrupt-names
	 *    in {"rxf","txe","txaf","wsf"}. Each line is requested
	 *    and bound to the shared dw_spi_g2_irq() decoder.
	 *  - Single-line DT: combined ssi_intr at index 0, used by
	 *    integrations that OR the sources in HW.
	 *
	 * Either way dws->irq holds the "primary" line (rxf when
	 * named, index 0 otherwise) so debugfs and PM paths stay
	 * source-agnostic.
	 */
	dws->irq = platform_get_irq_byname_optional(pdev, "rxf");
	if (dws->irq < 0)
		dws->irq = platform_get_irq(pdev, 0);
	if (dws->irq < 0) {
		ret = dws->irq;
		goto err_put;
	}

	/* clocks */
	dwsmmio->clk = devm_clk_get_enabled(&pdev->dev, NULL);
	if (IS_ERR(dwsmmio->clk)) {
		ret = PTR_ERR(dwsmmio->clk);
		goto err_put;
	}

	dwsmmio->pclk = devm_clk_get_optional_enabled(&pdev->dev, "pclk");
	if (IS_ERR(dwsmmio->pclk)) {
		ret = PTR_ERR(dwsmmio->pclk);
		goto err_put;
	}

	dws->clk_rate = clk_get_rate(dwsmmio->clk);
	dev_dbg(&pdev->dev, "SSI clock rate = %u Hz\n", dws->clk_rate);

	/* Reset control (shared: multiple IPs may use same reset line) */
	dwsmmio->rstc = devm_reset_control_get_optional_shared(&pdev->dev, NULL);
	if (IS_ERR(dwsmmio->rstc)) {
		ret = PTR_ERR(dwsmmio->rstc);
		goto err_put;
	}

	reset_control_deassert(dwsmmio->rstc);

	/* Read num-cs from device tree */
	ret = device_property_read_u32(&pdev->dev, "num-cs", &num_cs);
	if (ret) {
		dev_err(&pdev->dev, "Failed to read 'num-cs' property: %d\n", ret);
		goto err_reset;
	}
	ctlr->num_chipselect = num_cs;

	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DEDICATED_CS_EN,
			 GENMASK(ctlr->num_chipselect - 1, 0));
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_IMR, 0);
	/* Clear all interrupts by writing 1s to defined ICR bits */
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_ICR, DW_SPI_G2_ICR_ALL);

	/*
	 * Latch the static controller identity once. VERSION_ID and
	 * HW_CAPABILITIES are read-only and never change at runtime.
	 */
	dws->version_id = dw_spi_g2_readl(dws->regs, DW_SPI_G2_VERSION_ID);
	dws->hw_caps = dw_spi_g2_readl(dws->regs, DW_SPI_G2_HW_CAPABILITIES);
	dws->caps = dws->hw_caps;

	dev_dbg(dws->dev, "VERSION_ID = 0x%08x\n", dws->version_id);
	dev_dbg(dws->dev, "HW_CAPS = 0x%08x\n", dws->hw_caps);

	dws->max_freq = clk_get_rate(dwsmmio->clk);
	/* SPI Controller Setup */
	ctlr->bus_num = of_alias_get_id(pdev->dev.of_node, "spi");
	if (ctlr->bus_num < 0)
		ctlr->bus_num = pdev->id;
	ctlr->transfer_one = NULL;
	ctlr->dev.of_node = pdev->dev.of_node;

	spi_controller_set_devdata(ctlr, dws);

	/* core init */
	ret = dw_spi_g2_init(dws);
	if (ret)
		goto err_reset;

	ret = devm_request_irq(&pdev->dev, dws->irq, dw_spi_g2_irq, 0,
			       dev_name(&pdev->dev), dws);
	if (ret)
		goto err_reset;

	pm_runtime_enable(&pdev->dev);

	ret = spi_register_controller(ctlr);
	if (ret)
		goto err_pm;

	dev_info(&pdev->dev, "DW SSI G2 MMIO probed\n");
	return 0;

err_pm:
	pm_runtime_disable(&pdev->dev);
err_reset:
	reset_control_assert(dwsmmio->rstc);
err_put:
	spi_controller_put(ctlr);
	return ret;
}

static void dw_spi_g2_mmio_remove(struct platform_device *pdev)
{
	struct spi_controller *ctlr = platform_get_drvdata(pdev);
	struct dw_spi_g2_mmio *dwsmmio = spi_controller_get_devdata(ctlr);

	spi_unregister_controller(ctlr);
	dw_spi_g2_deinit(&dwsmmio->dws);
	pm_runtime_disable(&pdev->dev);
	reset_control_assert(dwsmmio->rstc);
}

static const struct of_device_id dw_spi_g2_of_match[] = {
	{ .compatible = "snps,dwc-ssi-2.02a", .data = dw_spi_g2_init},
	{ }
};
MODULE_DEVICE_TABLE(of, dw_spi_g2_of_match);

static struct platform_driver dw_spi_g2_mmio_driver = {
	.probe  = dw_spi_g2_mmio_probe,
	.remove = dw_spi_g2_mmio_remove,
	.driver = {
		.name = "dw-spi-g2-mmio",
		.of_match_table = dw_spi_g2_of_match,
	},
};

module_platform_driver(dw_spi_g2_mmio_driver);

MODULE_IMPORT_NS("SPI_DW_G2_CORE");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DesignWare SSI G2 MMIO driver");
