// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm CLA driver - vfio-mdev interface
 *
 * Copyright 2026 Arm Limited.
 */

#include <linux/cpuhplock.h>
#include <linux/vfio.h>
#include <linux/mdev.h>

#include "arm-cla.h"

struct cla_mdev {
	struct vfio_device vdev;
	struct cla_dev *dev;
	enum cla_mdev_type type;
};

static bool cla_mdev_ready;

/*
 * Logical CPU number. After mdev creation, this attribute appears in
 * /sys/bus/mdev/devices/$uuid/cpu
 *
 * This information is crucial to the user, because the device is only
 * accessible from this CPU.
 */
static ssize_t cpu_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct cla_mdev *mdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", mdev->dev->cpu);
}
DEVICE_ATTR_RO(cpu);

static const struct attribute *const cla_mdev_sysfs_attrs[] = {
	&dev_attr_cpu.attr, /* CPU ID */
	NULL,
};
ATTRIBUTE_GROUPS(cla_mdev_sysfs);

static const struct mdev_type cla_mdev_types[CLA_MDEV_NUM_TYPES] = {
	/*
	 * Assign the PL0 and PL1 registers, with PL2 controlled by the
	 * kernel (or hypervisor)
	 */
	[CLA_MDEV_TYPE_PL1] = {
		.sysfs_name = "pl1",
		.pretty_name = "CLA PL1 and PL0 registers exclusively owned",
	},
};

static int cla_mdev_switch_ctx(struct cla_dev *dev, struct cla_ctx *prev,
			       struct cla_ctx *next)
{
	struct cla_call_on_cpu *call = &dev->call;

	lockdep_assert_cpus_held();

	/*
	 * No race with reassignment work because we're holding the domain lock
	 * and we're domain->assigned_ctx.
	 */
	call->sched.prev_ctx = prev;
	call->sched.next_ctx = next;
	call->ret = 0;
	if (dev->worker && !dev->broken)
		kthread_queue_work(dev->worker, &call->switch_ctx);

	kthread_flush_work(&call->switch_ctx);

	return call->ret;
}

/*
 * Perform a RESET on all accelerators for this dev and clear the CLA
 * regs. The VMM calls this when rebooting a VM. It doesn't need to be
 * efficient. Other devices in the domain are not reset.
 */
static int cla_mdev_reset(struct cla_mdev *mdev)
{
	int ret = 0;
	struct cla_ctx *ctx;
	struct cla_dev *dev = mdev->dev;
	struct cla_domain *domain = dev->domain;

	/* Hotplug callbacks may take domain->lock, so acquire this first. */
	cpus_read_lock();
	mutex_lock(&domain->lock);
	if (domain->broken) {
		ret = -EIO;
		goto out_unlock;
	}

	ctx = domain->assigned_ctx;
	/*
	 * This function is only reachable when a valid PL1 ctx corresponding to
	 * the VM is assigned to the domain: cla_mdev_open_device() waits for
	 * the ctx to be assigned, and the ctx only gets deassigned when the
	 * file has no reference anymore (no ioctl possible). So the following
	 * are all bugs.
	 */
	if (WARN_ON(!ctx) ||
	    WARN_ON(!cla_ctx_is_pl1(ctx)) ||
	    WARN_ON(ctx->key.kvm != mdev->vdev.kvm)) {
		ret = -EINVAL;
		goto out_unlock;
	}

	/*
	 * This provides a clean config. The stage 1 MTC is clear. The
	 * accelerators and CLA regs are reset.
	 */
	ret = cla_mdev_switch_ctx(dev, ctx, NULL);
	if (ret)
		goto out_unlock;

	ret = cla_mdev_switch_ctx(dev, NULL, ctx);
out_unlock:
	if (ret)
		cla_domain_set_broken(domain);
	mutex_unlock(&domain->lock);
	cpus_read_unlock();
	return ret;
}

static int cla_mdev_open_device(struct vfio_device *vdev)
{
	struct cla_mdev *mdev =
		container_of(vdev, struct cla_mdev, vdev);
	struct cla_domain *domain = mdev->dev->domain;
	struct cla_ctx_key key = CLA_CTX_KEY_PL1(vdev->kvm);
	struct cla_ctx *ctx;
	int ret;

	/*
	 * The user registers a KVM instance with this VFIO group. We use it to
	 * program the stage-2 MTC. stage-1 MTC is managed by the user/guest.
	 * KVM, if present, is valid for the lifetime of the vfio device file.
	 */
	if (!vdev->kvm)
		return -EINVAL;

	/*
	 * Obtain a context for exclusive assignment. If other contexts exist
	 * for this domain, this returns an error. Other devices assigned to the
	 * same VM within the same domain get the same context.
	 */
	ctx = cla_ctx_create(domain, &key);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	mutex_lock(&domain->lock);
	if (domain->broken) {
		ret = -EIO;
		goto err_destroy;
	}

	/* Not assigned and not queued, assign it. */
	if (domain->assigned_ctx != ctx && list_empty(&ctx->queue_node)) {
		list_add_tail(&ctx->queue_node, &domain->queued_ctxs);
		cla_domain_schedule_reassignment(domain);
	}
	mutex_unlock(&domain->lock);

	ret = wait_event_interruptible(ctx->waitq,
				       READ_ONCE(domain->assigned_ctx) == ctx ||
				       READ_ONCE(domain->broken));

	mutex_lock(&domain->lock);
	/*
	 * At this point the context is either assigned or still in the queue
	 * (if we were interrupted). In case of error, cla_ctx_destroy() kills the
	 * context and deassigns it.
	 */
	if (ret)
		goto err_destroy;

	if (domain->broken) {
		ret = -EIO;
		goto err_destroy;
	}
	mutex_unlock(&domain->lock);
	return 0;

err_destroy:
	mutex_unlock(&domain->lock);
	cla_ctx_destroy(domain, &key);
	return ret;
}

static void cla_mdev_close_device(struct vfio_device *vdev)
{
	struct cla_mdev *mdev =
		container_of(vdev, struct cla_mdev, vdev);
	struct cla_ctx_key key = CLA_CTX_KEY_PL1(vdev->kvm);

	cla_ctx_destroy(mdev->dev->domain, &key);
}

static long cla_mdev_ioctl(struct vfio_device *vdev, unsigned int cmd,
			       unsigned long arg)
{
	struct cla_mdev *mdev =
		container_of(vdev, struct cla_mdev, vdev);
	unsigned long minsz;

	switch (cmd) {
	case VFIO_DEVICE_GET_INFO:
	{
		struct vfio_device_info info;

		minsz = offsetofend(struct vfio_device_info, num_irqs);

		if (copy_from_user(&info, (void __user *)arg, minsz))
			return -EFAULT;

		if (info.argsz < minsz)
			return -EINVAL;

		info.flags = VFIO_DEVICE_FLAGS_PLATFORM |
			     VFIO_DEVICE_FLAGS_RESET;
		info.num_regions = 1;
		info.num_irqs = 0;

		if (copy_to_user((void __user *)arg, &info, minsz))
			return -EFAULT;

		return 0;
	}
	case VFIO_DEVICE_RESET:
		return cla_mdev_reset(mdev);
	case VFIO_DEVICE_GET_IRQ_INFO:
	case VFIO_DEVICE_SET_IRQS:
	default:
		return -EINVAL;
	}
	return -ENOTTY;
}

static int cla_mdev_get_region_info_caps(struct vfio_device *vdev,
					  struct vfio_region_info *region_info,
					  struct vfio_info_cap *caps)
{
	if (region_info->index != 0)
		return -EINVAL;

	region_info->offset = 0;
	region_info->size = 2 * CLA_REG_SIZE;
	region_info->flags = VFIO_REGION_INFO_FLAG_MMAP |
			     VFIO_REGION_INFO_FLAG_READ |
			     VFIO_REGION_INFO_FLAG_WRITE;
	return 0;
}

/* Mmap PL0 + PL1 frames. */
static int cla_mdev_mmap(struct vfio_device *vdev, struct vm_area_struct *vma)
{
	struct cla_mdev *mdev =
		container_of(vdev, struct cla_mdev, vdev);
	unsigned long vm_flags_required = VM_SHARED | VM_READ | VM_WRITE;
	size_t map_size = vma->vm_end - vma->vm_start;
	size_t region_size = 2 * CLA_REG_SIZE;

	if (vma->vm_pgoff != 0)
		return -EINVAL;

	if (vma->vm_end < vma->vm_start)
		return -EINVAL;
	if (map_size != region_size)
		return -EINVAL;
	if ((vma->vm_flags & vm_flags_required) != vm_flags_required)
		return -EINVAL;
	if (vma->vm_flags & VM_EXEC)
		return -EINVAL;

	vm_flags_mod(vma, VM_DONTCOPY | VM_DONTDUMP | VM_DONTEXPAND |
			  VM_IO | VM_PFNMAP, VM_MAYEXEC);
	vma->vm_page_prot = pgprot_device(vma->vm_page_prot);

	return remap_pfn_range(vma, vma->vm_start, mdev->dev->pfn, map_size,
			       vma->vm_page_prot);
}

static const struct vfio_device_ops cla_mdev_pl1_ops = {
	.name = "vfio-arm-cla-pl1",
	.open_device = cla_mdev_open_device,
	.close_device = cla_mdev_close_device,
	.ioctl = cla_mdev_ioctl,
	.get_region_info_caps = cla_mdev_get_region_info_caps,
	.mmap = cla_mdev_mmap,
};

/*
 * Admin creates an mdev device
 *
 *	uuid=$(uuidgen)
 *	echo $uuid > /sys/class/mdev_bus/<pdev>/mdev_supported_types/arm-cla-pl1/create
 */
static int cla_mdev_probe(struct mdev_device *mdev)
{
	int ret = -ENODEV;
	struct cla_dev *dev;
	enum cla_mdev_type type;
	struct cla_mdev *cla_mdev;

	/* Ensure the module isn't being removed */
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;

	/* Ensure the module has finished initializing */
	if (!smp_load_acquire(&cla_mdev_ready))
		goto err_put_module;

	dev = dev_get_drvdata(mdev->dev.parent);
	type = mdev->type - dev->mdev_types;

	ret = -EINVAL;
	if (WARN_ON(type < 0 || type >= CLA_MDEV_NUM_TYPES))
		goto err_put_module;

	cla_mdev = vfio_alloc_device(cla_mdev, vdev, &mdev->dev,
				     &cla_mdev_pl1_ops);
	if (IS_ERR(cla_mdev)) {
		ret = PTR_ERR(cla_mdev);
		goto err_put_module;
	}

	cla_mdev->dev = dev;
	cla_mdev->type = type;

	dev_set_drvdata(&mdev->dev, cla_mdev);

	ret = iommu_group_add_device(dev->domain->iommu_group, &mdev->dev);
	if (ret)
		goto err_put_vdev;

	ret = vfio_register_cpu_mmu_dev(&cla_mdev->vdev);
	if (ret)
		goto err_put_group;

	return 0;

err_put_group:
	iommu_group_remove_device(&mdev->dev);
err_put_vdev:
	dev_set_drvdata(&mdev->dev, NULL);
	vfio_put_device(&cla_mdev->vdev);
err_put_module:
	module_put(THIS_MODULE);
	return ret;
}

/*
 * Admin removes an mdev device
 *
 *	echo 1 > /sys/bus/mdev/devices/$uuid/remove
 */
static void cla_mdev_remove(struct mdev_device *mdev)
{
	struct cla_mdev *cla_mdev = dev_get_drvdata(&mdev->dev);

	vfio_unregister_group_dev(&cla_mdev->vdev);
	iommu_group_remove_device(&mdev->dev);
	dev_set_drvdata(&mdev->dev, NULL);
	vfio_put_device(&cla_mdev->vdev);
	module_put(THIS_MODULE);
}

static struct mdev_driver cla_mdev_driver = {
	.device_api = VFIO_DEVICE_API_PLATFORM_STRING,
	.max_instances = 1,
	.driver = {
		.name = "arm-cla-mdev",
		.owner = THIS_MODULE,
		.mod_name = KBUILD_MODNAME,
		.dev_groups = cla_mdev_sysfs_groups,
	},
	.probe = cla_mdev_probe,
	.remove	= cla_mdev_remove,
};

/* Allocate IOMMU groups so VFIO can create its groups based on CLA domains */
int cla_domain_mdev_init(struct cla_domain *domain)
{
	struct iommu_group *iommu_group;

	if (cla_kernel_pl < 2)
		return 0;

	iommu_group = iommu_group_alloc();
	if (IS_ERR(iommu_group))
		return PTR_ERR(iommu_group);

	domain->iommu_group = iommu_group;
	return 0;
}

void cla_domain_mdev_exit(struct cla_domain *domain)
{
	iommu_group_put(domain->iommu_group);
}

int __init cla_mdev_init(void)
{
	int i, j;
	int ret;
	struct cla_dev *dev;

	if (cla_kernel_pl < 2)
		return 0;

	ret = mdev_register_driver(&cla_mdev_driver);
	if (ret)
		return ret;

	for (i = 0; i < cla_nr_devs; i++) {
		dev = cla_lut_pg[i];

		/*
		 * mdev_type is a kobj in sysfs, so it cannot be shared between
		 * CLAs. Each CLA needs its own instance.
		 */
		BUILD_BUG_ON(sizeof(cla_mdev_types) != sizeof(dev->mdev_types));
		memcpy(dev->mdev_types, cla_mdev_types, sizeof(cla_mdev_types));
		for (j = 0; j < CLA_MDEV_NUM_TYPES; j++)
			dev->mdev_types_ptr[j] = &dev->mdev_types[j];

		ret = mdev_register_parent(&dev->mdev_parent, dev->dev,
					   &cla_mdev_driver, dev->mdev_types_ptr,
					   CLA_MDEV_NUM_TYPES);
		if (ret)
			goto err_unregister;
	}

	return 0;

err_unregister:
	for (i--; i >= 0; i--) {
		dev = cla_lut_pg[i];
		mdev_unregister_parent(&dev->mdev_parent);
	}
	mdev_unregister_driver(&cla_mdev_driver);
	return ret;
}

/* Enable the interface, once the module initialization is complete */
void __init cla_mdev_enable(void)
{
	/* Synchronize with cla_mdev_probe() */
	smp_store_release(&cla_mdev_ready, true);
}

void cla_mdev_exit(void)
{
	int i;

	if (cla_kernel_pl < 2)
		return;

	for (i = 0; i < cla_nr_devs; i++) {
		struct cla_dev *dev = cla_lut_pg[i];

		mdev_unregister_parent(&dev->mdev_parent);
	}
	mdev_unregister_driver(&cla_mdev_driver);
}
