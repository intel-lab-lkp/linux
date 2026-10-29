// SPDX-License-Identifier: GPL-2.0-only
/*
 * VFIO-KVM bridge pseudo device
 *
 * Copyright (C) 2013 Red Hat, Inc.  All rights reserved.
 *     Author: Alex Williamson <alex.williamson@redhat.com>
 */

#include <linux/errno.h>
#include <linux/file.h>
#include <linux/kvm_host.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/irq.h>
#include <linux/msi.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vfio.h>
#include "vfio.h"

#ifdef CONFIG_SPAPR_TCE_IOMMU
#include <asm/kvm_ppc.h>
#endif

struct kvm_vfio_file {
	struct list_head node;
	struct file *file;
#ifdef CONFIG_SPAPR_TCE_IOMMU
	struct iommu_group *iommu_group;
#endif
};

struct kvm_vfio {
	struct list_head file_list;
	struct mutex lock;
	bool noncoherent;
};

static void kvm_vfio_file_set_kvm(struct file *vfio_file, struct file *kvm)
{
	void (*fn)(struct file *vfio_file, struct file *kvm);

	fn = symbol_get(vfio_file_set_kvm);
	if (!fn)
		return;

	fn(vfio_file, kvm);

	symbol_put(vfio_file_set_kvm);
}

static bool kvm_vfio_file_enforced_coherent(struct file *file)
{
	bool (*fn)(struct file *file);
	bool ret;

	fn = symbol_get(vfio_file_enforced_coherent);
	if (!fn)
		return false;

	ret = fn(file);

	symbol_put(vfio_file_enforced_coherent);

	return ret;
}

static bool kvm_vfio_file_is_valid(struct file *file)
{
	bool (*fn)(struct file *file);
	bool ret;

	fn = symbol_get(vfio_file_is_valid);
	if (!fn)
		return false;

	ret = fn(file);

	symbol_put(vfio_file_is_valid);

	return ret;
}

#ifdef CONFIG_SPAPR_TCE_IOMMU
static struct iommu_group *kvm_vfio_file_iommu_group(struct file *file)
{
	struct iommu_group *(*fn)(struct file *file);
	struct iommu_group *ret;

	fn = symbol_get(vfio_file_iommu_group);
	if (!fn)
		return NULL;

	ret = fn(file);

	symbol_put(vfio_file_iommu_group);

	return ret;
}

static void kvm_spapr_tce_release_vfio_group(struct kvm *kvm,
					     struct kvm_vfio_file *kvf)
{
	if (WARN_ON_ONCE(!kvf->iommu_group))
		return;

	kvm_spapr_tce_release_iommu_group(kvm, kvf->iommu_group);
	iommu_group_put(kvf->iommu_group);
	kvf->iommu_group = NULL;
}
#endif

/*
 * Groups/devices can use the same or different IOMMU domains. If the same
 * then adding a new group/device may change the coherency of groups/devices
 * we've previously been told about. We don't want to care about any of
 * that so we retest each group/device and bail as soon as we find one that's
 * noncoherent.  This means we only ever [un]register_noncoherent_dma once
 * for the whole device.
 */
static void kvm_vfio_update_coherency(struct kvm_device *dev)
{
	struct kvm_vfio *kv = dev->private;
	bool noncoherent = false;
	struct kvm_vfio_file *kvf;

	list_for_each_entry(kvf, &kv->file_list, node) {
		if (!kvm_vfio_file_enforced_coherent(kvf->file)) {
			noncoherent = true;
			break;
		}
	}

	if (noncoherent != kv->noncoherent) {
		kv->noncoherent = noncoherent;

		if (kv->noncoherent)
			kvm_arch_register_noncoherent_dma(dev->kvm);
		else
			kvm_arch_unregister_noncoherent_dma(dev->kvm);
	}
}

static int kvm_vfio_file_add(struct kvm_device *dev, unsigned int fd)
{
	struct kvm_vfio *kv = dev->private;
	struct kvm_vfio_file *kvf;
	struct file *kvm_file __free(fput) = NULL;
	struct file *filp __free(fput) = NULL;

	filp = fget(fd);
	if (!filp)
		return -EBADF;

	/* Ensure the FD is a vfio FD. */
	if (!kvm_vfio_file_is_valid(filp))
		return -EINVAL;

	kvm_file = get_file_active(&dev->kvm->file);
	if (!kvm_file)
		return -ENOENT;

	guard(mutex)(&kv->lock);

	list_for_each_entry(kvf, &kv->file_list, node) {
		if (kvf->file == filp)
			return -EEXIST;
	}

	kvf = kzalloc_obj(*kvf, GFP_KERNEL_ACCOUNT);
	if (!kvf)
		return -ENOMEM;

	kvf->file = get_file(filp);
	list_add_tail(&kvf->node, &kv->file_list);

	kvm_vfio_file_set_kvm(kvf->file, kvm_file);
	kvm_vfio_update_coherency(dev);

	return 0;
}

static void kvm_vfio_file_free(struct kvm_device *dev, struct kvm_vfio_file *kvf)
{
#ifdef CONFIG_SPAPR_TCE_IOMMU
	kvm_spapr_tce_release_vfio_group(dev->kvm, kvf);
#endif
	kvm_vfio_file_set_kvm(kvf->file, NULL);
	fput(kvf->file);
	list_del(&kvf->node);
	kfree(kvf);
}

static int kvm_vfio_file_del(struct kvm_device *dev, unsigned int fd)
{
	struct kvm_vfio *kv = dev->private;
	struct kvm_vfio_file *kvf;
	CLASS(fd, f)(fd);

	if (fd_empty(f))
		return -EBADF;

	guard(mutex)(&kv->lock);

	list_for_each_entry(kvf, &kv->file_list, node) {
		if (kvf->file == fd_file(f)) {
			kvm_vfio_file_free(dev, kvf);
			kvm_vfio_update_coherency(dev);
			return 0;
		}
	}

	return -ENOENT;
}

#ifdef CONFIG_SPAPR_TCE_IOMMU
static int kvm_vfio_file_set_spapr_tce(struct kvm_device *dev,
				       void __user *arg)
{
	struct kvm_vfio_spapr_tce param;
	struct kvm_vfio *kv = dev->private;
	struct kvm_vfio_file *kvf;

	if (copy_from_user(&param, arg, sizeof(struct kvm_vfio_spapr_tce)))
		return -EFAULT;

	CLASS(fd, f)(param.groupfd);
	if (fd_empty(f))
		return -EBADF;

	guard(mutex)(&kv->lock);

	list_for_each_entry(kvf, &kv->file_list, node) {
		if (kvf->file != fd_file(f))
			continue;

		if (!kvf->iommu_group) {
			kvf->iommu_group = kvm_vfio_file_iommu_group(kvf->file);
			if (WARN_ON_ONCE(!kvf->iommu_group))
				return -EIO;
		}

		return kvm_spapr_tce_attach_iommu_group(dev->kvm, param.tablefd,
							kvf->iommu_group);
	}

	return -ENOENT;
}
#endif

static int kvm_vfio_set_file(struct kvm_device *dev, long attr,
			     void __user *arg)
{
	int32_t __user *argp = arg;
	int32_t fd;

	switch (attr) {
	case KVM_DEV_VFIO_FILE_ADD:
		if (get_user(fd, argp))
			return -EFAULT;
		return kvm_vfio_file_add(dev, fd);

	case KVM_DEV_VFIO_FILE_DEL:
		if (get_user(fd, argp))
			return -EFAULT;
		return kvm_vfio_file_del(dev, fd);

#ifdef CONFIG_SPAPR_TCE_IOMMU
	case KVM_DEV_VFIO_GROUP_SET_SPAPR_TCE:
		return kvm_vfio_file_set_spapr_tce(dev, arg);
#endif
	}

	return -ENXIO;
}

static int kvm_vfio_set_attr(struct kvm_device *dev,
			     struct kvm_device_attr *attr)
{
	switch (attr->group) {
	case KVM_DEV_VFIO_FILE:
		return kvm_vfio_set_file(dev, attr->attr,
					 u64_to_user_ptr(attr->addr));
	}

	return -ENXIO;
}

static int kvm_vfio_has_attr(struct kvm_device *dev,
			     struct kvm_device_attr *attr)
{
	switch (attr->group) {
	case KVM_DEV_VFIO_FILE:
		switch (attr->attr) {
		case KVM_DEV_VFIO_FILE_ADD:
		case KVM_DEV_VFIO_FILE_DEL:
#ifdef CONFIG_SPAPR_TCE_IOMMU
		case KVM_DEV_VFIO_GROUP_SET_SPAPR_TCE:
#endif
			return 0;
		}

		break;
	}

	return -ENXIO;
}

static void kvm_vfio_release(struct kvm_device *dev)
{
	struct kvm_vfio *kv = dev->private;
	struct kvm_vfio_file *kvf, *tmp;

	list_for_each_entry_safe(kvf, tmp, &kv->file_list, node)
		kvm_vfio_file_free(dev, kvf);

	kvm_vfio_update_coherency(dev);

	dev->kvm->pci_msi_alloc = NULL;

	kfree(kv);
	kfree(dev); /* alloc by kvm_ioctl_create_device, free by .release */
}

static int kvm_vfio_create(struct kvm_device *dev, u32 type);

static const struct kvm_device_ops kvm_vfio_ops = {
	.name = "kvm-vfio",
	.create = kvm_vfio_create,
	.release = kvm_vfio_release,
	.set_attr = kvm_vfio_set_attr,
	.has_attr = kvm_vfio_has_attr,
};

static int kvm_vfio_create(struct kvm_device *dev, u32 type)
{
	struct kvm_device *tmp;
	struct kvm_vfio *kv;

	lockdep_assert_held(&dev->kvm->lock);

	/* Only one VFIO "device" per VM */
	list_for_each_entry(tmp, &dev->kvm->devices, vm_node)
		if (tmp->ops == &kvm_vfio_ops)
			return -EBUSY;

	kv = kzalloc_obj(*kv, GFP_KERNEL_ACCOUNT);
	if (!kv)
		return -ENOMEM;

	INIT_LIST_HEAD(&kv->file_list);
	mutex_init(&kv->lock);

	dev->private = kv;
	dev->kvm->pci_msi_alloc = kvm_vfio_pci_msi_alloc;

	return 0;
}

/**
 * kvm_vfio_pci_msi_alloc - Get physical MSI address/data for a VFIO device
 * @kvm: the VM instance
 * @devid: PCI vendor:device packed as (vendor << 16 | device)
 * @vector: MSI vector index
 * @msg: output MSI message (address + data)
 *
 * Walks VFIO files attached to this VM, uses vfio_file_find_pci_device()
 * to find the PCI device matching the given vendor:device ID, and returns
 * the host's physical MSI address/data for the requested vector.
 *
 * Returns 0 on success, negative errno on failure.
 */
int kvm_vfio_pci_msi_alloc(struct kvm *kvm, u32 devid,
			     unsigned int vector, struct msi_msg *msg)
{
	struct kvm_vfio_file *kvf;
	struct kvm_vfio *kv = NULL;
	struct vfio_device *vdev;
	struct kvm_device *dev;
	struct msi_desc *desc;
	struct irq_data *irqd;
	struct pci_dev *pdev;
	u16 vendor = devid >> 16;
	u16 device = devid & 0xffff;
	int irq;

	scoped_guard(mutex, &kvm->lock) {
		list_for_each_entry(dev, &kvm->devices, vm_node) {
			if (dev->ops == &kvm_vfio_ops) {
				kv = dev->private;
				break;
			}
		}
	}

	if (!kv)
		return -ENODEV;

	guard(mutex)(&kv->lock);

	vdev = NULL;
	list_for_each_entry(kvf, &kv->file_list, node) {
		vdev = vfio_file_find_pci_device(kvf->file, vendor, device);
		if (vdev)
			break;
	}

	if (!vdev)
		return -ENODEV;

	pdev = to_pci_dev(vdev->dev);

	if (!pdev->msi_enabled && !pdev->msix_enabled) {
		memset(msg, 0, sizeof(*msg));
		return 0;
	}

	irq = pci_irq_vector(pdev, vector);
	if (irq <= 0) {
		memset(msg, 0, sizeof(*msg));
		return 0;
	}

	irqd = irq_get_irq_data(irq);
	if (!irqd) {
		memset(msg, 0, sizeof(*msg));
		return 0;
	}

	desc = irq_get_msi_desc(irq);
	if (desc) {
		*msg = desc->msg;
	} else {
		struct irq_data *pos;

		for (pos = irqd; pos; pos = pos->parent_data) {
			if (pos->chip && pos->chip->irq_compose_msi_msg) {
				pos->chip->irq_compose_msi_msg(pos, msg);
				break;
			}
		}
		if (!pos) {
			memset(msg, 0, sizeof(*msg));
			return 0;
		}
	}

	return 0;
}

int kvm_vfio_ops_init(void)
{
	return kvm_register_device_ops(&kvm_vfio_ops, KVM_DEV_TYPE_VFIO);
}

void kvm_vfio_ops_exit(void)
{
	kvm_unregister_device_ops(KVM_DEV_TYPE_VFIO);
}
