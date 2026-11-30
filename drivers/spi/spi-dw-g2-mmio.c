// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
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
	struct device *dev = &pdev->dev;
	struct dw_spi_g2_mmio *dwsmmio;
	struct dw_spi_g2 *dws;
	struct resource *mem;
	struct spi_controller *ctlr;
	u32 num_cs = DW_SPI_G2_MAX_CS;
	int irq, i;
	int ret;

	ctlr = devm_spi_alloc_host(dev, sizeof(*dwsmmio));
	if (!ctlr)
		return -ENOMEM;

	platform_set_drvdata(pdev, ctlr);

	dwsmmio = spi_controller_get_devdata(ctlr);
	dws = &dwsmmio->dws;

	dws->dev = dev;
	dws->ctlr = ctlr;

	/* MMIO */
	mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	dws->regs = devm_ioremap_resource(dev, mem);
	if (IS_ERR(dws->regs))
		return PTR_ERR(dws->regs);

	/* clocks */
	dwsmmio->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(dwsmmio->clk))
		return PTR_ERR(dwsmmio->clk);

	dwsmmio->pclk = devm_clk_get_optional_enabled(dev, "pclk");
	if (IS_ERR(dwsmmio->pclk))
		return PTR_ERR(dwsmmio->pclk);

	dws->clk_rate = clk_get_rate(dwsmmio->clk);
	dev_dbg(dev, "SSI clock rate = %u Hz\n", dws->clk_rate);

	/* Reset control (shared: multiple IPs may use same reset line) */
	dwsmmio->rstc = devm_reset_control_get_optional_shared_deasserted(dev, NULL);
	if (IS_ERR(dwsmmio->rstc))
		return PTR_ERR(dwsmmio->rstc);

	device_property_read_u32(dev, "num-cs", &num_cs);
	if (num_cs < 1 || num_cs > DW_SPI_G2_MAX_CS)
		return dev_err_probe(dev, -EINVAL, "invalid num-cs %u (1..%u)\n",
				     num_cs, DW_SPI_G2_MAX_CS);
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
	ctlr->dev.of_node = pdev->dev.of_node;

	spi_controller_set_devdata(ctlr, dws);

	/* core init */
	ret = dw_spi_g2_init(dws);
	if (ret)
		return ret;

	/*
	 * The IP has a combined interrupt output and per-source outputs;
	 * the SoC may wire up either. Request every named line the DT
	 * declares (rxf, txe, txaf, wsf) or fall back to a single
	 * combined interrupt. The handler always decodes ISR centrally.
	 */
	{
		static const char * const irq_names[] = {
			"rxf", "txe", "txaf", "wsf",
		};
		bool any_named = false;

		for (i = 0; i < ARRAY_SIZE(irq_names); i++) {
			irq = platform_get_irq_byname_optional(pdev, irq_names[i]);
			if (irq < 0)
				continue;

			ret = devm_request_irq(dev, irq, dw_spi_g2_irq, 0,
					       dev_name(dev), dws);
			if (ret)
				return dev_err_probe(dev, ret,
						     "failed to request IRQ %s\n",
						     irq_names[i]);
			any_named = true;
		}

		if (!any_named) {
			irq = platform_get_irq(pdev, 0);
			if (irq < 0)
				return dev_err_probe(dev, irq,
						     "no interrupt specified\n");

			ret = devm_request_irq(dev, irq, dw_spi_g2_irq, 0,
					       dev_name(dev), dws);
			if (ret)
				return dev_err_probe(dev, ret,
						     "failed to request IRQ 0\n");
		}
	}

	return devm_spi_register_controller(dev, ctlr);
}

static const struct of_device_id dw_spi_g2_of_match[] = {
	{ .compatible = "snps,dwc-ssi-2.02a", .data = dw_spi_g2_init},
	{ }
};
MODULE_DEVICE_TABLE(of, dw_spi_g2_of_match);

static struct platform_driver dw_spi_g2_mmio_driver = {
	.probe  = dw_spi_g2_mmio_probe,
	.driver = {
		.name = "dw-spi-g2-mmio",
		.of_match_table = dw_spi_g2_of_match,
	},
};

module_platform_driver(dw_spi_g2_mmio_driver);

MODULE_IMPORT_NS("SPI_DW_G2_CORE");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DesignWare SSI G2 MMIO driver");
