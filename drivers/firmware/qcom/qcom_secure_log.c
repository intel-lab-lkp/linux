// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm secure-world log userspace interface
 *
 * Copyright (c) 2026 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/fs.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include <linux/firmware/qcom/qcom_scm.h>

#define QCOM_SECURE_LOG_SIZE		0x3000
#define QCOM_QSEE_LOG_SIZE		SZ_128K

/**
 * struct qcom_secure_log_config - target-specific secure log configuration
 * @compatibles: NULL-terminated root machine compatible string list
 * @imem_phys: physical IMEM address that stores the TZ diagnostic buffer base
 * @size: TZ diagnostic buffer size
 */
struct qcom_secure_log_config {
	const char * const *compatibles;
	phys_addr_t imem_phys;
	size_t size;
};

/**
 * struct qcom_secure_log - secure-log device state
 * @miscdev: userspace miscdevice
 * @config: selected target-specific secure log configuration
 * @imem_base: mapping of the IMEM pointer area
 * @tz_diag_base: kernel mapping of the TZ diagnostic buffer
 * @tz_diag_phys: physical start of the TZ diagnostic buffer
 * @qsee_miscdev: userspace miscdevice for the legacy QSEE log buffer
 * @qsee_pdev: device owning the QSEE DMA allocation
 * @qsee_dev: device used for QSEE DMA allocation
 * @qsee_buf: CPU mapping of the coherent QSEE log buffer
 * @qsee_dma: DMA/physical address registered with secure firmware
 * @qsee_size: QSEE log buffer size
 * @tz_registered: true after the TZ diagnostic miscdevice is registered
 * @qsee_registered: true after the QSEE miscdevice is registered
 */
struct qcom_secure_log {
	struct miscdevice miscdev;
	const struct qcom_secure_log_config *config;
	void __iomem *imem_base;
	void __iomem *tz_diag_base;
	phys_addr_t tz_diag_phys;
	struct miscdevice qsee_miscdev;
	struct platform_device *qsee_pdev;
	struct device *qsee_dev;
	void *qsee_buf;
	dma_addr_t qsee_dma;
	size_t qsee_size;
	bool tz_registered;
	bool qsee_registered;
};

static const char * const qcom_secure_log_c125720[] = {
	"qcom,qcs8300",
	NULL,
};

static const char * const qcom_secure_log_146bf720[] = {
	"qcom,sm8150",
	NULL,
};

static const char * const qcom_secure_log_14680720[] = {
	"qcom,lanai",
	"qcom,sm8750",
	"qcom,kaanapali",
	"qcom,hawi",
	NULL,
};

static const char * const qcom_secure_log_146aa720[] = {
	"qcom,qcm6490",
	"qcom,hamoa",
	NULL,
};

static const char * const qcom_secure_log_c11e720[] = {
	"qcom,shikra",
	NULL,
};

static const struct qcom_secure_log_config qcom_secure_log_configs[] = {
	{
		.compatibles = qcom_secure_log_c125720,
		.imem_phys = 0x0c125720,
		.size = QCOM_SECURE_LOG_SIZE,
	},
	{
		.compatibles = qcom_secure_log_146bf720,
		.imem_phys = 0x146bf720,
		.size = QCOM_SECURE_LOG_SIZE,
	},
	{
		.compatibles = qcom_secure_log_14680720,
		.imem_phys = 0x14680720,
		.size = QCOM_SECURE_LOG_SIZE,
	},
	{
		.compatibles = qcom_secure_log_146aa720,
		.imem_phys = 0x146aa720,
		.size = QCOM_SECURE_LOG_SIZE,
	},
	{
		.compatibles = qcom_secure_log_c11e720,
		.imem_phys = 0x0c11e720,
		.size = QCOM_SECURE_LOG_SIZE,
	},
};

static struct qcom_secure_log qcom_secure_log;

static const struct qcom_secure_log_config *qcom_secure_log_find_config(void)
{
	const struct qcom_secure_log_config *config;
	const char * const *compatible;
	int i;

	for (i = 0; i < ARRAY_SIZE(qcom_secure_log_configs); i++) {
		config = &qcom_secure_log_configs[i];

		for (compatible = config->compatibles; *compatible; compatible++) {
			if (of_machine_is_compatible(*compatible))
				return config;
		}
	}

	return NULL;
}

static int qcom_secure_log_map_readonly(struct vm_area_struct *vma,
					size_t expected_size)
{
	unsigned long size = vma->vm_end - vma->vm_start;

	if (vma->vm_flags & VM_WRITE)
		return -EPERM;

	if (vma->vm_pgoff)
		return -EINVAL;

	if (size != expected_size)
		return -EINVAL;

	vm_flags_clear(vma, VM_MAYWRITE);
	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND);

	return 0;
}

static int qcom_secure_log_init_tz_diag(struct qcom_secure_log *log)
{
	phys_addr_t tz_diag_phys;

	log->config = qcom_secure_log_find_config();
	if (!log->config)
		return -ENODEV;

	log->imem_base = ioremap(log->config->imem_phys, log->config->size);
	if (!log->imem_base)
		return -ENOMEM;

	tz_diag_phys = readl_relaxed(log->imem_base);
	if (!tz_diag_phys || !PAGE_ALIGNED(tz_diag_phys))
		goto err_unmap_imem;

	log->tz_diag_base = ioremap(tz_diag_phys, log->config->size);
	if (!log->tz_diag_base)
		goto err_unmap_imem;

	log->tz_diag_phys = tz_diag_phys;

	return 0;

err_unmap_imem:
	iounmap(log->imem_base);
	log->imem_base = NULL;
	return -ENODEV;
}

static int qcom_secure_log_tz_mmap(struct file *file,
				   struct vm_area_struct *vma)
{
	struct qcom_secure_log *log = container_of(file->private_data,
						  struct qcom_secure_log,
						  miscdev);
	int ret;

	ret = qcom_secure_log_map_readonly(vma, log->config->size);
	if (ret)
		return ret;

	vm_flags_set(vma, VM_IO);
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);

	return remap_pfn_range(vma, vma->vm_start, PHYS_PFN(log->tz_diag_phys),
			       log->config->size, vma->vm_page_prot);
}

static int qcom_secure_log_qsee_mmap(struct file *file,
				     struct vm_area_struct *vma)
{
	struct qcom_secure_log *log = container_of(file->private_data,
						  struct qcom_secure_log,
						  qsee_miscdev);
	int ret;

	ret = qcom_secure_log_map_readonly(vma, log->qsee_size);
	if (ret)
		return ret;

	return dma_mmap_coherent(log->qsee_dev, vma, log->qsee_buf, log->qsee_dma,
				 log->qsee_size);
}

static const struct file_operations qcom_secure_log_tz_fops = {
	.owner = THIS_MODULE,
	.mmap = qcom_secure_log_tz_mmap,
	.llseek = noop_llseek,
};

static const struct file_operations qcom_secure_log_qsee_fops = {
	.owner = THIS_MODULE,
	.mmap = qcom_secure_log_qsee_mmap,
	.llseek = noop_llseek,
};

static void qcom_secure_log_release_tz_diag(struct qcom_secure_log *log)
{
	if (log->tz_diag_base)
		iounmap(log->tz_diag_base);

	if (log->imem_base)
		iounmap(log->imem_base);
}

static int qcom_secure_log_register_tz(struct qcom_secure_log *log)
{
	int ret;

	ret = qcom_secure_log_init_tz_diag(log);
	if (ret)
		return ret;

	log->miscdev.minor = MISC_DYNAMIC_MINOR;
	log->miscdev.name = "secure_log";
	log->miscdev.fops = &qcom_secure_log_tz_fops;

	ret = misc_register(&log->miscdev);
	if (ret)
		goto err_release_tz_diag;

	log->tz_registered = true;

	return 0;

err_release_tz_diag:
	qcom_secure_log_release_tz_diag(log);
	return ret;
}

static void qcom_secure_log_release_qsee(struct qcom_secure_log *log)
{
	if (log->qsee_registered) {
		misc_deregister(&log->qsee_miscdev);
		log->qsee_registered = false;
	}

	if (log->qsee_buf) {
		dma_free_coherent(log->qsee_dev, log->qsee_size, log->qsee_buf,
				  log->qsee_dma);
		log->qsee_buf = NULL;
		log->qsee_dma = 0;
		log->qsee_dev = NULL;
	}

	if (log->qsee_pdev) {
		platform_device_unregister(log->qsee_pdev);
		log->qsee_pdev = NULL;
	}
}

static int qcom_secure_log_register_qsee(struct qcom_secure_log *log)
{
	struct platform_device *pdev;
	int ret;

	if (!qcom_scm_is_available())
		return -ENODEV;

	pdev = platform_device_register_simple("qcom-secure-log-qsee", -1,
					       NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	log->qsee_pdev = pdev;
	log->qsee_dev = &pdev->dev;

	ret = dma_set_mask_and_coherent(log->qsee_dev, DMA_BIT_MASK(64));
	if (ret)
		ret = dma_set_mask_and_coherent(log->qsee_dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_release_qsee;

	log->qsee_size = QCOM_QSEE_LOG_SIZE;
	log->qsee_buf = dma_alloc_coherent(log->qsee_dev, log->qsee_size,
					   &log->qsee_dma, GFP_KERNEL);
	if (!log->qsee_buf) {
		ret = -ENOMEM;
		goto err_release_qsee;
	}

	memset(log->qsee_buf, 0, log->qsee_size);

	ret = qcom_scm_register_qsee_log_buf(log->qsee_dma, log->qsee_size);
	if (ret)
		goto err_release_qsee;

	log->qsee_miscdev.minor = MISC_DYNAMIC_MINOR;
	log->qsee_miscdev.name = "qsee_log";
	log->qsee_miscdev.fops = &qcom_secure_log_qsee_fops;

	ret = misc_register(&log->qsee_miscdev);
	if (ret)
		goto err_release_qsee;

	log->qsee_registered = true;

	return 0;

err_release_qsee:
	qcom_secure_log_release_qsee(log);
	return ret;
}

static int __init qcom_secure_log_init(void)
{
	struct qcom_secure_log *log = &qcom_secure_log;
	int ret;

	ret = qcom_secure_log_register_tz(log);
	if (ret && ret != -ENODEV)
		return ret;

	ret = qcom_secure_log_register_qsee(log);
	if (ret && ret != -ENODEV)
		goto err_release_tz;

	return 0;

err_release_tz:
	if (log->tz_registered) {
		misc_deregister(&log->miscdev);
		log->tz_registered = false;
	}
	qcom_secure_log_release_tz_diag(log);
	return ret;
}

static void __exit qcom_secure_log_exit(void)
{
	struct qcom_secure_log *log = &qcom_secure_log;

	qcom_secure_log_release_qsee(log);

	if (log->tz_registered) {
		misc_deregister(&log->miscdev);
		log->tz_registered = false;
	}

	qcom_secure_log_release_tz_diag(log);
}

module_init(qcom_secure_log_init);
module_exit(qcom_secure_log_exit);

MODULE_DESCRIPTION("Qualcomm secure-world log interface");
MODULE_LICENSE("GPL");
