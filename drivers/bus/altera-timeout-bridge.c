// SPDX-License-Identifier: GPL-2.0
/*
 * Altera AXI Timeout Bridge Bus Driver
 *
 * Copyright (C) 2026 Bruker Corporation
 */

#include <linux/atomic.h>
#include <linux/interrupt.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>

#define ALTERA_TIMEOUT_BRIDGE_REG_IRQ_STATUS_RESET 0x00
#define ALTERA_TIMEOUT_BRIDGE_REG_TIMED_OUT_ADDRESS_LO 0x08
#define ALTERA_TIMEOUT_BRIDGE_REG_TIMED_OUT_ADDRESS_HI 0x0C

struct altera_timeout_bridge_data {
	struct device *dev;
	void __iomem *bridge_registers;
	atomic_t irq_count;
	u64 last_timeout_address;
	struct of_range range;
	spinlock_t lock;
	struct kernfs_node *irq_node;
};

static ssize_t last_timeout_address_show(struct device *dev,
					 struct device_attribute *attr,
					 char *buf)
{
	struct altera_timeout_bridge_data *driver_data = dev_get_drvdata(dev);
	unsigned long flags;
	u64 addr;

	spin_lock_irqsave(&driver_data->lock, flags);
	addr = driver_data->last_timeout_address;
	spin_unlock_irqrestore(&driver_data->lock, flags);

	return sysfs_emit(buf, "0x%016llx\n", addr);
}

static ssize_t irq_count_show(struct device *dev,
			      struct device_attribute *attr,
			      char *buf)
{
	struct altera_timeout_bridge_data *driver_data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", atomic_read(&driver_data->irq_count));
}

static DEVICE_ATTR_RO(last_timeout_address);
static DEVICE_ATTR_RO(irq_count);

static struct attribute *altera_timeout_bridge_sysfs_attrs[] = {
	&dev_attr_last_timeout_address.attr,
	&dev_attr_irq_count.attr,
	NULL /* sentinel */
};

static const struct attribute_group altera_timeout_bridge_sysfs_group = {
	.attrs = altera_timeout_bridge_sysfs_attrs,
};

static irqreturn_t altera_timeout_bridge_isr(int irq, void *data)
{
	struct altera_timeout_bridge_data *driver_data = data;
	u64 raw, addr;

	atomic_inc(&driver_data->irq_count);

	/* Read and print the timed-out address. If the ADDRESS_WIDTH of more
	 * than 32 bits, two CSR reads (from addresses 0x8 and 0xc) are
	 * required to get the complete address, given that the data width
	 * of the CSR interface is only 32 bits wide.
	 */
	raw = lo_hi_readq(driver_data->bridge_registers +
		ALTERA_TIMEOUT_BRIDGE_REG_TIMED_OUT_ADDRESS_LO);
	addr = driver_data->range.cpu_addr +
		(raw - driver_data->range.bus_addr);

	spin_lock(&driver_data->lock);
	driver_data->last_timeout_address = addr;
	spin_unlock(&driver_data->lock);

	dev_err_ratelimited(driver_data->dev, "timeout at 0x%llx\n", addr);

	/* Reset IRQ status in the bridge */
	writel(0x1,
		driver_data->bridge_registers +
		ALTERA_TIMEOUT_BRIDGE_REG_IRQ_STATUS_RESET);
	/* notify the user space */
	sysfs_notify_dirent(driver_data->irq_node);

	return IRQ_HANDLED;
}

static void altera_timeout_bridge_put_dirent(void *data)
{
	sysfs_put(data);
}

static int altera_timeout_bridge_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct altera_timeout_bridge_data *driver_data;
	struct of_range_parser parser;
	int ret;
	int irq;

	driver_data = devm_kzalloc(dev, sizeof(*driver_data), GFP_KERNEL);
	if (!driver_data)
		return -ENOMEM;

	spin_lock_init(&driver_data->lock);
	driver_data->dev = dev;
	platform_set_drvdata(pdev, driver_data);

	driver_data->bridge_registers = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(driver_data->bridge_registers))
		return PTR_ERR(driver_data->bridge_registers);

	ret = of_range_parser_init(&parser, dev->of_node);
	if (ret)
		return dev_err_probe(dev, ret, "invalid ranges\n");

	if (!of_pci_range_parser_one(&parser, &driver_data->range))
		return dev_err_probe(dev, -EINVAL, "missing ranges entry\n");

	if (driver_data->range.cpu_addr == OF_BAD_ADDR)
		return dev_err_probe(dev, -EINVAL, "untranslatable ranges entry\n");

	ret = devm_device_add_group(dev, &altera_timeout_bridge_sysfs_group);
	if (ret)
		return ret;

	driver_data->irq_node = sysfs_get_dirent(dev->kobj.sd, "last_timeout_address");
	if (!driver_data->irq_node)
		return -ENOENT;

	ret = devm_add_action_or_reset(dev, altera_timeout_bridge_put_dirent,
				       driver_data->irq_node);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ret = devm_request_irq(dev, irq,
			       altera_timeout_bridge_isr,
			       0,
			       dev_name(dev),
			       driver_data);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request IRQ\n");

	return devm_of_platform_populate(dev);
}

static const struct of_device_id altera_timeout_bridge_of_match[] = {
	{ .compatible = "altr,axi-timeout-bridge-1.0", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, altera_timeout_bridge_of_match);

static struct platform_driver altera_timeout_bridge_driver = {
	.probe = altera_timeout_bridge_probe,
	.driver = {
		.name = "axi-timeout-bridge",
		.of_match_table = altera_timeout_bridge_of_match,
	},
};

module_platform_driver(altera_timeout_bridge_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Altera AXI Timeout Bridge Bus");
MODULE_AUTHOR("Vyacheslav Yurkov <V.Yurkov.EXT@bruker.com>");
