// SPDX-License-Identifier: GPL-2.0
/*
 * Arm CLA driver - userspace interface
 *
 * Copyright 2026 Arm Limited.
 */

#include <linux/cdev.h>
#include <linux/cpu.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "arm-cla.h"
#include <uapi/linux/arm-cla.h>

static struct class *cla_class;
static dev_t cla_devt;
static struct cdev cla_cdev;
static bool cla_cdev_added;
static unsigned int cla_nr_minors;
static unsigned int cla_nr_classes;
static struct cla_accel_class **cla_accel_classes;

struct cla_accel_class {
	struct cla_accel_desc desc;
	struct device dev;
};

static bool cla_accel_class_same(const struct cla_accel_desc *a,
				 const struct cla_accel_desc *b)
{
	u64 mask = CLA_IIDR_IMPLEMENTER | CLA_IIDR_PRODUCTID;

	return (a->iidr & mask) == (b->iidr & mask);
}

u8 cla_user_accels(struct cla_dev *dev, struct file *file)
{
	struct cla_accel_class *aclass = file->private_data;
	struct cla_accel_desc *desc = &aclass->desc;
	unsigned int accid;
	u8 mask = 0;

	cla_for_each_accid(dev, accid) {
		if (cla_accel_class_same(&dev->accel_descs[accid], desc))
			mask |= BIT(accid);
	}

	return mask;
}

#define dev_nospec(idx) array_index_nospec(idx, cla_nr_devs)
#define accel_nospec(idx) array_index_nospec(idx, CLA_NUM_ACC)

#define cla_for_each_mapped_domain(_vma, _domain)			\
	for (unsigned long __pg = (_vma)->vm_pgoff;			\
	     __pg < (_vma)->vm_pgoff + vma_pages(_vma) &&		\
	     ((_domain) = cla_lut_pg[dev_nospec(__pg)]->domain);	\
	     __pg = (_domain)->pg_offset + (_domain)->nr_devs)

static long cla_ioctl_validate_param(struct file *file,
				     struct arm_cla_param *param)
{
	u8 accelerators;
	int accel_id;
	int dev_id;

	switch (param->param) {
	case ARM_CLA_PARAM_DEV_NR:
		if (param->index != 0)
			return -EINVAL;
		break;
	case ARM_CLA_PARAM_DEV_CPU_ID:
	case ARM_CLA_PARAM_DEV_DOMAIN_ID:
	case ARM_CLA_PARAM_DEV_PGOFF:
	case ARM_CLA_PARAM_DEV_AIDR:
	case ARM_CLA_PARAM_DEV_ACCELS:
		if (param->index >= cla_nr_devs)
			return -EINVAL;
		break;
	case ARM_CLA_PARAM_ACCEL_IIDR:
	case ARM_CLA_PARAM_ACCEL_DEVARCH:
	case ARM_CLA_PARAM_ACCEL_REVIDR:
		dev_id = ARM_CLA_PARAM_INDEX_DEV(param->index);
		accel_id = ARM_CLA_PARAM_INDEX_ACCEL(param->index);
		if (dev_id >= cla_nr_devs || accel_id >= CLA_NUM_ACC)
			return -EINVAL;
		dev_id = dev_nospec(dev_id);
		accelerators = cla_user_accels(cla_lut_pg[dev_id], file);
		if ((accelerators & BIT(accel_id)) == 0)
			return -ENODEV;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static long cla_ioctl_get_param(struct file *file, unsigned long arg)
{
	struct arm_cla_param __user *uparam = (void __user *)arg;
	struct arm_cla_param param;
	int accel_id;
	int dev_id;
	int ret;

	if (copy_from_user(&param, uparam, sizeof(param)))
		return -EFAULT;

	ret = cla_ioctl_validate_param(file, &param);
	if (ret)
		return ret;

	dev_id = dev_nospec(ARM_CLA_PARAM_INDEX_DEV(param.index));
	accel_id = accel_nospec(ARM_CLA_PARAM_INDEX_ACCEL(param.index));

	switch (param.param) {
	case ARM_CLA_PARAM_DEV_NR:
		param.value = cla_nr_devs;
		break;
	case ARM_CLA_PARAM_DEV_CPU_ID:
		param.value = cla_lut_pg[dev_id]->cpu;
		break;
	case ARM_CLA_PARAM_DEV_DOMAIN_ID:
		param.value = cla_lut_pg[dev_id]->domain->id;
		break;
	case ARM_CLA_PARAM_DEV_PGOFF:
		param.value = cla_lut_pg[dev_id]->pg_offset;
		break;
	case ARM_CLA_PARAM_DEV_AIDR:
		param.value = cla_lut_pg[dev_id]->aidr;
		break;
	case ARM_CLA_PARAM_DEV_ACCELS:
		param.value = cla_user_accels(cla_lut_pg[dev_id], file);
		break;
	case ARM_CLA_PARAM_ACCEL_IIDR:
		param.value = cla_lut_pg[dev_id]->accel_descs[accel_id].iidr;
		break;
	case ARM_CLA_PARAM_ACCEL_DEVARCH:
		param.value = cla_lut_pg[dev_id]->accel_descs[accel_id].devarch;
		break;
	case ARM_CLA_PARAM_ACCEL_REVIDR:
		param.value = cla_lut_pg[dev_id]->accel_descs[accel_id].revidr;
		break;
	}

	if (copy_to_user(uparam, &param, sizeof(param)))
		return -EFAULT;

	return 0;
}

static void cla_vma_open(struct vm_area_struct *vma)
{
	/*
	 * A vma previously created with cla_file_mmap() has been duplicated
	 * within the same mm (most likely due to mremap). While this could also
	 * be called for duplication into a new mm (via fork), we set
	 * VM_DONTCOPY on the original mmap, so this will never happen. So the
	 * contexts covered by this new vma already exist.
	 */
	struct cla_ctx_key key = CLA_CTX_KEY_PL0(vma->vm_mm, vma->vm_file);
	struct cla_domain *domain;

	cla_for_each_mapped_domain(vma, domain)
		cla_ctx_create(domain, &key);
}

static void cla_vma_close(struct vm_area_struct *vma)
{
	struct cla_ctx_key key = CLA_CTX_KEY_PL0(vma->vm_mm, vma->vm_file);
	struct cla_domain *domain;

	/* On munmap() or exit_mmap(), kill the context. */
	cla_for_each_mapped_domain(vma, domain)
		cla_ctx_destroy(domain, &key);
}

static vm_fault_t cla_vma_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct cla_ctx_key key = CLA_CTX_KEY_PL0(vma->vm_mm, vma->vm_file);
	struct cla_domain *domain;
	struct cla_dev *dev;
	struct cla_ctx *ctx;
	unsigned long pg;

	/*
	 * Reassignment needs mmap_lock, so we cannot wait while holding it.
	 * The private futex fault-in path can reach here without allowing
	 * mmap_lock to be dropped. Reject faults that do not allow retry.
	 */
	if (!(vmf->flags & FAULT_FLAG_ALLOW_RETRY))
		return VM_FAULT_SIGBUS;

	pg = vma->vm_pgoff + ((vmf->address - vma->vm_start) >> PAGE_SHIFT);
	dev = cla_lut_pg[pg];
	domain = dev->domain;

	mutex_lock(&domain->lock);
	ctx = cla_domain_lookup_ctx(domain, &key);
	if (WARN_ON(!ctx) || cla_ctx_is_dying(ctx) || domain->broken) {
		mutex_unlock(&domain->lock);
		return domain->broken ? VM_FAULT_SIGBUS : VM_FAULT_SIGSEGV;
	}

	/* If our ctx is the assigned one, map the device into memory. */
	if (domain->assigned_ctx == ctx) {
		vm_fault_t ret;

		ret = vmf_insert_pfn(vma, vmf->address, dev->pfn);
		mutex_unlock(&domain->lock);
		return ret;
	}

	/* Enqueue if not already, starting current assignee's time slice. */
	if (list_empty(&ctx->queue_node)) {
		bool was_empty = list_empty(&domain->queued_ctxs);

		list_add_tail(&ctx->queue_node, &domain->queued_ctxs);
		if (was_empty)
			cla_domain_schedule_reassignment(domain);
	}

	mutex_unlock(&domain->lock);

	/* If waiting is not permitted, return indicating we need to retry. */
	if (vmf->flags & FAULT_FLAG_RETRY_NOWAIT)
		return VM_FAULT_RETRY;

	/*
	 * Drop the fault lock prior to sleeping and return VM_FAULT_RETRY when
	 * we wake up to rerun the fault. We must get the ctx while sleeping to
	 * prevent it from being freed while we are asleep on the contained wait
	 * queue.
	 */
	cla_ctx_get(ctx);
	release_fault_lock(vmf);
	wait_event_interruptible(ctx->waitq,
				 READ_ONCE(domain->assigned_ctx) == ctx ||
				 cla_ctx_is_dying(ctx) ||
				 READ_ONCE(domain->broken));
	cla_ctx_put(ctx);
	return VM_FAULT_RETRY;
}

static int cla_vma_may_split(struct vm_area_struct *vma, unsigned long addr)
{
	/*
	 * Forbid splitting cla mappings to prevent refcount leaks.
	 * cla_file_mmap()/cla_vma_open() track a context per domain mapped by
	 * the vma. If there were fewer domains mapped by the vma at
	 * cla_vma_close() then contexts would get leaked.
	 */
	return -EINVAL;
}

static const struct vm_operations_struct cla_vma_ops = {
	.open = cla_vma_open,
	.close = cla_vma_close,
	.fault = cla_vma_fault,
	.may_split = cla_vma_may_split,
};

static int cla_file_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long nr_pages = vma_pages(vma);
	struct cla_ctx_key key = CLA_CTX_KEY_PL0(vma->vm_mm, vma->vm_file);
	struct cla_domain *rollback;
	struct cla_domain *domain;
	struct cla_ctx *ctx;

	/* Ensure the requested mapping is within range. */
	if (!nr_pages)
		return -EINVAL;
	if (vma->vm_pgoff >= cla_nr_devs)
		return -EINVAL;
	if (nr_pages > cla_nr_devs - vma->vm_pgoff)
		return -EINVAL;

	/* Only allow shared RW mappings. Nothing else makes sense for CLA. */
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (!(vma->vm_flags & VM_READ))
		return -EINVAL;
	if (!(vma->vm_flags & VM_WRITE))
		return -EINVAL;
	if (vma->vm_flags & VM_EXEC)
		return -EINVAL;

	/*
	 * Iterate over each domain covered by the vma and get-or-alloc its
	 * context. If any fails, we need to rollback with a put.
	 */
	cla_for_each_mapped_domain(vma, domain) {
		ctx = cla_ctx_create(domain, &key);
		if (IS_ERR(ctx)) {
			cla_for_each_mapped_domain(vma, rollback) {
				if (rollback == domain)
					return PTR_ERR(ctx);
				cla_ctx_destroy(rollback, &key);
			}
		}
	}

	vm_flags_mod(vma, VM_DONTCOPY | VM_DONTDUMP | VM_DONTEXPAND |
			  VM_IO | VM_PFNMAP, VM_MAYEXEC);
	vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
	vma->vm_ops = &cla_vma_ops;

	return 0;
}

static long cla_file_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	switch (cmd) {
	case ARM_CLA_IOCTL_GET_PARAM:
		return cla_ioctl_get_param(file, arg);
	default:
		return -ENOTTY;
	}
}

static int cla_file_open(struct inode *inode, struct file *file)
{
	unsigned int index = iminor(inode) - MINOR(cla_devt);

	if (index >= cla_nr_classes)
		return -ENODEV;

	file->private_data = cla_accel_classes[index];

	return 0;
}

static const struct file_operations cla_fops = {
	.owner = THIS_MODULE,
	.open = cla_file_open,
	.mmap = cla_file_mmap,
	.unlocked_ioctl = cla_file_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static char *cla_devnode(const struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return kasprintf(GFP_KERNEL, "cla/%s", dev_name(dev));
}

static void cla_accel_class_release(struct device *dev)
{
	kfree(container_of(dev, struct cla_accel_class, dev));
}

static bool __init cla_accel_class_seen(unsigned int dev_id, unsigned int accid)
{
	const struct cla_accel_desc *desc = &cla_lut_pg[dev_id]->accel_descs[accid];
	unsigned int i, j;

	for (i = 0; i <= dev_id; i++) {
		struct cla_dev *dev = cla_lut_pg[i];

		cla_for_each_accid(dev, j) {
			/* Only compare accelerator slots preceding this one. */
			if (i == dev_id && j == accid)
				return false;
			if (cla_accel_class_same(desc, &dev->accel_descs[j]))
				return true;
		}
	}

	return false;
}

static int __init cla_accel_class_add(const struct cla_accel_desc *desc)
{
	struct cla_accel_class *aclass;
	unsigned int i;
	int ret;

	/* Check if an appropriate accel class was already created. */
	for (i = 0; i < cla_nr_classes; i++) {
		if (cla_accel_class_same(desc, &cla_accel_classes[i]->desc))
			return 0;
	}

	aclass = kzalloc_obj(*aclass);
	if (!aclass)
		return -ENOMEM;

	aclass->desc = *desc;
	device_initialize(&aclass->dev);
	aclass->dev.class = cla_class;
	aclass->dev.devt = cla_devt + cla_nr_classes;
	aclass->dev.release = cla_accel_class_release;

	ret = dev_set_name(&aclass->dev, "%03lx:%03lx",
			   FIELD_GET(CLA_IIDR_IMPLEMENTER, desc->iidr),
			   FIELD_GET(CLA_IIDR_PRODUCTID, desc->iidr));
	if (ret)
		goto err_put;

	/* The node cannot be opened until cla_user_init() adds the cdev. */
	ret = device_add(&aclass->dev);
	if (ret)
		goto err_put;

	cla_accel_classes[cla_nr_classes++] = aclass;
	return 0;

err_put:
	put_device(&aclass->dev);
	return ret;
}

/**
 * cla_user_init - Initialize and publish the CLA userspace interface
 *
 * Create a device for each unique accelerator class, then publish all class
 * minors through a single cdev. Device discovery must have completed before
 * calling this function.
 *
 * This must be the last fallible step of module initialization: cdev_add()
 * cannot fail after making the devices openable. On failure, all resources
 * allocated here are released without allowing any opens.
 *
 * Return: 0 on success, or a negative error code.
 */
int __init cla_user_init(void)
{
	unsigned int dev_id, accid;
	int ret;

	if (!cla_nr_devs)
		return -EINVAL;

	/* Count unique classes before allocating the minor range and lookup. */
	for (dev_id = 0; dev_id < cla_nr_devs; dev_id++) {
		struct cla_dev *dev = cla_lut_pg[dev_id];

		cla_for_each_accid(dev, accid) {
			if (cla_accel_class_seen(dev_id, accid))
				continue;
			if (++cla_nr_minors > MINORMASK + 1)
				return -EINVAL;
		}
	}

	if (!cla_nr_minors)
		return 0;

	cla_class = class_create("arm-cla");
	if (IS_ERR(cla_class))
		return PTR_ERR(cla_class);
	cla_class->devnode = cla_devnode;

	ret = alloc_chrdev_region(&cla_devt, 0, cla_nr_minors, KBUILD_MODNAME);
	if (ret)
		goto err_class_destroy;

	cla_accel_classes = kvzalloc_objs(*cla_accel_classes, cla_nr_minors);
	if (!cla_accel_classes) {
		ret = -ENOMEM;
		goto err_user_exit;
	}

	/* Prepare every unique accelerator class before publishing the cdev. */
	for (dev_id = 0; dev_id < cla_nr_devs; dev_id++) {
		struct cla_dev *dev = cla_lut_pg[dev_id];

		cla_for_each_accid(dev, accid) {
			ret = cla_accel_class_add(&dev->accel_descs[accid]);
			if (ret)
				goto err_user_exit;
		}
	}

	/*
	 * Once cdev_add() succeeds, user space can open the device file. Module
	 * initialization must not fail after this point because the cdev
	 * depends on the module.
	 */
	cdev_init(&cla_cdev, &cla_fops);
	cla_cdev.owner = THIS_MODULE;
	ret = cdev_add(&cla_cdev, cla_devt, cla_nr_classes);
	if (ret) {
		kobject_put(&cla_cdev.kobj);
		goto err_user_exit;
	}
	cla_cdev_added = true;

	return 0;

err_user_exit:
	cla_user_exit();
	return ret;
err_class_destroy:
	class_destroy(cla_class);
	return ret;
}

/**
 * cla_user_exit - Remove the CLA userspace interface
 *
 * Remove the cdev, unregister the accelerator class devices, and release the
 * minor lookup, device numbers and device class.
 *
 * Called during module exit or by cla_user_init() to unwind a failure before
 * cdev publication. No open files may remain: the module references held by
 * open files ensure this during normal module removal.
 */
void cla_user_exit(void)
{
	unsigned int i;

	if (!cla_nr_minors)
		return;

	if (cla_cdev_added) {
		cdev_del(&cla_cdev);
		cla_cdev_added = false;
	}

	for (i = 0; i < cla_nr_classes; i++)
		device_unregister(&cla_accel_classes[i]->dev);

	kvfree(cla_accel_classes);
	cla_accel_classes = NULL;
	cla_nr_classes = 0;
	unregister_chrdev_region(cla_devt, cla_nr_minors);
	cla_nr_minors = 0;
	class_destroy(cla_class);
}
