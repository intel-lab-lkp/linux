// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/acpi.h>
#include <linux/mm.h>
#include <linux/miscdevice.h>
#include <linux/iommu.h>
#include <linux/pgtable.h>

struct sfa {
	struct platform_device *pdev;
	resource_size_t phys_size;
	phys_addr_t phys_base;
	struct miscdevice misc;
	struct mutex lock;
	struct list_head files;
	u64 devid;
	bool present;
	bool allocated;
};

struct sfa_file {
	struct address_space *mapping;
	struct sfa *dev;
	struct inode *inode;
	struct list_head list;
	refcount_t ref;
	u64 devid;
};

static void sfa_file_put(struct sfa_file *priv)
{
	if (!refcount_dec_and_test(&priv->ref))
		return;
	iput(priv->inode);
	kfree(priv);
}

static int sfa_open(struct inode *inode, struct file *filep)
{
	struct miscdevice *misc = filep->private_data;
	struct sfa *dev = container_of(misc, struct sfa, misc);
	struct sfa_file *priv __free(kfree) = NULL;

	priv = kzalloc_obj(struct sfa_file);
	if (!priv)
		return -ENOMEM;

	guard(mutex)(&dev->lock);

	if (!dev->present)
		return -ENODEV;

	refcount_set(&priv->ref, 1);
	priv->dev = dev;
	priv->devid = dev->devid;
	priv->mapping = filep->f_mapping;
	priv->inode = igrab(filep->f_inode);
	list_add(&priv->list, &dev->files);
	filep->private_data = priv;
	retain_and_null_ptr(priv);
	return nonseekable_open(inode, filep);
}

static int sfa_release(struct inode *inode, struct file *filep)
{
	struct sfa_file *priv = filep->private_data;

	scoped_guard(mutex, &priv->dev->lock)
		list_del_init(&priv->list);

	sfa_file_put(priv);
	return 0;
}

static int sfa_mapped(unsigned long start, unsigned long end, pgoff_t pgoff,
		      const struct file *filep, void **vm_private_data)
{
	struct sfa_file *priv = filep->private_data;
	struct sfa *dev = priv->dev;

	guard(mutex)(&dev->lock);

	if (!dev->present || priv->devid != dev->devid)
		return -ENODEV;

	return iommu_sva_bind_device_no_iommu(&dev->pdev->dev, current->mm);
}

static const struct vm_operations_struct sfa_vm_ops = {
	.mapped = sfa_mapped,
};

static int sfa_mmap_prepare(struct vm_area_desc *desc)
{
	struct sfa_file *priv = desc->file->private_data;
	struct sfa *dev = priv->dev;

	guard(mutex)(&dev->lock);

	if (!dev->present || priv->devid != dev->devid)
		return -ENODEV;

	if (desc->pgoff != 0)
		return -EINVAL;

	if (vma_desc_size(desc) > dev->phys_size)
		return -EINVAL;

	if (!vma_desc_test(desc, VMA_SHARED_BIT))
		return -EINVAL;

	desc->page_prot = pgprot_device(desc->page_prot);
	vma_desc_set_flags(desc, VMA_DONTCOPY_BIT);
	desc->vm_ops = &sfa_vm_ops;
	mmap_action_simple_ioremap(desc, dev->phys_base, dev->phys_size);
	return 0;
}

static const struct file_operations sfa_fops = {
	.owner = THIS_MODULE,
	.open = sfa_open,
	.release = sfa_release,
	.mmap_prepare = sfa_mmap_prepare,
};

static struct sfa sfa_dev_cpacf = {
	.misc = {
		.name = "ibm-sfa-cpacf",
		.minor = MISC_DYNAMIC_MINOR,
		.fops = &sfa_fops,
		.mode = 0666,
	},
	.lock = __MUTEX_INITIALIZER(sfa_dev_cpacf.lock),
	.files = LIST_HEAD_INIT(sfa_dev_cpacf.files),
};

static struct sfa sfa_dev_dfltcc = {
	.misc = {
		.name = "ibm-sfa-dfltcc",
		.minor = MISC_DYNAMIC_MINOR,
		.fops = &sfa_fops,
		.mode = 0666,
	},
	.lock = __MUTEX_INITIALIZER(sfa_dev_dfltcc.lock),
	.files = LIST_HEAD_INIT(sfa_dev_dfltcc.files),
};

static int sfa_do_platform_probe(struct platform_device *pdev)
{
	struct sfa *dev = platform_get_drvdata(pdev);
	struct resource *res;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	if (!IS_ALIGNED(res->start, PAGE_SIZE))
		return -EINVAL;

	if (!IS_ALIGNED(resource_size(res), PAGE_SIZE))
		return -EINVAL;

	if (!devm_request_mem_region(&pdev->dev, res->start, resource_size(res), KBUILD_MODNAME))
		return -EBUSY;

	dev->phys_base = res->start;
	dev->phys_size = resource_size(res);
	dev->pdev = pdev;
	return 0;
}

static int sfa_probe(struct platform_device *pdev)
{
	struct sfa *dev;
	int err;

	dev = (struct sfa *)device_get_match_data(&pdev->dev);
	if (!dev)
		return -EINVAL;

	scoped_guard(mutex, &dev->lock) {
		if (dev->allocated)
			return -EBUSY;
		platform_set_drvdata(pdev, dev);
		err = sfa_do_platform_probe(pdev);
		if (err) {
			platform_set_drvdata(pdev, NULL);
			return err;
		}
		dev->present = true;
		dev->allocated = true;
	}

	err = misc_register(&dev->misc);
	if (!err)
		return 0;
	scoped_guard(mutex, &dev->lock) {
		dev->present = false;
		dev->allocated = false;
		dev->pdev = NULL;
	}

	platform_set_drvdata(pdev, NULL);
	return err;
}

static void sfa_remove(struct platform_device *pdev)
{
	struct sfa *dev = platform_get_drvdata(pdev);
	struct sfa_file *priv;

	scoped_guard(mutex, &dev->lock) {
		dev->present = false;
		dev->devid++;
		platform_set_drvdata(pdev, NULL);
		dev->pdev = NULL;
	}

	misc_deregister(&dev->misc);

	while (true) {
		scoped_guard(mutex, &dev->lock) {
			if (list_empty(&dev->files)) {
				dev->allocated = false;
				return;
			}
			priv = list_first_entry(&dev->files, struct sfa_file, list);
			list_del_init(&priv->list);
			refcount_inc(&priv->ref);
		}
		unmap_mapping_range(priv->mapping, 0, 0, 1);
		sfa_file_put(priv);
	}
}

static const struct of_device_id sfa_of_match[] = {
	{ .compatible = "ibm,sfa-v1.0-cpacf", .data = &sfa_dev_cpacf },
	{ .compatible = "ibm,sfa-v1.0-dfltcc", .data = &sfa_dev_dfltcc },
	{ }
};
MODULE_DEVICE_TABLE(of, sfa_of_match);

static const struct acpi_device_id sfa_acpi_match[] = {
	{ .id = "IBM077A", .driver_data = (kernel_ulong_t)&sfa_dev_cpacf },
	{ .id = "IBM077B", .driver_data = (kernel_ulong_t)&sfa_dev_dfltcc },
	{ }
};
MODULE_DEVICE_TABLE(acpi, sfa_acpi_match);

static struct platform_driver sfa_driver = {
	.probe = sfa_probe,
	.remove = sfa_remove,
	.driver = {
		.name = "ibm-sfa",
		.of_match_table = sfa_of_match,
		.acpi_match_table = sfa_acpi_match,
	}
};
module_platform_driver(sfa_driver);

MODULE_AUTHOR("IBM Corporation");
MODULE_DESCRIPTION("IBM s390 ARM acceleration platform driver");
MODULE_LICENSE("GPL");
