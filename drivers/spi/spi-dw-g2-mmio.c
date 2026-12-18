// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/reset.h>
#include <linux/sysfs.h>

#include "spi-dw-g2.h"

struct dw_spi_g2_mmio {
	struct dw_spi_g2	dws;
	struct clk		*clk;
	struct clk		*bus_clk;
	struct reset_control	*rstc;
};

static int dw_spi_g2_xip_mode_set(struct dw_spi_g2 *dws, int val)
{
	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dws->dev,
			"Cannot enable XIP: no memory-mapped region available\n");
		return -EINVAL;
	}

	dws->use_xip = !!val;
	if (!dws->use_xip) {
		dws->xip_continuous_mode = false;
		dws->xip_prefetch_mode = false;
	}
	return 0;
}

static int dw_spi_g2_xip_continuous_mode_set(struct dw_spi_g2 *dws, int val)
{
	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dws->dev, "Cannot enable continuous mode: no XIP region\n");
		return -EINVAL;
	}

	if (val && !dws->use_xip) {
		dev_err(dws->dev, "Cannot enable continuous mode: XIP not active\n");
		return -EINVAL;
	}

	dws->xip_continuous_mode = !!val;
	return 0;
}

static int dw_spi_g2_xip_prefetch_mode_set(struct dw_spi_g2 *dws, int val)
{
	if (val != 0 && val != 1)
		return -EINVAL;

	if (val && !dws->xip_mem) {
		dev_err(dws->dev, "Cannot enable prefetch: no XIP region\n");
		return -EINVAL;
	}

	if (val && !dws->use_xip) {
		dev_err(dws->dev, "Cannot enable prefetch: XIP not active\n");
		return -EINVAL;
	}

	dws->xip_prefetch_mode = !!val;
	return 0;
}

/*
 * The controller has one XIP window shared by all chip selects, and the
 * mode bits are applied to whichever device owns it for an access, so
 * these controls are per controller rather than per chip select.
 */
static ssize_t xip_mode_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	guard(mutex)(&dws->xip_lock);
	return sysfs_emit(buf, "%d\n", dws->use_xip);
}

static ssize_t xip_mode_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	int val, ret;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&dws->xip_lock);
	ret = dw_spi_g2_xip_mode_set(dws, val);
	mutex_unlock(&dws->xip_lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(xip_mode);

static ssize_t xip_continuous_mode_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	guard(mutex)(&dws->xip_lock);
	return sysfs_emit(buf, "%d\n", dws->xip_continuous_mode);
}

static ssize_t xip_continuous_mode_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	int val, ret;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&dws->xip_lock);
	ret = dw_spi_g2_xip_continuous_mode_set(dws, val);
	mutex_unlock(&dws->xip_lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(xip_continuous_mode);

static ssize_t xip_prefetch_mode_show(struct device *dev,
				      struct device_attribute *attr,
				      char *buf)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	guard(mutex)(&dws->xip_lock);
	return sysfs_emit(buf, "%d\n", dws->xip_prefetch_mode);
}

static ssize_t xip_prefetch_mode_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct spi_controller *ctlr = dev_get_drvdata(dev);
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);
	int val, ret;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&dws->xip_lock);
	ret = dw_spi_g2_xip_prefetch_mode_set(dws, val);
	mutex_unlock(&dws->xip_lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(xip_prefetch_mode);

static umode_t dw_spi_g2_attr_is_visible(struct kobject *kobj,
					 struct attribute *attr, int n)
{
	struct spi_controller *ctlr = dev_get_drvdata(kobj_to_dev(kobj));
	struct dw_spi_g2 *dws = spi_controller_get_devdata(ctlr);

	return dws->xip_mem ? attr->mode : 0;
}

static struct attribute *dw_spi_g2_attrs[] = {
	&dev_attr_xip_mode.attr,
	&dev_attr_xip_continuous_mode.attr,
	&dev_attr_xip_prefetch_mode.attr,
	NULL
};

static const struct attribute_group dw_spi_g2_group = {
	.attrs = dw_spi_g2_attrs,
	.is_visible = dw_spi_g2_attr_is_visible,
};
__ATTRIBUTE_GROUPS(dw_spi_g2);

static int dw_spi_g2_mmio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dw_spi_g2_mmio *dwsmmio;
	struct dw_spi_g2 *dws;
	struct spi_controller *ctlr;
	struct resource *mem;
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
	dws->regs = devm_platform_ioremap_resource_byname(pdev, "ssi_base");
	if (IS_ERR(dws->regs))
		return PTR_ERR(dws->regs);

	/* XIP memory region for direct mapping */
	mem = platform_get_resource_byname(pdev, IORESOURCE_MEM, "xip_mem");
	if (mem) {
		dws->xip_mem = devm_ioremap_resource(dev, mem);
		if (IS_ERR(dws->xip_mem))
			return dev_err_probe(dev, PTR_ERR(dws->xip_mem),
					     "failed to map xip_mem\n");
		dws->xip_phys = mem->start;
		dws->xip_len = resource_size(mem);
	}

	/* clocks */
	dwsmmio->clk = devm_clk_get_enabled(dev, "ssi");
	if (IS_ERR(dwsmmio->clk))
		return dev_err_probe(dev, PTR_ERR(dwsmmio->clk),
				     "failed to get ssi clock\n");

	dwsmmio->bus_clk = devm_clk_get_enabled(dev, "bus");
	if (IS_ERR(dwsmmio->bus_clk))
		return dev_err_probe(dev, PTR_ERR(dwsmmio->bus_clk),
				     "failed to get bus clock\n");

	dws->clk_rate = clk_get_rate(dwsmmio->clk);
	if (!dws->clk_rate)
		return dev_err_probe(dev, -EINVAL, "ssi clock rate is 0\n");
	dev_dbg(dev, "SSI clock rate = %u Hz\n", dws->clk_rate);

	/* Reset control (shared: multiple IPs may use same reset line) */
	dwsmmio->rstc = devm_reset_control_get_optional_shared_deasserted(dev, NULL);
	if (IS_ERR(dwsmmio->rstc))
		return PTR_ERR(dwsmmio->rstc);

	device_property_read_u32(dev, "num-cs", &num_cs);
	if (num_cs < 1 || num_cs > DW_SPI_G2_MAX_CS)
		return dev_err_probe(dev, -EINVAL, "invalid num-cs %u (1..%u)\n",
				     num_cs, DW_SPI_G2_MAX_CS);
	/* num-cs counts native lines; the core adds any cs-gpios */
	ctlr->num_chipselect = num_cs;
	ctlr->max_native_cs = num_cs;

	/*
	 * Latch the static controller identity once. VERSION_ID and
	 * HW_CAPABILITIES are read-only and never change at runtime.
	 */
	dws->version_id = dw_spi_g2_readl(dws->regs, DW_SPI_G2_VERSION_ID);
	dws->hw_caps = dw_spi_g2_readl(dws->regs, DW_SPI_G2_HW_CAPABILITIES);

	dev_dbg(dws->dev, "VERSION_ID = 0x%08x\n", dws->version_id);
	dev_dbg(dws->dev, "HW_CAPS = 0x%08x\n", dws->hw_caps);

	dws->max_freq = dws->clk_rate;

	/*
	 * XIP (direct mapping) is enabled when a second memory region is
	 * present. Continuous and prefetch modes default off and can be
	 * toggled at runtime via sysfs together with xip_mode.
	 */
	dws->use_xip = !!dws->xip_mem;
	dws->xip_continuous_mode = false;
	dws->xip_prefetch_mode = false;

	dev_dbg(&pdev->dev, "transfer mode: %s\n",
		dws->use_xip ? "XIP" : "indirect");

	/* SPI Controller Setup */
	ctlr->dev.of_node = pdev->dev.of_node;

	spi_controller_set_devdata(ctlr, dws);

	/* core init */
	ret = dw_spi_g2_init(dws);
	if (ret)
		return ret;

	/*
	 * Either the combined interrupt, or the four per-source lines
	 * (rxf, txe, txaf, wsf). The handler always decodes ISR centrally.
	 */
	irq = platform_get_irq_byname_optional(pdev, "combined");
	if (irq < 0 && irq != -ENXIO)
		return dev_err_probe(dev, irq, "failed to get IRQ combined\n");

	if (irq >= 0) {
		ret = devm_request_irq(dev, irq, dw_spi_g2_irq, 0,
				       dev_name(dev), dws);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request IRQ combined\n");
	} else {
		static const char * const irq_names[] = {
			"rxf", "txe", "txaf", "wsf",
		};

		dws->multi_irq = true;
		for (i = 0; i < ARRAY_SIZE(irq_names); i++) {
			irq = platform_get_irq_byname(pdev, irq_names[i]);
			if (irq < 0)
				return dev_err_probe(dev, irq,
						     "failed to get IRQ %s\n",
						     irq_names[i]);

			ret = devm_request_irq(dev, irq, dw_spi_g2_irq, 0,
					       dev_name(dev), dws);
			if (ret)
				return dev_err_probe(dev, ret,
						     "failed to request IRQ %s\n",
						     irq_names[i]);
		}
	}

	return devm_spi_register_controller(dev, ctlr);
}

static const struct of_device_id dw_spi_g2_of_match[] = {
	{ .compatible = "snps,dwc-ssi-2.02a" },
	{ }
};
MODULE_DEVICE_TABLE(of, dw_spi_g2_of_match);

static struct platform_driver dw_spi_g2_mmio_driver = {
	.probe  = dw_spi_g2_mmio_probe,
	.driver = {
		.name = "dw-spi-g2-mmio",
		.of_match_table = dw_spi_g2_of_match,
		.dev_groups = dw_spi_g2_groups,
	},
};

module_platform_driver(dw_spi_g2_mmio_driver);

MODULE_IMPORT_NS("SPI_DW_G2_CORE");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DesignWare SSI G2 MMIO driver");
