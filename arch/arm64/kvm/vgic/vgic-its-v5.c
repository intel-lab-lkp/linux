// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 ARM Limited, All Rights Reserved.
 */

#include <linux/kvm_host.h>
#include <linux/slab.h>

#include <asm/kvm_mmu.h>

#include <kvm/arm_vgic.h>

#include "vgic.h"
#include "vgic-mmio.h"

static unsigned long vgic_v5_mmio_read_its_raz(struct kvm *kvm, void *dev,
					       gpa_t addr, unsigned int len)
{
	return 0;
}

static void vgic_v5_mmio_write_its_wi(struct kvm *kvm, void *dev, gpa_t addr,
				      unsigned int len, unsigned long val)
{
}

#define REGISTER_ITS_V5_DESC(off, rd, wr, length, acc)                 \
	{                                                              \
		.reg_offset = off, .len = length, .access_flags = acc, \
		.its_read = rd, .its_write = wr,                       \
	}

static const struct vgic_register_region vgic_v5_its_registers[] = {
	REGISTER_ITS_V5_DESC(0, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, KVM_VGIC_V5_ITS_SIZE,
			     VGIC_ACCESS_32bit),
};

static int vgic_v5_its_create(struct kvm_device *dev, u32 type)
{
	struct vgic_v5_its *its;

	if (type != KVM_DEV_TYPE_ARM_VGIC_V5_ITS)
		return -ENODEV;

	its = kzalloc_obj(*its, GFP_KERNEL_ACCOUNT);
	if (!its)
		return -ENOMEM;

	mutex_init(&its->its_lock);

	guard(mutex)(&dev->kvm->arch.config_lock);
	if ((irqchip_in_kernel(dev->kvm) && !vgic_is_v5(dev->kvm)) ||
	    (dev->kvm->arch.vgic.its_model &&
	     dev->kvm->arch.vgic.its_model != KVM_DEV_TYPE_ARM_VGIC_V5)) {
		kfree(its);
		return -ENODEV;
	}

	its->vgic_v5_its_base = VGIC_ADDR_UNDEF;
	its->dev = dev;

	dev->kvm->arch.vgic.msis_require_devid = true;
	dev->kvm->arch.vgic.has_its = true;
	dev->kvm->arch.vgic.its_model = KVM_DEV_TYPE_ARM_VGIC_V5;
	dev->private = its;

	return 0;
}

static void vgic_v5_its_destroy(struct kvm_device *kvm_dev)
{
	struct vgic_v5_its *its = kvm_dev->private;

	kfree(its);
	kfree(kvm_dev);
}

static int vgic_v5_register_its_iodev(struct kvm *kvm, struct vgic_v5_its *its,
				      u64 addr)
{
	struct vgic_io_device *iodev = &its->iodev;
	int ret;

	mutex_lock(&kvm->slots_lock);
	if (!IS_VGIC_ADDR_UNDEF(its->vgic_v5_its_base)) {
		ret = -EBUSY;
		goto out;
	}

	if (!IS_ALIGNED(addr, SZ_64K)) {
		kvm_err("ITS Base address is not aligned to 64k\n");
		ret = -EINVAL;
		goto out;
	}

	its->vgic_v5_its_base = addr;
	iodev->base_addr = addr;
	iodev->regions = vgic_v5_its_registers;
	iodev->nr_regions = ARRAY_SIZE(vgic_v5_its_registers);
	iodev->iodev_type = IODEV_GICV5_ITS;
	iodev->redist_vcpu = NULL;
	iodev->v5its = its;
	kvm_iodevice_init(&iodev->dev, &kvm_io_gic_ops);

	ret = kvm_io_bus_register_dev(kvm, KVM_MMIO_BUS, iodev->base_addr,
				      KVM_VGIC_V5_ITS_SIZE, &iodev->dev);
out:
	mutex_unlock(&kvm->slots_lock);

	return ret;
}

static int vgic_v5_its_set_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	struct vgic_v5_its *its = dev->private;
	u64 __user *uaddr = (u64 __user *)(long)attr->addr;
	unsigned long type = (unsigned long)attr->attr;
	u64 addr;
	int ret;

	if (attr->group != KVM_DEV_ARM_VGIC_GRP_ADDR)
		return -ENXIO;

	if (type != KVM_VGIC_V5_ADDR_TYPE_ITS)
		return -ENODEV;

	if (copy_from_user(&addr, uaddr, sizeof(addr)))
		return -EFAULT;

	ret = vgic_check_iorange(dev->kvm, its->vgic_v5_its_base, addr,
				 SZ_64K, KVM_VGIC_V5_ITS_SIZE);
	if (ret)
		return ret;

	return vgic_v5_register_its_iodev(dev->kvm, its, addr);
}

static int vgic_v5_its_get_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	struct vgic_v5_its *its = dev->private;
	u64 __user *uaddr = (u64 __user *)(long)attr->addr;
	unsigned long type = (unsigned long)attr->attr;
	u64 addr = its->vgic_v5_its_base;

	if (attr->group != KVM_DEV_ARM_VGIC_GRP_ADDR)
		return -ENXIO;

	if (type != KVM_VGIC_V5_ADDR_TYPE_ITS)
		return -ENODEV;

	if (copy_to_user(uaddr, &addr, sizeof(addr)))
		return -EFAULT;

	return 0;
}

static int vgic_v5_its_has_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	if (attr->group != KVM_DEV_ARM_VGIC_GRP_ADDR)
		return -ENXIO;

	switch (attr->attr) {
	case KVM_VGIC_V5_ADDR_TYPE_ITS:
		return 0;
	default:
		return -ENXIO;
	}
}

static struct kvm_device_ops kvm_arm_vgic_v5_its_ops = {
	.name = "kvm-arm-vgic-v5-its",
	.create = vgic_v5_its_create,
	.destroy = vgic_v5_its_destroy,
	.set_attr = vgic_v5_its_set_attr,
	.get_attr = vgic_v5_its_get_attr,
	.has_attr = vgic_v5_its_has_attr,
};

int kvm_vgic_v5_register_its_device(void)
{
	return kvm_register_device_ops(&kvm_arm_vgic_v5_its_ops,
				       KVM_DEV_TYPE_ARM_VGIC_V5_ITS);
}
