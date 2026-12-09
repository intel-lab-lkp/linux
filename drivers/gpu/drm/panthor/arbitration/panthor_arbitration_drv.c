// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2026 ARM Limited. All rights reserved. */

#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/types.h>
#include <linux/of_address.h>
#include <linux/of.h>

#include "panthor_arbitration.h"
#include "panthor_arbitration_sched.h"
#include "panthor_partition_control.h"
#include "panthor_resource_group.h"

#define PANTHOR_PM_AUTOSUSPEND_DELAY_MS 100

static int panthor_arbitration_runtime_suspend(struct device *dev)
{
	struct panthor_arbitration *adev = dev_get_drvdata(dev);
	int ret = 0;

	ret = panthor_arbitration_sched_suspend(adev);
	if (ret)
		return ret;

	ret = panthor_resource_group_suspend(adev);
	if (ret)
		return ret;

	ret = panthor_partition_control_suspend(adev);
	if (ret)
		return ret;

	return 0;
}

static int panthor_arbitration_runtime_resume(struct device *dev)
{
	struct panthor_arbitration *adev = dev_get_drvdata(dev);
	int ret = 0;

	ret = panthor_partition_control_resume(adev);
	if (ret)
		return ret;

	ret = panthor_resource_group_resume(adev);
	if (ret)
		return ret;

	ret = panthor_arbitration_sched_resume(adev);
	if (ret)
		return ret;

	return 0;
}

/* AW to Arbiter events */
int panthor_arbitration_on_request(struct panthor_arbitration *adev, u8 aw_id)
{
	/* TODO: AW to PC assignment */
	return panthor_arbitration_sched_on_request(adev->sched[0], aw_id);
}

int panthor_arbitration_on_idle(struct panthor_arbitration *adev, u8 aw_id)
{
	/* TODO: AW to PC assignment */
	return panthor_arbitration_sched_on_idle(adev->sched[0], aw_id);
}

int panthor_arbitration_on_stopped(struct panthor_arbitration *adev, u8 aw_id)
{
	/* TODO: AW to PC assignment */
	return panthor_arbitration_sched_on_stopped(adev->sched[0], aw_id);
}

/* Arbiter to AW events */
int panthor_arbitration_on_grant(struct panthor_arbitration *adev, u8 sched_id, u8 aw_id)
{
	/* TODO: AW to PC assignment */
	return panthor_partition_control_open_window(adev->pc[0], aw_id);
}

int panthor_arbitration_on_stop(struct panthor_arbitration *adev, u8 sched_id)
{
	/* TODO: AW to PC assignment */
	return panthor_partition_control_yield_now(adev->pc[0]);
}

int panthor_arbitration_on_close(struct panthor_arbitration *adev, u8 sched_id)
{
	/* TODO: AW to PC assignment */
	return panthor_partition_control_close_window(adev->pc[0]);
}

static int panthor_arbitration_probe(struct platform_device *pdev)
{
	struct panthor_arbitration *adev;
	struct device *dev = &pdev->dev;
	int ret;

	if (!pdev)
		return -EINVAL;

	adev = devm_kzalloc(dev, sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	adev->dev = dev;

	dev_set_drvdata(dev, adev);

	pm_runtime_enable(dev);

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		goto err_disable_pm;

	ret = panthor_arbitration_sched_init(adev);
	if (ret)
		goto err_term;

	ret = panthor_partition_control_init(adev);
	if (ret)
		goto err_term;

	ret = panthor_resource_group_init(adev);
	if (ret)
		goto err_term;

	ret = of_platform_populate(dev->of_node, NULL, NULL, dev);
	if (ret)
		goto err_depopulate;

	pm_runtime_set_autosuspend_delay(dev, PANTHOR_PM_AUTOSUSPEND_DELAY_MS);
	pm_runtime_use_autosuspend(dev);

	pm_runtime_put_autosuspend(dev);

	return 0;

err_depopulate:
	of_platform_depopulate(dev);

err_term:
	panthor_arbitration_sched_term(adev);
	panthor_resource_group_term(adev);
	panthor_partition_control_term(adev);
	pm_runtime_put_sync_suspend(dev);

err_disable_pm:
	pm_runtime_disable(dev);
	return ret;
}

static void panthor_arbitration_remove(struct platform_device *pdev)
{
	struct panthor_arbitration *adev = platform_get_drvdata(pdev);
	int ret;

	if (!adev)
		return;

	ret = pm_runtime_resume_and_get(adev->dev);
	if (ret < 0)
		dev_warn(adev->dev, "failed to resume during remove: %d", ret);

	of_platform_depopulate(adev->dev);

	pm_runtime_disable(adev->dev);

	panthor_arbitration_sched_term(adev);
	panthor_partition_control_term(adev);
	panthor_resource_group_term(adev);

	if (ret >= 0)
		pm_runtime_put_noidle(adev->dev);

	pm_runtime_dont_use_autosuspend(adev->dev);
	pm_runtime_set_suspended(adev->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(panthor_arbitration_pm_ops,
				 panthor_arbitration_runtime_suspend,
				 panthor_arbitration_runtime_resume,
				 NULL);

static const struct of_device_id panthor_arbitration_of_match[] = {
	{ .compatible = "arm,mali-gen5-am-arbitration" },
	{ /* Sentinel */ },
};
MODULE_DEVICE_TABLE(of, panthor_arbitration_of_match);

static struct platform_driver panthor_arbitration_driver = {
	.probe = panthor_arbitration_probe,
	.remove = panthor_arbitration_remove,
	.driver = {
		.name = "panthor-arbitration",
		.of_match_table = panthor_arbitration_of_match,
		.pm = pm_ptr(&panthor_arbitration_pm_ops),
	},
};

module_platform_driver(panthor_arbitration_driver);

MODULE_AUTHOR("ARM Ltd.");
MODULE_DESCRIPTION("Panthor HW-assisted virtualization Driver");
MODULE_LICENSE("Dual MIT/GPL");
