// SPDX-License-Identifier: GPL-2.0-only
/*
 * TBS ECP3 FPGA based PCIe cards driver
 *
 * Based on the out-of-tree tbsecp3 driver by Luis Alves and Turbosight
 * Technologies, and the TBS6812 driver by otya.
 */

#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pm.h>

#include "tbsecp3.h"

static bool enable_msi = true;
module_param(enable_msi, bool, 0444);
MODULE_PARM_DESC(enable_msi, "use an MSI interrupt if available");

static irqreturn_t tbsecp3_irq_handler(int irq, void *dev_id)
{
	struct tbsecp3_dev *dev = dev_id;
	struct tbsecp3_adapter *adap;
	unsigned int i;
	u32 stat;

	stat = tbsecp3_read(dev, TBSECP3_INT_BASE, TBSECP3_INT_STAT);
	/* ~0 is read when the device is powered down or gone */
	if (!stat || stat == ~0U)
		return IRQ_NONE;

	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_STAT, stat);

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		adap = &dev->adapter[i];
		if ((stat & TBSECP3_DMA_IF(i)) && READ_ONCE(adap->dma.running))
			queue_work(system_bh_wq, &adap->bh_work);
	}

	for (i = 0; i < TBSECP3_I2C_BUSES; i++)
		if (stat & TBSECP3_I2C_IF(i))
			complete(&dev->i2c_bus[i].done);

	if (!READ_ONCE(dev->irq_stopping))
		tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 1);

	return IRQ_HANDLED;
}

static void tbsecp3_free_irq(struct tbsecp3_dev *dev)
{
	WRITE_ONCE(dev->irq_stopping, true);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 0);
	devm_free_irq(&dev->pci_dev->dev, dev->irq, dev);
	/* a handler running concurrently may have enabled it again */
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 0);
}

/* Undo the end of the probe, once the interrupt is requested */
static void tbsecp3_teardown(struct tbsecp3_dev *dev, unsigned int adapters)
{
	tbsecp3_dma_stop(dev);
	while (adapters--)
		tbsecp3_dvb_exit(&dev->adapter[adapters]);
	tbsecp3_free_irq(dev);
}

static int tbsecp3_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *d = &pdev->dev;
	struct tbsecp3_dev *dev;
	unsigned int irq_flags;
	unsigned int i;
	int ret;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	/* The FPGA is given only the low 32 bits of the DMA address */
	ret = dma_set_mask_and_coherent(d, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(d, ret, "no suitable DMA available\n");

	pci_set_master(pdev);

	dev = devm_kzalloc(d, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->pci_dev = pdev;
	pci_set_drvdata(pdev, dev);

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		dev->adapter[i].nr = i;
		dev->adapter[i].dev = dev;
		dev->adapter[i].i2c = &dev->i2c_bus[i];
	}

	dev->lmmio = pcim_iomap_region(pdev, 0, KBUILD_MODNAME);
	if (IS_ERR(dev->lmmio))
		return dev_err_probe(d, PTR_ERR(dev->lmmio),
				     "failed to map registers\n");

	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 0);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_STAT, 0xff);

	/* This leaves the DMA channels disabled */
	ret = tbsecp3_dma_init(dev);
	if (ret)
		return dev_err_probe(d, ret, "DMA init failed\n");

	tbsecp3_i2c_init(dev);

	irq_flags = PCI_IRQ_INTX;
	if (enable_msi)
		irq_flags |= PCI_IRQ_MSI;
	ret = pci_alloc_irq_vectors(pdev, 1, 1, irq_flags);
	if (ret < 0)
		return dev_err_probe(d, ret, "failed to allocate an IRQ\n");
	dev->irq = pci_irq_vector(pdev, 0);

	ret = devm_request_irq(d, dev->irq, tbsecp3_irq_handler, IRQF_SHARED,
			       KBUILD_MODNAME, dev);
	if (ret)
		return dev_err_probe(d, ret, "failed to request IRQ\n");

	/* global interrupt enable */
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 1);

	ret = tbsecp3_i2c_register(dev);
	if (ret) {
		dev_err_probe(d, ret, "I2C init failed\n");
		i = 0;
		goto err_teardown;
	}

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		ret = tbsecp3_dvb_init(&dev->adapter[i]);
		if (ret) {
			dev_err_probe(d, ret, "adapter %u init failed\n", i);
			goto err_teardown;
		}
	}

	dev_info(d, "%s: %s IRQ %d\n", TBSECP3_NAME,
		 pdev->msi_enabled ? "MSI" : "INTx", dev->irq);

	return 0;

err_teardown:
	tbsecp3_teardown(dev, i);
	return ret;
}

static void tbsecp3_remove(struct pci_dev *pdev)
{
	struct tbsecp3_dev *dev = pci_get_drvdata(pdev);

	tbsecp3_teardown(dev, TBSECP3_ADAPTERS);
}

static int tbsecp3_suspend(struct device *d)
{
	struct tbsecp3_dev *dev = dev_get_drvdata(d);
	unsigned int i;

	tbsecp3_dma_suspend(dev);
	/* the frontends need the I2C interrupts to go to sleep */
	for (i = 0; i < TBSECP3_ADAPTERS; i++)
		dvb_frontend_suspend(dev->adapter[i].fe);

	WRITE_ONCE(dev->irq_stopping, true);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 0);
	synchronize_irq(dev->irq);
	/* a handler running concurrently may have enabled it again */
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 0);

	return 0;
}

static int tbsecp3_resume(struct device *d)
{
	struct tbsecp3_dev *dev = dev_get_drvdata(d);
	unsigned int i;

	tbsecp3_i2c_reg_init(dev);
	WRITE_ONCE(dev->irq_stopping, false);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_INT_EN, 1);

	/*
	 * The FPGA may have lost power, so its GPIOs, the reset lines of the
	 * demodulators, are back to their default: reset the demodulators as
	 * the probe does. Adapter 0 is resumed first, as its tuner clocks the
	 * tuner of adapter 1.
	 */
	for (i = 0; i < TBSECP3_ADAPTERS; i++)
		tbsecp3_reset_demod(&dev->adapter[i]);
	for (i = 0; i < TBSECP3_ADAPTERS; i++)
		dvb_frontend_resume(dev->adapter[i].fe);
	tbsecp3_dma_resume(dev);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tbsecp3_pm_ops, tbsecp3_suspend,
				tbsecp3_resume);

static const struct pci_device_id tbsecp3_id_table[] = {
	/* TBS6812 */
	{ PCI_DEVICE_SUB(0x544d, 0x6178, 0x6812, 0x0001) },
	{ }
};
MODULE_DEVICE_TABLE(pci, tbsecp3_id_table);

static struct pci_driver tbsecp3_driver = {
	.name = KBUILD_MODNAME,
	.id_table = tbsecp3_id_table,
	.probe = tbsecp3_probe,
	.remove = tbsecp3_remove,
	.driver.pm = pm_sleep_ptr(&tbsecp3_pm_ops),
};
module_pci_driver(tbsecp3_driver);

MODULE_AUTHOR("Luis Alves <ljalvs@gmail.com>");
MODULE_DESCRIPTION("TBS ECP3 FPGA based PCIe DVB cards driver");
MODULE_LICENSE("GPL");
