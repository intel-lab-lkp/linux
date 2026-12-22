// SPDX-License-Identifier: GPL-2.0

#include <linux/printk.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/iommu.h>
#include <linux/sizes.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/acpi.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/err.h>
#include <linux/pci_regs.h>
#include "../iommu-pages.h"
#include "iommu.h"

/* list of all loongarch IOMMUs in the system */
static LIST_HEAD(loongarch_iommu_list);
static DEFINE_SPINLOCK(loongarch_iommu_lock);
static const struct iommu_ops loongarch_iommu_ops;
#define iommu_writel(iommu, off, val)		writel(val, iommu->vaddr + off)
#define iommu_readl(iommu, off)			readl(iommu->vaddr + off)
#define IOMMU_DELAY_LOOPS			20
#define LOOP_DELAY_NSEC				40

static int loongarch_iommu_flush_iotlb(struct loongarch_iommu *iommu)
{
	u32 retry = 0;
	u32 val;

	/* Flush all tlb */
	spin_lock(&iommu->hw_lock);
	val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	val &= ~0x1f;
	val |= IOTLB_CTRL1_CMD_FLUSH_ALL;
	iommu_writel(iommu, LA_IOMMU_IOTLB_CTRL1, val);

	ndelay(LOOP_DELAY_NSEC);
	val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	while (val & IOTLB_CTRL1_BUSY) {
		if (retry == IOMMU_DELAY_LOOPS) {
			pr_err("LA-IOMMU: %s iotlb flush busy\n", __func__);
			spin_unlock(&iommu->hw_lock);
			return -EIO;
		}

		retry++;
		ndelay(LOOP_DELAY_NSEC);
		val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	}

	spin_unlock(&iommu->hw_lock);
	return 0;
}

static struct loongarch_iommu *loongarch_iommu_from_fwnode(struct fwnode_handle *fwnode)
{
	struct loongarch_iommu *iommu;

	spin_lock(&loongarch_iommu_lock);
	list_for_each_entry(iommu, &loongarch_iommu_list, list)
		if (device_match_fwnode(iommu->dev, fwnode)) {
			spin_unlock(&loongarch_iommu_lock);
			return iommu;
		}

	spin_unlock(&loongarch_iommu_lock);
	return NULL;
}

static struct iommu_device *loongarch_iommu_probe_device(struct device *dev)
{
	struct iommu_fwspec *fwspec = dev_iommu_fwspec_get(dev);
	struct loongarch_iommu *iommu;
	struct loongarch_iommu_dev_info *dev_data;
	struct pci_dev *pdev;
	struct pci_bus *bus;

	if (WARN_ON_ONCE(dev_iommu_priv_get(dev)))
		return ERR_PTR(-EBUSY);

	if (!dev_is_pci(dev))
		return NULL;

	if (!fwspec)
		return ERR_PTR(-ENODEV);

	iommu = loongarch_iommu_from_fwnode(fwspec->iommu_fwnode);
	if (!iommu)
		return ERR_PTR(-ENODEV);

	dev_data = kzalloc_obj(*dev_data);
	if (!dev_data)
		return ERR_PTR(-ENOMEM);

	pdev = to_pci_dev(dev);
	bus = pdev->bus;
	dev_data->dev = dev;
	dev_data->iommu = iommu;
	dev_data->bdf = PCI_DEVID(bus->number, pdev->devfn);
	dev_data->index = MAX_ATTACHED_DEV_ID;
	dev_iommu_priv_set(dev, dev_data);
	return &iommu->iommu_dev;
}

static struct iommu_group *loongarch_iommu_device_group(struct device *dev)
{
	/* non-pci iommu device not supported */
	if (!dev_is_pci(dev))
		return NULL;

	return pci_device_group(dev);
}

static void loongarch_iommu_release_device(struct device *dev)
{
	struct loongarch_iommu_dev_info *dev_data;

	dev_data = dev_iommu_priv_get(dev);
	if (!dev_data)
		return;

	dev_iommu_priv_set(dev, NULL);
	kfree(dev_data);
}

static int loongarch_iommu_def_domain_type(struct device *dev)
{
	return IOMMU_DOMAIN_IDENTITY;
}

static bool loongarch_iommu_capable(struct device *dev, enum iommu_cap cap)
{
	switch (cap) {
	case IOMMU_CAP_CACHE_COHERENCY:
		return true;
	default:
		return false;
	}
}

static int loongarch_iommu_attach_dev_identity(struct iommu_domain *domain,
					struct device *dev,
					struct iommu_domain *old)
{
	return 0;
}

static const struct iommu_domain_ops loongarch_identity_ops = {
	.attach_dev = loongarch_iommu_attach_dev_identity,
};

static struct iommu_domain loongarch_identity_domain = {
	.type = IOMMU_DOMAIN_IDENTITY,
	.ops = &loongarch_identity_ops,
};

static const struct iommu_ops loongarch_iommu_ops = {
	.identity_domain = &loongarch_identity_domain,
	.capable = loongarch_iommu_capable,
	.probe_device = loongarch_iommu_probe_device,
	.release_device = loongarch_iommu_release_device,
	.device_group = loongarch_iommu_device_group,
	.def_domain_type = loongarch_iommu_def_domain_type,
	.owner = THIS_MODULE,
};

static void loongarch_iommu_cleanup(struct loongarch_iommu *iommu)
{
	if (!iommu)
		return;

	kfree(iommu->device_map);
	iommu->device_map = NULL;
	kfree(iommu->domain_map);
	iommu->domain_map = NULL;

	spin_lock(&loongarch_iommu_lock);
	list_del(&iommu->list);
	spin_unlock(&loongarch_iommu_lock);
	iommu->pdev = NULL;
	iommu->vaddr = NULL;
	kfree(iommu);
}

static int loongarch_iommu_probe(struct pci_dev *pdev,
				const struct pci_device_id *ent)
{
	int ret;
	struct loongarch_iommu *iommu;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	iommu = kzalloc_obj(*iommu);
	if (iommu == NULL)
		return -ENOMEM;

	/* Add IOMMU to internal data structures */
	spin_lock_init(&iommu->domain_lock);
	spin_lock_init(&iommu->device_lock);
	spin_lock_init(&iommu->hw_lock);
	INIT_LIST_HEAD(&iommu->dom_list);
	spin_lock(&loongarch_iommu_lock);
	list_add_tail(&iommu->list, &loongarch_iommu_list);
	spin_unlock(&loongarch_iommu_lock);

	iommu->dev	= &pdev->dev;
	iommu->devid   = pci_dev_id(pdev);
	iommu->segment = pci_domain_nr(pdev->bus);
	iommu->pdev = pdev;
	iommu->vaddr = pcim_iomap(pdev, 0, 0);
	if (iommu->vaddr == NULL) {
		ret = -ENOMEM;
		pci_err(pdev, "Fail to map bar0\n");
		goto err;
	}

	iommu->domain_map = bitmap_zalloc(MAX_DOMAIN_ID, GFP_KERNEL);
	if (iommu->domain_map == NULL) {
		ret = -ENOMEM;
		pci_err(pdev, "Fail to alloc domain bitmap\n");
		goto err;
	}

	iommu->device_map = bitmap_zalloc(MAX_ATTACHED_DEV_ID, GFP_KERNEL);
	if (iommu->device_map == NULL) {
		ret = -ENOMEM;
		pci_err(pdev, "Fail to alloc devtable bitmap\n");
		goto err;
	}

	ret = iommu_device_sysfs_add(&iommu->iommu_dev, &pdev->dev,
			NULL, "iovt-%#x-%#x", iommu->segment, iommu->devid);
	if (ret) {
		pci_err(pdev, "Fail to add sysfs\n");
		goto err;
	}

	loongarch_iommu_flush_iotlb(iommu);
	ret = iommu_device_register(&iommu->iommu_dev, &loongarch_iommu_ops, &pdev->dev);
	if (ret) {
		pci_err(pdev, "Fail to register iommu\n");
		iommu_device_sysfs_remove(&iommu->iommu_dev);
		goto err;
	}

	dev_set_drvdata(&pdev->dev, iommu);
	return 0;

err:
	loongarch_iommu_cleanup(iommu);
	return ret;
}

static void loongarch_iommu_remove(struct pci_dev *pdev)
{
	struct loongarch_iommu *iommu;

	iommu = dev_get_drvdata(&pdev->dev);
	if (iommu) {
		iommu_device_unregister(&iommu->iommu_dev);
		iommu_device_sysfs_remove(&iommu->iommu_dev);
		loongarch_iommu_cleanup(iommu);
		dev_set_drvdata(&pdev->dev, NULL);
	}
}

static const struct pci_device_id loongson_iommu_pci_tbl[] = {
	{ PCI_DEVICE(0x14, 0x3c0f) },
	{ PCI_DEVICE(0x14, 0x7a1f) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, loongson_iommu_pci_tbl);

static struct pci_driver loongarch_iommu_driver = {
	.name = "loongarch-iommu",
	.id_table = loongson_iommu_pci_tbl,
	.probe	= loongarch_iommu_probe,
	.remove	= loongarch_iommu_remove,
};

builtin_pci_driver(loongarch_iommu_driver);
