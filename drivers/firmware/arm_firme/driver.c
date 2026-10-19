// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Arm Ltd.
 */

#define DRIVER_NAME "ARM FIRME"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <asm/cpufeature.h>

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "firme.h"

static struct firme_ops firme_ops;

struct firme_service_info *firme_service_info;

static int firme_status_errno_map[] = {
	0,		/* FIRME_RET_SUCCESS */
	-EOPNOTSUPP,	/* FIRME_RET_NOT_SUPPORTED */
	-EINVAL,	/* FIRME_RET_INVALID_PARAMETER */
	-ECANCELED,	/* FIRME_RET_ABORTED */
	-EAGAIN,	/* FIRME_RET_INCOMPLETE */
	-EACCES,	/* FIRME_RET_DENIED */
	-EBUSY,		/* FIRME_RET_BUSY */
	-EALREADY,	/* FIRME_RET_OP_CONFLICT */
	-EEXIST,	/* FIRME_RET_ALREDAY_EXISTS */
	-ENOENT,	/* FIRME_RET_NOT_FOUND */
	-ENOMEM,	/* FIRME_RET_NO_MEMORY */
	-EBADMSG,	/* FIRME_RET_BAD_DATA */
};

int firme_status_to_errno(firme_status_t status)
{
	int err_idx = -status;

	if (err_idx >= 0 && err_idx < ARRAY_SIZE(firme_status_errno_map))
		return firme_status_errno_map[err_idx];

	return -EINVAL;
}

struct firme_instance *firme_get_instance(void)
{
	if (IS_ERR(firme_service_info))
		return ERR_PTR(-ENODEV);

	if (!firme_service_info)
		return NULL;

	return firme_service_info->instance;
}
EXPORT_SYMBOL_GPL(firme_get_instance);

static int firme_driver_probe(struct arm_smccc_device *sdev)
{
	int err;
	u32 smccc_version;

	smccc_version = arm_smccc_get_version();
	if ((smccc_version < ARM_SMCCC_VERSION_1_2) ||
	    (cpus_have_final_cap(ARM64_SVE) && (smccc_version < ARM_SMCCC_VERSION_1_3)) ||
	    (cpus_have_final_cap(ARM64_SME) && (smccc_version < ARM_SMCCC_VERSION_1_4))) {
		return -EOPNOTSUPP;
	}

	firme_service_info = kzalloc_obj(struct firme_service_info);
	if (!firme_service_info) {
		err = -ENOMEM;
		goto err_out;
	}

	err = firme_base_service_init(firme_service_info);
	if (err)
		goto err_out;

	err = firme_attest_service_init(firme_service_info);
	if (err)
		pr_info("Attestation service is disabled: %d\n", err);

	firme_service_info->instance = kzalloc_obj(struct firme_instance);
	if (!firme_service_info->instance) {
		err = -ENOMEM;
		goto err_out;
	}

	firme_service_info->instance->dev = &sdev->dev;
	firme_service_info->instance->ops = &firme_ops;

	err = firme_tsm_report_register();
	if (err)
		pr_info("Failed to register tsm_report. err: %d\n", err);

	return 0;

err_out:
	if (firme_service_info)
		kfree(firme_service_info);

	firme_service_info = ERR_PTR(-ENODEV);

	return err;
}

static void firme_driver_remove(struct arm_smccc_device *sdev)
{
	firme_tsm_report_unregister();
	kfree(firme_service_info->instance);
	kfree(firme_service_info);
	firme_service_info = NULL;
}

static const struct arm_smccc_device_id firme_id_table[] = {
	{ .func_id = FIRME_SERVICE_VERSION, },
	{ },
};
MODULE_DEVICE_TABLE(arm_smccc, firme_id_table);

static struct arm_smccc_driver firme_driver = {
	.name = KBUILD_MODNAME,
	.probe = firme_driver_probe,
	.remove = firme_driver_remove,
	.id_table = firme_id_table,
};
module_arm_smccc_driver(firme_driver);

static struct firme_ops firme_ops = {
	.base_ops = &base_ops,
	.attest_ops = &attest_ops,
};

MODULE_ALIAS("arm-firme");
MODULE_AUTHOR("Yeoreum Yun <yeoreum.yun@arm.com>");
MODULE_DESCRIPTION("Arm FIRME Driver");
MODULE_LICENSE("GPL v2");
