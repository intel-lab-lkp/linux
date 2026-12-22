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

static void iommu_translate_disable(struct loongarch_iommu *iommu)
{
	u32 val;

	/* Disable */
	spin_lock(&iommu->hw_lock);
	val = iommu_readl(iommu, LA_IOMMU_IOV_CTRL);
	val &= ~IOV_CTRL_ENABLE;
	iommu_writel(iommu, LA_IOMMU_IOV_CTRL, val);
	spin_unlock(&iommu->hw_lock);
}

static void iommu_translate_enable(struct loongarch_iommu *iommu)
{
	u32 val;

	/* Disable */
	spin_lock(&iommu->hw_lock);
	val = iommu_readl(iommu, LA_IOMMU_IOV_CTRL);
	if (!(val & IOV_CTRL_ENABLE)) {
		val |= IOV_CTRL_ENABLE;
		iommu_writel(iommu, LA_IOMMU_IOV_CTRL, val);
	}
	spin_unlock(&iommu->hw_lock);
}

static void loongarch_iommu_init_pgd(struct loongarch_iommu *iommu, int dom_id, unsigned long pgd)
{
	u32 val;

	spin_lock(&iommu->hw_lock);
	val = IOMMU_LEVEL_SHIFT(0) << DIR_CTRL_DIR3_SHIFT_SHIFT;
	val |= IOMMU_LEVEL_STRIDE << DIR_CTRL_DIR3_WIDTH_SHIFT;
	val |= IOMMU_LEVEL_SHIFT(1) << DIR_CTRL_DIR2_SHIFT_SHIFT;
	val |= IOMMU_LEVEL_STRIDE << DIR_CTRL_DIR2_WIDTH_SHIFT;
	val |= IOMMU_LEVEL_SHIFT(2) << DIR_CTRL_DIR1_SHIFT_SHIFT;
	val |= IOMMU_LEVEL_STRIDE << DIR_CTRL_DIR1_WIDTH_SHIFT;
	iommu_writel(iommu, LA_IOMMU_DIR_CTRL(dom_id), val);

	val = 0;
	if (IOMMU_LEVEL_MAX > 3) {
		val = IOMMU_LEVEL_SHIFT(3) << DIR0_CTR_DIR0_SHIFT_SHIFT;
		val |= IOMMU_LEVEL_STRIDE << DIR0_CTR_DIR0_WIDTH_SHIFT;
	}

	iommu_writel(iommu, LA_IOMMU_DIR0_CTRL(dom_id), val);
	iommu_writel(iommu, LA_IOMMU_PGD_HI(dom_id), pgd >> 32);
	iommu_writel(iommu, LA_IOMMU_PGD_LO(dom_id), pgd & UINT_MAX);
	spin_unlock(&iommu->hw_lock);
}

static int iommu_flush_iotlb_by_domain(struct loongarch_iommu *iommu, int domain_id)
{
	u32 retry = 0, val;

	spin_lock(&iommu->hw_lock);
	val = iommu_readl(iommu, LA_IOMMU_DEV_CTRL0);
	val &= ~0xf0000;
	val |= ((u32)domain_id) << DEV_CTRL0_DOMAIN_SHIFT;
	iommu_writel(iommu, LA_IOMMU_DEV_CTRL0, val);

	/* Flush all write TLB */
	val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	val &= ~0x10f;
	val |= IOTLB_CTRL1_WRITE | IOTLB_CTRL1_CMD_FLUSH_DOMAIN;
	iommu_writel(iommu, LA_IOMMU_IOTLB_CTRL1, val);

	ndelay(LOOP_DELAY_NSEC);
	val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	while (val & IOTLB_CTRL1_BUSY) {
		if (retry == IOMMU_DELAY_LOOPS) {
			spin_unlock(&iommu->hw_lock);
			pr_err("LA-IOMMU: %s iotlb flush busy\n", __func__);
			return -EIO;
		}

		retry++;
		ndelay(LOOP_DELAY_NSEC);
		val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	}

	val = iommu_readl(iommu, LA_IOMMU_DEV_CTRL0);
	val &= ~0xf0000;
	val |= ((u32)domain_id) << DEV_CTRL0_DOMAIN_SHIFT;
	iommu_writel(iommu, LA_IOMMU_DEV_CTRL0, val);

	/* Flush all read TLB */
	val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	val &= ~0x10f;
	val |= IOTLB_CTRL1_READ | IOTLB_CTRL1_CMD_FLUSH_DOMAIN;
	iommu_writel(iommu, LA_IOMMU_IOTLB_CTRL1, val);

	retry = 0;
	ndelay(LOOP_DELAY_NSEC);
	val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	while (val & IOTLB_CTRL1_BUSY) {
		if (retry == IOMMU_DELAY_LOOPS) {
			spin_unlock(&iommu->hw_lock);
			pr_err("LA-IOMMU: %s iotlb flush busy\n", __func__);
			return -EIO;
		}

		retry++;
		ndelay(LOOP_DELAY_NSEC);
		val = iommu_readl(iommu, LA_IOMMU_IOTLB_CTRL1);
	}

	spin_unlock(&iommu->hw_lock);
	return 0;
}

static int loongarch_iommu_bind_dev(struct loongarch_iommu_dev_info *dev_data)
{
	int index, ret = -ENOENT;
	struct loongarch_iommu *iommu;

	iommu = dev_data->iommu;
	spin_lock(&iommu->device_lock);
	index = find_first_zero_bit(iommu->device_map, MAX_ATTACHED_DEV_ID);
	if (index < MAX_ATTACHED_DEV_ID) {
		__set_bit(index, iommu->device_map);
		dev_data->index = index;
		ret = 0;
	}
	spin_unlock(&iommu->device_lock);

	return ret;
}

static int loongarch_iommu_unbind_dev(struct loongarch_iommu_dev_info *dev_data)
{
	int index;
	struct loongarch_iommu *iommu;

	iommu = dev_data->iommu;
	spin_lock(&iommu->device_lock);
	index = dev_data->index;
	if (index < MAX_ATTACHED_DEV_ID)
		__clear_bit(index, iommu->device_map);
	dev_data->index = MAX_ATTACHED_DEV_ID;
	spin_unlock(&iommu->device_lock);

	return 0;
}

static int loongarch_iommu_update_devtable(struct loongarch_iommu_dev_info *dev_data, int flag)
{
	u32 val = 0;
	int index;
	unsigned short bdf, domain_id;
	struct loongarch_iommu *iommu;

	iommu = dev_data->iommu;
	domain_id = dev_data->iommu_info->id;
	bdf = dev_data->bdf;
	index = dev_data->index;

	/* Set device table */
	spin_lock(&iommu->hw_lock);
	if (flag) {
		val = (bdf & 0xffff) << DEV_CTRL0_BDF_SHIFT;
		val |= (domain_id & 0xf) << DEV_CTRL0_DOMAIN_SHIFT;
		val |= 0x1 << DEV_CTRL0_VALID_SHIFT;
		val |= (index & 0xf) << DEV_CTRL0_INDEX_SHIFT;
		iommu_writel(iommu, LA_IOMMU_DEV_CTRL0, val);

		val = DEV_CTRL1_WRITE;
		iommu_writel(iommu, LA_IOMMU_DEV_CTRL1, val);
	} else {
		/* Flush device table */
		iommu_readl(iommu, LA_IOMMU_DEV_CTRL0);
		val = (index & 0xf) << DEV_CTRL0_INDEX_SHIFT;
		iommu_writel(iommu, LA_IOMMU_DEV_CTRL0, val);

		val = DEV_CTRL1_WRITE;
		iommu_writel(iommu, LA_IOMMU_DEV_CTRL1, val);
	}
	spin_unlock(&iommu->hw_lock);

	/* flush IOTLB from the device */
	if (!flag)
		iommu_flush_iotlb_by_domain(iommu, domain_id);

	return 0;
}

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

static struct loongarch_iommu_domain *to_loongarch_iommu_domain(struct iommu_domain *dom)
{
	return container_of(dom, struct loongarch_iommu_domain, domain);
}

static void loongarch_iommu_flush_iotlb_all(struct iommu_domain *domain)
{
	struct loongarch_iommu_domain *ldomain = to_loongarch_iommu_domain(domain);
	struct loongarch_iommu_info *info;

	spin_lock(&ldomain->lock);
	list_for_each_entry(info, &ldomain->head, list)
		iommu_flush_iotlb_by_domain(info->iommu, info->id);
	spin_unlock(&ldomain->lock);
}

static void loongarch_iommu_iotlb_sync(struct iommu_domain *domain,
				struct iommu_iotlb_gather *gather)
{
	loongarch_iommu_flush_iotlb_all(domain);
}

static void loongarch_domain_attach_dev(struct loongarch_iommu_info *info,
					struct loongarch_iommu_dev_info *dev_data)
{
	dev_data->iommu_info = info;
	spin_lock(&info->devlock);
	list_add(&dev_data->list, &info->dev_list);
	info->dev_cnt += 1;
	if (info->dev_cnt == 1)
		iommu_translate_enable(info->iommu);
	spin_unlock(&info->devlock);

	/* Add device to IOMMU HW */
	loongarch_iommu_update_devtable(dev_data, 1);
}

static void loongarch_domain_detach_dev(struct loongarch_iommu_dev_info *dev_data)
{
	struct loongarch_iommu_info *info;

	info = dev_data->iommu_info;
	if (!info)
		return;

	/* lock info::devlock hold already */
	list_del(&dev_data->list);
	info->dev_cnt--;

	/* Remove device from IOMMU HW */
	loongarch_iommu_update_devtable(dev_data, 0);
	dev_data->iommu_info = NULL;
	loongarch_iommu_unbind_dev(dev_data);
}

static void loongarch_domain_detach_devices(struct loongarch_iommu_info *info)
{
	struct loongarch_iommu_dev_info *dev_data;

	spin_lock(&info->devlock);
	while (!list_empty(&info->dev_list)) {
		dev_data = list_first_entry(&info->dev_list, struct loongarch_iommu_dev_info, list);
		loongarch_domain_detach_dev(dev_data);
	}
	spin_unlock(&info->devlock);
}

static int loongarch_alloc_domain_id(struct loongarch_iommu *iommu)
{
	int id;

	spin_lock(&iommu->domain_lock);
	id = find_first_zero_bit(iommu->domain_map, MAX_DOMAIN_ID);
	if (id < MAX_DOMAIN_ID)
		__set_bit(id, iommu->domain_map);
	spin_unlock(&iommu->domain_lock);
	if (id >= MAX_DOMAIN_ID) {
		id = -1;
		pci_err(iommu->pdev, "Alloc domain id over max domain id\n");
	}
	return id;
}

static void loongarch_free_domain_id(struct loongarch_iommu *iommu, int id)
{
	if (iommu == NULL)
		return;

	if (id >= 0 && id < MAX_DOMAIN_ID) {
		spin_lock(&iommu->domain_lock);
		__clear_bit(id, iommu->domain_map);
		spin_unlock(&iommu->domain_lock);
	}
}

/*
 * Check whether the system has a priv.
 * If yes, it returns 1 and if not, it returns 0
 */
static int loongarch_iommu_has_dom(struct loongarch_iommu *iommu)
{
	int ret = 0;

	spin_lock(&iommu->domain_lock);
	while (!list_empty(&iommu->dom_list)) {
		ret = 1;
		break;
	}
	spin_unlock(&iommu->domain_lock);
	return ret;
}

static void loongarch_iommu_remove_domain(struct loongarch_iommu *iommu,
					struct loongarch_iommu_domain *domain)
{
	struct loongarch_dom_info *info, *tmp;

	info = NULL;
	spin_lock(&iommu->domain_lock);
	list_for_each_entry(tmp, &iommu->dom_list, list) {
		if (tmp->domain == domain) {
			info = tmp;
			break;
		}
	}

	if (info)
		list_del(&info->list);
	spin_unlock(&iommu->domain_lock);
	kfree(info);
}

static void loongarch_iommu_free_pagetable(void *pgdir, int level)
{
	int i;
	unsigned long *ptep, *pgtable, pte;

	if (level == IOMMU_PGDIR_LEVEL1) {
		iommu_free_pages(pgdir);
		return;
	}

	ptep = pgdir;
	for (i = 0; i < IOMMU_PTRS_PER_LEVEL; i++, ptep++) {
		pte = READ_ONCE(*ptep);
		if (!iommu_pte_present(pte))
			continue;

		if (iommu_pte_huge(pte)) {
			WRITE_ONCE(*ptep, 0);
			continue;
		}

		pgtable = phys_to_virt(*ptep & IOMMU_PAGE_MASK);
		loongarch_iommu_free_pagetable(pgtable, level - 1);
		WRITE_ONCE(*ptep, 0);
	}
	iommu_free_pages(pgdir);
}

static struct iommu_domain *loongarch_iommu_domain_alloc(struct device *dev)
{
	struct loongarch_iommu_domain *domain;
	struct loongarch_iommu_dev_info *dev_data;

	dev_data = dev_iommu_priv_get(dev);
	if (!dev_data)
		return ERR_PTR(-ENODEV);

	domain = kzalloc_obj(*domain);
	if (!domain)
		return ERR_PTR(-ENOMEM);

	domain->node = dev_to_node(dev);
	domain->pgd = iommu_alloc_pages_node_sz(domain->node, GFP_KERNEL_ACCOUNT, IOMMU_PAGE_SIZE);
	if (!domain->pgd) {
		kfree(domain);
		return ERR_PTR(-ENOMEM);
	}

	INIT_LIST_HEAD(&domain->head);
	spin_lock_init(&domain->lock);
	domain->domain.geometry.aperture_start = 0;
	domain->domain.geometry.aperture_end = (1ULL << IOMMU_IOVA_WIDTH) - 1;
	domain->domain.geometry.force_aperture = true;

	/*
	 * Basic page size of IOMMU need be the same with host machine
	 * Only huge page is supported, super page is not supported still
	 */
	domain->domain.pgsize_bitmap = IOMMU_PAGE_SIZE | IOMMU_HPAGE_SIZE;
	domain->domain.type = IOMMU_DOMAIN_UNMANAGED;
	domain->domain.ops = loongarch_iommu_ops.default_domain_ops;
	return &domain->domain;
}

static void loongarch_iommu_domain_free(struct iommu_domain *domain)
{
	struct loongarch_iommu_domain *ldomain;
	struct loongarch_iommu *iommu;
	struct loongarch_iommu_info *info, *tmp;
	struct list_head free_list;

	INIT_LIST_HEAD(&free_list);
	ldomain = to_loongarch_iommu_domain(domain);
	spin_lock(&ldomain->lock);
	list_for_each_entry_safe(info, tmp, &ldomain->head, list) {
		list_del(&info->list);
		list_add(&info->list, &free_list);
	}
	spin_unlock(&ldomain->lock);

	list_for_each_entry_safe(info, tmp, &free_list, list) {
		if (info->dev_cnt > 0)
			loongarch_domain_detach_devices(info);

		iommu = info->iommu;
		loongarch_iommu_remove_domain(iommu, ldomain);
		/* Flush iotlb with specified domain id */
		iommu_flush_iotlb_by_domain(iommu, info->id);
		/* Clear PGD entry with specified domain */
		loongarch_iommu_init_pgd(iommu, info->id, 0);

		loongarch_free_domain_id(iommu, info->id);
		list_del(&info->list);
		if (!loongarch_iommu_has_dom(iommu))
			iommu_translate_disable(iommu);

		kfree(info);
	}

	loongarch_iommu_free_pagetable(ldomain->pgd, IOMMU_LEVEL_MAX);
	ldomain->pgd = NULL;
	kfree(ldomain);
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

static struct loongarch_iommu_info *loongarch_find_iommu_info(struct loongarch_iommu_domain *domain,
							struct loongarch_iommu *iommu)
{
	struct loongarch_iommu_info *info, *found = NULL;

	spin_lock(&domain->lock);
	list_for_each_entry(info, &domain->head, list) {
		if (info->iommu == iommu) {
			found = info;
			break;
		}
	}
	spin_unlock(&domain->lock);
	return found;
}

static struct loongarch_iommu_info *loongarch_attach_iommu(struct loongarch_iommu_domain *domain,
							struct loongarch_iommu *iommu)
{
	struct loongarch_iommu_info *info, *tmp;
	struct loongarch_dom_info *dom_info;
	bool found = false;
	unsigned long phys;

	info = loongarch_find_iommu_info(domain, iommu);
	if (info)
		return info;

	info = kzalloc_obj(*info);
	if (!info)
		return NULL;

	dom_info = kzalloc_obj(*dom_info);
	if (!dom_info) {
		kfree(info);
		return NULL;
	}

	dom_info->domain = domain;
	INIT_LIST_HEAD(&info->dev_list);
	info->iommu = iommu;
	info->id = loongarch_alloc_domain_id(iommu);
	if (info->id == -1) {
		kfree(dom_info);
		kfree(info);
		return NULL;
	}

	/*
	 * One domain can contain multiple VFIO devices managed
	 * by different IOMMU devices
	 */
	spin_lock(&domain->lock);

	/* check list again to prevent parallel adding */
	list_for_each_entry(tmp, &domain->head, list) {
		if (tmp->iommu == iommu) {
			found = true;
			break;
		}
	}

	if (!found) {
		/*
		 * One IOMMU can manage multiple VFIO devices across
		 * different domains
		 */
		spin_lock(&iommu->domain_lock);
		list_add(&dom_info->list, &iommu->dom_list);
		spin_unlock(&iommu->domain_lock);

		list_add(&info->list, &domain->head);
		phys = virt_to_phys(domain->pgd);
		loongarch_iommu_init_pgd(iommu, info->id, phys);
	}
	spin_unlock(&domain->lock);

	if (found) {
		loongarch_free_domain_id(iommu, info->id);
		kfree(dom_info);
		kfree(info);
		return tmp;
	}

	return info;
}

static int loongarch_iommu_attach_dev(struct iommu_domain *domain, struct device *dev,
				struct iommu_domain *old)
{
	struct loongarch_iommu_domain *ldomain = to_loongarch_iommu_domain(domain);
	struct pci_dev *pdev;
	struct loongarch_iommu_dev_info *dev_data;
	struct loongarch_iommu_info *info;
	struct loongarch_iommu *iommu;
	int ret;

	dev_data = dev_iommu_priv_get(dev);
	if (!dev_data)
		return -ENOENT;

	iommu = dev_data->iommu;
	if (!iommu)
		return -ENOENT;

	info = dev_data->iommu_info;
	if (info) {
		/* detach device from old domain */
		spin_lock(&info->devlock);
		loongarch_domain_detach_dev(dev_data);
		spin_unlock(&info->devlock);
		dev_data->domain = NULL;
	}

	ret = loongarch_iommu_bind_dev(dev_data);
	if (ret < 0)
		return ret;

	pdev = to_pci_dev(dev);
	pci_dbg(pdev, "attach to iommu devid %#x\n", iommu->devid);
	info = loongarch_attach_iommu(ldomain, iommu);
	if (!info) {
		loongarch_iommu_unbind_dev(dev_data);
		pci_err(pdev, "domain attach iommu failed\n");
		return -ENOMEM;
	}

	dev_data->domain = domain;
	loongarch_domain_attach_dev(info, dev_data);
	return 0;
}

static unsigned long *loongarch_iommu_get_ptep(void *pgdir, unsigned long vaddr, int level)
{
	int i;
	unsigned long *ptep = NULL, *pgtable, pte;

	pgtable = pgdir;
	for (i = IOMMU_LEVEL_MAX - 1; i >= level; i--) {
		ptep = iommu_pte_offset(pgtable, vaddr, i);
		pte = READ_ONCE(*ptep);

		/* vaddr is not mapped */
		if (!iommu_pte_present(pte))
			break;

		if (iommu_pte_huge(pte))
			break;

		if (i == level)
			break;

		pgtable = phys_to_virt(pte & IOMMU_PAGE_MASK);
	}

	return ptep;
}

static int loongarch_iommu_alloc_pgdir(struct loongarch_iommu_domain *domain,
				unsigned long *ptep, gfp_t gfp)
{
	void *addr;
	unsigned long pte;

	addr = iommu_alloc_pages_node_sz(domain->node, gfp, IOMMU_PAGE_SIZE);
	if (!addr)
		return -ENOMEM;

	pte = virt_to_phys(addr) & IOMMU_PAGE_MASK;
	pte |= IOMMU_PTE_RW;
	/* update pdir entry after pte entry */
	smp_wmb();
	WRITE_ONCE(*ptep, pte);
	return 0;
}

static int loongarch_iommu_split_huge(struct loongarch_iommu_domain *domain,
				unsigned long *pdir, gfp_t gfp)
{
	unsigned long *ptep, pte;
	void *addr;
	int i;

	addr = iommu_alloc_pages_node_sz(domain->node, gfp, IOMMU_PAGE_SIZE);
	if (!addr)
		return -ENOMEM;

	pte = READ_ONCE(*pdir) & IOMMU_HPAGE_MASK;
	pte |= IOMMU_PTE_RW;
	ptep = (unsigned long *)addr;
	for (i = 0; i < IOMMU_PTRS_PER_LEVEL; i++) {
		WRITE_ONCE(*ptep, pte);
		ptep++;
		pte += IOMMU_PAGE_SIZE;
	}

	pte = virt_to_phys(addr) & IOMMU_PAGE_MASK;
	pte |= IOMMU_PTE_RW;
	/* update pdir entry after pte entry */
	smp_wmb();
	WRITE_ONCE(*pdir, pte);
	return 0;
}

static size_t loongarch_iommu_vmap(struct loongarch_iommu_domain *domain, void *pgdir,
				unsigned long start, unsigned long end,
				phys_addr_t paddr, int level, gfp_t gfp)
{
	unsigned long next, old, step;
	unsigned long pte, *ptep, *pgtable;
	size_t size;
	bool split, mkhuge, mayhuge;
	int ret;

	old = start;
	level -= 1;
	ptep = iommu_pte_offset(pgdir, start, level);
	if (level == IOMMU_PGDIR_LEVEL0) {
		do {
			pte =  paddr | IOMMU_PTE_RW;
			WRITE_ONCE(*ptep, pte);
			ptep++;
			start += IOMMU_PAGE_SIZE;
			paddr += IOMMU_PAGE_SIZE;
		} while (start < end);

		return start - old;
	}

	if ((start ^ paddr) & (IOMMU_HPAGE_SIZE - 1))
		mayhuge = false;
	else
		mayhuge = true;

	do {
		next = iommu_ptable_end(start, end, level);
		step = next - start;
		split = mkhuge = false;
		pte = READ_ONCE(*ptep);
		if (level == IOMMU_PGDIR_LEVEL1) {
			if (mayhuge && !(step & (IOMMU_HPAGE_SIZE - 1))) {
				if (!iommu_pte_present(pte) || iommu_pte_huge(pte))
					mkhuge = true;
			} else if (iommu_pte_present(pte) && iommu_pte_huge(pte))
				split = true;
		}

		if (split) {
			ret = loongarch_iommu_split_huge(domain, ptep, gfp);
			if (ret < 0)
				break;

			pte = READ_ONCE(*ptep);
		}

		if (mkhuge) {
			pte =  (paddr & IOMMU_HPAGE_MASK) | IOMMU_PTE_RW | IOMMU_PTE_HUGE;
			WRITE_ONCE(*ptep, pte);
		} else {
			if (!iommu_pte_present(pte)) {
				ret = loongarch_iommu_alloc_pgdir(domain, ptep, gfp);
				if (ret < 0)
					break;

				pte = READ_ONCE(*ptep);
			}

			pgtable = phys_to_virt(pte & IOMMU_PAGE_MASK);
			size = loongarch_iommu_vmap(domain, pgtable, start,
						next, paddr, level, gfp);
			if ((start + size) != next) {
				start += size;
				break;
			}
		}

		ptep++;
		paddr += step;
		start = next;
	} while (start < end);

	return start - old;
}

static size_t loongarch_iommu_vunmap(struct loongarch_iommu_domain *domain, void *pgdir,
				unsigned long start, unsigned long end, int level)
{
	unsigned long next, old;
	unsigned long *ptep, *pgtable, pte;
	size_t size;
	int ret;

	old = start;
	level -= 1;
	ptep = iommu_pte_offset(pgdir, start, level);
	if (level == IOMMU_PGDIR_LEVEL0) {
		do {
			WRITE_ONCE(*ptep, 0);
			ptep++;
			start += IOMMU_PAGE_SIZE;
		} while (start < end);
		return start - old;
	}

	do {
		next = iommu_ptable_end(start, end, level);
		pte = READ_ONCE(*ptep);
		if (!iommu_pte_present(pte))
			continue;

		if (iommu_pte_huge(pte) && (next - start) < IOMMU_HPAGE_SIZE) {
			ret = loongarch_iommu_split_huge(domain, ptep, GFP_KERNEL_ACCOUNT);
			if (ret < 0)
				break;

			/* reload PTE after split huge */
			pte = READ_ONCE(*ptep);
		}

		if (iommu_pte_huge(pte))
			WRITE_ONCE(*ptep, 0);
		else {
			pgtable = phys_to_virt(pte & IOMMU_PAGE_MASK);
			size = loongarch_iommu_vunmap(domain, pgtable, start, next, level);
			if ((start + size) != next) {
				start += size;
				break;
			}

			if (size == IOMMU_LEVEL_SIZE(level)) {
				iommu_free_pages(pgtable);
				WRITE_ONCE(*ptep, 0);
			}
		}
	} while (ptep++, start = next, start < end);

	return start - old;
}

static int loongarch_iommu_map_pages(struct iommu_domain *domain, unsigned long iova,
				phys_addr_t paddr, size_t pgsize,
				size_t pgcount, int prot, gfp_t gfp,
				size_t *mapped)
{
	struct loongarch_iommu_domain *ldomain = to_loongarch_iommu_domain(domain);
	size_t len = pgsize * pgcount, map_size;

	paddr &= IOMMU_PAGE_MASK;
	map_size = loongarch_iommu_vmap(ldomain, ldomain->pgd, iova,
					iova + len, paddr, IOMMU_LEVEL_MAX,
					gfp);
	if (map_size != len)
		return -EFAULT;

	if (mapped)
		*mapped = len;

	return 0;
}

static size_t loongarch_iommu_unmap_pages(struct iommu_domain *domain,
				unsigned long iova, size_t pgsize,
				size_t pgcount,
				struct iommu_iotlb_gather *gather)
{
	struct loongarch_iommu_domain *ldomain = to_loongarch_iommu_domain(domain);
	size_t len = pgsize * pgcount, unmap_len;

	unmap_len = loongarch_iommu_vunmap(ldomain, ldomain->pgd, iova, iova + len,
					IOMMU_LEVEL_MAX);
	return unmap_len;
}

static phys_addr_t loongarch_iommu_iova_to_phys(struct iommu_domain *domain,
						dma_addr_t vaddr)
{
	struct loongarch_iommu_domain *ldomain = to_loongarch_iommu_domain(domain);
	phys_addr_t phys;
	unsigned long page_size, page_mask;
	unsigned long *ptep, pte;

	ptep = loongarch_iommu_get_ptep(ldomain->pgd, vaddr, IOMMU_PGDIR_LEVEL0);
	pte = READ_ONCE(*ptep);

	if (!iommu_pte_present(pte))
		return 0;

	if (iommu_pte_huge(pte)) {
		page_size = IOMMU_HPAGE_SIZE;
		page_mask = IOMMU_HPAGE_MASK;
	} else {
		page_size = IOMMU_PAGE_SIZE;
		page_mask = IOMMU_PAGE_MASK;
	}

	phys = pte & page_mask;
	phys |= vaddr & (page_size - 1);
	return phys;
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

/*
 * An IOMMU blocked domain is a security and safety mechanism used in modern
 * operating systems (like Linux and Windows) to sever a device's access to
 * system memory. When a device is attached to a "blocked" domain, the
 * Input-Output Memory Management Unit (IOMMU) denies all incoming Direct
 * Memory Access (DMA) transactions, acting as a safeguard during device
 * resets, surprises hot-unplugs, or to prevent malicious DMA attacks
 */
static int loongarch_iommu_attach_dev_blocked(struct iommu_domain *domain,
					struct device *dev,
					struct iommu_domain *old_domain)
{
	return 0;
}

static const struct iommu_domain_ops loongarch_iommu_blocked_ops = {
	.attach_dev = loongarch_iommu_attach_dev_blocked,
};

static struct iommu_domain loongarch_iommu_blocked_domain = {
	.type = IOMMU_DOMAIN_BLOCKED,
	.ops = &loongarch_iommu_blocked_ops,
};

static int loongarch_iommu_attach_dev_identity(struct iommu_domain *domain,
					struct device *dev,
					struct iommu_domain *old)
{
	struct loongarch_iommu_dev_info *dev_data;
	struct loongarch_iommu_info *info;

	if (!dev_is_pci(dev))
		return 0;

	if (old == domain || !old)
		return 0;

	/* teardown old domain */
	dev_data = dev_iommu_priv_get(dev);
	if (!dev_data)
		return 0;

	info = dev_data->iommu_info;
	if (info) {
		spin_lock(&info->devlock);
		loongarch_domain_detach_dev(dev_data);
		spin_unlock(&info->devlock);
		dev_data->domain = NULL;
	}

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
	.blocked_domain = &loongarch_iommu_blocked_domain,
	.capable = loongarch_iommu_capable,
	.domain_alloc_paging = loongarch_iommu_domain_alloc,
	.probe_device = loongarch_iommu_probe_device,
	.release_device = loongarch_iommu_release_device,
	.device_group = loongarch_iommu_device_group,
	.def_domain_type = loongarch_iommu_def_domain_type,
	.owner = THIS_MODULE,
	.default_domain_ops = &(const struct iommu_domain_ops) {
		.attach_dev	 = loongarch_iommu_attach_dev,
		.map_pages	 = loongarch_iommu_map_pages,
		.unmap_pages	 = loongarch_iommu_unmap_pages,
		.iova_to_phys	 = loongarch_iommu_iova_to_phys,
		.flush_iotlb_all = loongarch_iommu_flush_iotlb_all,
		.iotlb_sync	 = loongarch_iommu_iotlb_sync,
		.free		 = loongarch_iommu_domain_free,
	}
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
