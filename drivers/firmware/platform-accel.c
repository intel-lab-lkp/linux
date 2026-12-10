// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/acpi.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/miscdevice.h>
#include <linux/iommu.h>
#include <linux/cpufeature.h>
#include <linux/pgtable.h>

struct platform_accel {
	struct platform_device *pdev;
	resource_size_t phys_size;
	phys_addr_t phys_base;
	struct miscdevice misc;
	struct mutex lock;
	struct list_head files;
	bool present;
};

struct platform_accel_file {
	struct address_space *mapping;
	struct platform_accel *dev;
	struct list_head list;
};

static int platform_accel_open(struct inode *inode, struct file *filep)
{
	struct miscdevice *misc = filep->private_data;
	struct platform_accel *dev = container_of(misc, struct platform_accel, misc);
	struct platform_accel_file *priv;
	int ret;

	priv = kzalloc_obj(struct platform_accel_file);
	if (!priv)
		return -ENOMEM;
	guard(mutex)(&dev->lock);
	if (!dev->present) {
		ret = -ENODEV;
		goto err_free;
	}
	ret = iommu_sva_bind_device_no_iommu(&dev->pdev->dev, current->mm);
	if (ret)
		goto err_free;
	priv->dev = dev;
	priv->mapping = filep->f_mapping;
	list_add(&priv->list, &dev->files);
	filep->private_data = priv;
	return nonseekable_open(inode, filep);
err_free:
	kfree(priv);
	return ret;
}

static int platform_accel_release(struct inode *inode, struct file *filep)
{
	struct platform_accel_file *priv = filep->private_data;

	guard(mutex)(&priv->dev->lock);
	list_del(&priv->list);
	kfree(priv);
	return 0;
}

static int platform_accel_mmap_prepare(struct vm_area_desc *desc)
{
	struct platform_accel_file *priv = desc->file->private_data;
	struct platform_accel *dev = priv->dev;

	guard(mutex)(&dev->lock);
	if (!dev->present)
		return -ENODEV;
	if (!vma_desc_test(desc, VMA_SHARED_BIT))
		return -EINVAL;
	desc->page_prot = pgprot_device(desc->page_prot);
	vma_desc_set_flags(desc, VMA_DONTCOPY_BIT, VMA_DONTDUMP_BIT);
	mmap_action_simple_ioremap(desc, dev->phys_base, dev->phys_size);
	return 0;
}

static const struct file_operations platform_accel_fops = {
	.owner = THIS_MODULE,
	.open = platform_accel_open,
	.release = platform_accel_release,
	.mmap_prepare = platform_accel_mmap_prepare,
};

static struct platform_accel platform_accel_dev_cpacf = {
	.misc = {
		.name = "platform-accel-cpacf",
		.minor = MISC_DYNAMIC_MINOR,
		.fops = &platform_accel_fops,
		.mode = 0666,
	},
	.lock = __MUTEX_INITIALIZER(platform_accel_dev_cpacf.lock),
	.files = LIST_HEAD_INIT(platform_accel_dev_cpacf.files),
};

static struct platform_accel platform_accel_dev_dfltcc = {
	.misc = {
		.name = "platform-accel-dfltcc",
		.minor = MISC_DYNAMIC_MINOR,
		.fops = &platform_accel_fops,
		.mode = 0666,
	},
	.lock = __MUTEX_INITIALIZER(platform_accel_dev_dfltcc.lock),
	.files = LIST_HEAD_INIT(platform_accel_dev_dfltcc.files),
};

static int platform_accel_do_platform_probe(struct platform_device *pdev)
{
	struct platform_accel *dev = platform_get_drvdata(pdev);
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

static int platform_accel_probe(struct platform_device *pdev)
{
	struct platform_accel *dev;
	int err;

	dev = (struct platform_accel *)device_get_match_data(&pdev->dev);
	if (!dev)
		return -EINVAL;
	scoped_guard(mutex, &dev->lock) {
		if (dev->present)
			return -EBUSY;
		platform_set_drvdata(pdev, dev);
		err = platform_accel_do_platform_probe(pdev);
		if (err) {
			platform_set_drvdata(pdev, NULL);
			return err;
		}
		dev->present = true;
	}
	err = misc_register(&dev->misc);
	if (!err)
		return 0;
	scoped_guard(mutex, &dev->lock) {
		dev->present = false;
		dev->pdev = NULL;
	}
	platform_set_drvdata(pdev, NULL);
	return err;
}

static void platform_accel_remove(struct platform_device *pdev)
{
	struct platform_accel *dev = platform_get_drvdata(pdev);
	struct platform_accel_file *priv, *tmp;

	scoped_guard(mutex, &dev->lock)
		dev->present = false;
	misc_deregister(&dev->misc);
	scoped_guard(mutex, &dev->lock) {
		list_for_each_entry_safe(priv, tmp, &dev->files, list)
			unmap_mapping_range(priv->mapping, 0, 0, 1);
		platform_set_drvdata(pdev, NULL);
		dev->pdev = NULL;
	}
}

static const struct of_device_id platform_accel_of_match[] = {
	{ .compatible = "ibm,platform-accel-v1.0-cpacf", .data = &platform_accel_dev_cpacf },
	{ .compatible = "ibm,platform-accel-v1.0-dfltcc", .data = &platform_accel_dev_dfltcc },
	{ }
};
MODULE_DEVICE_TABLE(of, platform_accel_of_match);

static const struct acpi_device_id platform_accel_acpi_match[] = {
	{ .id = "IBM077A", .driver_data = (kernel_ulong_t)&platform_accel_dev_cpacf },
	{ .id = "IBM077B", .driver_data = (kernel_ulong_t)&platform_accel_dev_dfltcc },
	{ }
};
MODULE_DEVICE_TABLE(acpi, platform_accel_acpi_match);

static struct platform_driver platform_accel_driver = {
	.probe = platform_accel_probe,
	.remove = platform_accel_remove,
	.driver = {
		.name = "platform-accel",
		.of_match_table = platform_accel_of_match,
		.acpi_match_table = platform_accel_acpi_match,
	}
};
module_platform_driver(platform_accel_driver);

MODULE_AUTHOR("IBM Corporation");
MODULE_DESCRIPTION("IBM s390 ARM acceleration platform driver");
MODULE_LICENSE("GPL");
