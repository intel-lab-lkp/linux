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

/*
 * Module parameter: select transfer mode at load time.
 *   1 = XIP (memory-mapped direct access)
 *   0 = indirect (default, FIFO-based, uses exec_mem_op path)
 *
 * Can also be changed at runtime via sysfs:
 *   /sys/devices/.../xip_mode
 */
static int xip_mode;
module_param(xip_mode, int, 0644);
MODULE_PARM_DESC(xip_mode, "Transfer mode: 0=indirect (default), 1=XIP");

/*
 * XIP Performance Optimization Parameters
 *
 * xip_continuous_mode / xip_prefetch_mode:
 *   -1 = auto / use DT property (default; DT also defaults to disabled)
 *    0 = force disabled (overrides DT)
 *    1 = force enabled (overrides DT, requires flash support, e.g., 0xEB)
 *
 * Both modes default to DISABLED unless explicitly enabled via DT or
 * module parameter, because they require flash commands that support
 * continuous read mode. Using them with incompatible commands like 0x6B
 * (Fast Read Quad Output) causes data corruption.
 */
static int xip_continuous_mode = -1;
module_param(xip_continuous_mode, int, 0644);
MODULE_PARM_DESC(xip_continuous_mode,
		 "XIP continuous transfer mode: -1=auto/DT (default), 0=disabled, 1=enabled");

static int xip_prefetch_mode = -1;
module_param(xip_prefetch_mode, int, 0644);
MODULE_PARM_DESC(xip_prefetch_mode,
		 "XIP prefetch mode: -1=auto/DT (default), 0=disabled, 1=enabled");


struct dw_spi_g2_mmio {
	struct dw_spi_g2	dws;
	struct clk		*clk;
	struct clk		*pclk;
	struct reset_control	*rstc;
};

static ssize_t xip_mode_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	return sysfs_emit(buf, "%d\n", dws->use_xip ? 1 : 0);
}

static ssize_t xip_mode_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dev, "Cannot enable XIP: no memory-mapped region available\n");
		return -EINVAL;
	}

	dws->use_xip = !!val;
	dev_info(dev, "Transfer mode set to %s\n",
		 dws->use_xip ? "XIP (direct)" : "indirect (FIFO)");

	return count;
}

static DEVICE_ATTR_RW(xip_mode);

static ssize_t xip_continuous_mode_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	return sysfs_emit(buf, "%d\n", dws->xip_continuous_mode ? 1 : 0);
}

static ssize_t xip_continuous_mode_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dev, "Cannot enable continuous mode: no XIP region\n");
		return -EINVAL;
	}

	dws->xip_continuous_mode = !!val;
	dev_info(dev, "XIP continuous transfer mode: %s\n",
		 dws->xip_continuous_mode ? "enabled" : "disabled");

	return count;
}

static DEVICE_ATTR_RW(xip_continuous_mode);

static ssize_t xip_prefetch_mode_show(struct device *dev,
				      struct device_attribute *attr,
				      char *buf)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	return sysfs_emit(buf, "%d\n", dws->xip_prefetch_mode ? 1 : 0);
}

static ssize_t xip_prefetch_mode_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dev, "Cannot enable prefetch: no XIP region\n");
		return -EINVAL;
	}

	dws->xip_prefetch_mode = !!val;
	dev_info(dev, "XIP prefetch mode: %s\n",
		 dws->xip_prefetch_mode ? "enabled" : "disabled");

	return count;
}

static DEVICE_ATTR_RW(xip_prefetch_mode);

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

	/* XIP memory region for direct mapping */
	mem = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (mem) {
		dws->xip_mem = devm_ioremap_resource(&pdev->dev, mem);
		if (IS_ERR(dws->xip_mem)) {
			dev_warn(&pdev->dev, "Failed to map XIP region, direct mapping disabled\n");
			dws->xip_mem = NULL;
		} else {
			dws->xip_phys = mem->start;
			dws->xip_len = resource_size(mem);
			dev_info(&pdev->dev, "XIP region mapped: phys=0x%llx len=0x%zx\n",
				 (unsigned long long)dws->xip_phys, dws->xip_len);
		}
	} else {
		dws->xip_mem = NULL;
		dev_dbg(&pdev->dev, "XIP memory region not specified, direct mapping disabled\n");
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

	/*
	 * XIP (Direct Mapping) mode configuration.
	 *
	 * XIP is enabled ONLY if ALL conditions are met:
	 *   1. XIP memory region available in DT
	 *   2. Device tree has snps,xip-enabled property
	 *   3. Module parameter xip_mode=1 (or runtime sysfs)
	 *
	 * This provides safe default (disabled) while allowing controlled enabling.
	 * Runtime control via sysfs: /sys/devices/.../xip_mode
	 */
	bool dt_xip_enabled = device_property_read_bool(&pdev->dev, "snps,xip-enabled");
	bool param_xip_enabled = xip_mode != 0;

	dws->use_xip = dws->xip_mem && dt_xip_enabled && param_xip_enabled;

	if (dws->xip_mem) {
		dev_info(&pdev->dev, "XIP mode: %s (DT=%s, param=%s, both required)\n",
			 dws->use_xip ? "enabled" : "disabled",
			 dt_xip_enabled ? "yes" : "no",
			 param_xip_enabled ? "yes" : "no");
	} else {
		dev_info(&pdev->dev, "XIP mode: disabled (no memory region in DT)\n");
	}

	/*
	 * XIP Performance Optimization Configuration
	 *
	 * Both modes default to DISABLED for safety - they require flash
	 * commands that support continuous read mode (e.g., 0xEB Quad I/O).
	 * Standard 0x6B (Fast Read Quad Output) does NOT support these
	 * optimizations and will cause data corruption.
	 *
	 * Resolution order (last wins):
	 *   1. Default: false
	 *   2. DT property (snps,xip-{continuous,prefetch}-mode) enables
	 *   3. Module parameter (xip_{continuous,prefetch}_mode) overrides DT
	 *      Use module param value 0 to force-disable even when DT enables.
	 *
	 * Runtime override is also possible via debugfs/sysfs after probe.
	 */
	dws->xip_continuous_mode = false;
	dws->xip_prefetch_mode = false;

	if (dws->xip_mem) {
		if (device_property_read_bool(&pdev->dev,
					      "snps,xip-continuous-mode"))
			dws->xip_continuous_mode = true;
		if (device_property_read_bool(&pdev->dev,
					      "snps,xip-prefetch-mode"))
			dws->xip_prefetch_mode = true;

		/* Module params override DT (>=0 forces explicit value) */
		if (xip_continuous_mode >= 0)
			dws->xip_continuous_mode = !!xip_continuous_mode;
		if (xip_prefetch_mode >= 0)
			dws->xip_prefetch_mode = !!xip_prefetch_mode;

		dev_info(&pdev->dev, "XIP continuous transfer mode: %s\n",
			 dws->xip_continuous_mode ? "enabled" : "disabled");
		dev_info(&pdev->dev, "XIP prefetch mode: %s\n",
			 dws->xip_prefetch_mode ? "enabled" : "disabled");
		if (dws->xip_continuous_mode || dws->xip_prefetch_mode)
			dev_info(&pdev->dev,
				 "XIP optimizations require flash supporting continuous read (e.g., 0xEB)\n");
	}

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

	ret = device_create_file(&pdev->dev, &dev_attr_xip_mode);
	if (ret)
		dev_warn(&pdev->dev,
			 "Failed to create xip_mode sysfs attribute: %d\n",
			 ret);

	if (dws->xip_mem) {
		ret = device_create_file(&pdev->dev,
					 &dev_attr_xip_continuous_mode);
		if (ret)
			dev_warn(&pdev->dev,
				 "Failed to create xip_continuous_mode sysfs: %d\n",
				 ret);

		ret = device_create_file(&pdev->dev,
					 &dev_attr_xip_prefetch_mode);
		if (ret)
			dev_warn(&pdev->dev,
				 "Failed to create xip_prefetch_mode sysfs: %d\n",
				 ret);
	}
	dev_info(&pdev->dev, "DW SSI G2 MMIO probed (mode=%s)\n",
		 dws->use_xip ? "XIP" : "indirect");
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

	device_remove_file(&pdev->dev, &dev_attr_xip_mode);
	device_remove_file(&pdev->dev, &dev_attr_xip_continuous_mode);
	device_remove_file(&pdev->dev, &dev_attr_xip_prefetch_mode);
	spi_unregister_controller(ctlr);
	dw_spi_g2_deinit(&dwsmmio->dws);
	pm_runtime_disable(&pdev->dev);
	reset_control_assert(dwsmmio->rstc);
	dw_spi_g2_enable(&dwsmmio->dws, false);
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
