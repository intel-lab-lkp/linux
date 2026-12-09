// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2026 ARM Limited. All rights reserved. */

#include <linux/clk.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#include "panthor_device_io.h"

#define AM_SYS_IRQ_RAWSTAT			0x40
#define AM_SYS_IRQ_CLEAR			0x4C
#define AM_SYS_IRQ_MASK				0x58
#define AM_SYS_IRQ_STATUS			0x70
#define   AM_SYS_IRQ_RESET_COMPLETED		BIT(1)
#define   AM_SYS_IRQ_INVALID_COMMAND		BIT(2)
#define   AM_SYS_IRQ_INVALID_ACCESS_MASK	GENMASK(31, 16)
#define   AM_SYS_IRQ_INVALID_ACCESS(x)		FIELD_GET(AM_SYS_IRQ_INVALID_ACCESS_MASK, x)

#define AM_SYS_STATUS				0xC0
#define AM_SYS_COMMAND				0xC4
#define   AM_SYS_CMD_INDEX(x)			FIELD_PREP(GENMASK(11, 8), x)
#define   AM_SYS_CMD_SOFT_RESET			0x10
#define   AM_SYS_CMD_HARD_RESET			0x11
#define   AM_SYS_CMD_AW_RESET			0x12

#define AM_SYS_AMBA_ENABLE			0x300
#define   AMBA_COHERENCY_PROTOCOL_MASK		GENMASK(4, 0)
#define   AMBA_COHERENCY_PROTOCOL_SET(regp, x)	FIELD_MODIFY(AMBA_COHERENCY_PROTOCOL_MASK, regp, x)
#define   AMBA_COHERENCY_PROTOCOL_GET(x)	FIELD_GET(AMBA_COHERENCY_PROTOCOL_MASK, x)
#define     AMBA_COHERENCY_ACE_LITE		0
#define     AMBA_COHERENCY_NONE			31

#define AM_SYS_RESET_SLEEP_US			10
#define AM_RESET_TIMEOUT_US			(20 * USEC_PER_MSEC)

/**
 * struct panthor_system - System device
 */
struct panthor_system {
	/** @dev: Device pointer */
	struct device *dev;

	/** @iomem: CPU mapping of the AM_SYSTEM IOMEM region */
	void __iomem *iomem;

	/** @regulator: Pointer to device regulator */
	struct regulator *regulator;

	/** @clk: Pointer to device clk */
	struct clk *clk;

	/** @coherency_protocol: Coherency protocol. Default is AMBA_COHERENCY_NONE */
	u8 coherency_protocol;

	/** @probed: flag to indicate probe is completed */
	atomic_t probed;
};

static int panthor_system_regulator_init(struct panthor_system *sdev)
{
	struct regulator *regulator = NULL;
	int ret;

	regulator = devm_regulator_get_optional(sdev->dev, "gpu");
	if (IS_ERR(regulator)) {
		ret = PTR_ERR(regulator);

		/* Regulator not found. Exit */
		if (ret == -ENODEV)
			return 0;

		return dev_err_probe(sdev->dev, ret, "Failed to get gpu-supply");
	}

	sdev->regulator = regulator;

	return 0;
}

static int panthor_system_regulator_resume(struct panthor_system *sdev)
{
	int ret;

	if (!sdev->regulator)
		return 0;

	ret = regulator_enable(sdev->regulator);
	if (ret) {
		dev_err(sdev->dev, "Failed to enable regulator");
		return ret;
	}

	return 0;
}

static int panthor_system_regulator_suspend(struct panthor_system *sdev)
{
	int ret;

	if (!sdev->regulator)
		return 0;

	ret = regulator_disable(sdev->regulator);
	if (ret) {
		dev_err(sdev->dev, "Failed to disable regulator");
		return ret;
	}

	return 0;
}

static int panthor_system_clk_init(struct panthor_system *sdev)
{
	struct clk *clk = NULL;

	clk = devm_clk_get(sdev->dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(sdev->dev, PTR_ERR(clk),
				     "Failed to get clk");

	sdev->clk = clk;

	return 0;
}

static int panthor_system_clk_resume(struct panthor_system *sdev)
{
	int ret;

	ret = clk_prepare_enable(sdev->clk);
	if (ret) {
		dev_err(sdev->dev, "Failed to enable clk: %d", ret);
		return ret;
	}

	return 0;
}

static void panthor_system_clk_suspend(struct panthor_system *sdev)
{
	clk_disable_unprepare(sdev->clk);
}

static int __panthor_system_reset(struct panthor_system *sdev, u32 cmd)
{
	u64 val;

	/* Clear stale RESET_COMPLETED IRQs before issuing reset */
	gpu_write64(sdev->iomem, AM_SYS_IRQ_CLEAR, AM_SYS_IRQ_RESET_COMPLETED);

	gpu_write(sdev->iomem, AM_SYS_COMMAND, cmd);

	return read_poll_timeout(gpu_read64, val,
				 (val & AM_SYS_IRQ_RESET_COMPLETED),
				 AM_SYS_RESET_SLEEP_US, AM_RESET_TIMEOUT_US, false,
				 sdev->iomem, AM_SYS_IRQ_RAWSTAT);
}

static int panthor_system_reset(struct panthor_system *sdev)
{
	int ret;

	ret = __panthor_system_reset(sdev, AM_SYS_CMD_SOFT_RESET);
	if (ret) {
		dev_err(sdev->dev, "SOFT_RESET failed, attempting HARD_RESET");

		ret = __panthor_system_reset(sdev, AM_SYS_CMD_HARD_RESET);
		if (ret) {
			dev_err(sdev->dev, "HARD_RESET failed");
			return -EIO;
		}
	}

	gpu_write64(sdev->iomem, AM_SYS_IRQ_CLEAR, AM_SYS_IRQ_RESET_COMPLETED);

	return 0;
}

static void panthor_system_coherency_init(struct panthor_system *sdev)
{
	sdev->coherency_protocol = AMBA_COHERENCY_NONE;

	if (of_dma_is_coherent(sdev->dev->of_node))
		sdev->coherency_protocol = AMBA_COHERENCY_ACE_LITE;
}

static int panthor_system_coherency_set(struct panthor_system *sdev)
{
	u32 reg_val = gpu_read(sdev->iomem, AM_SYS_AMBA_ENABLE);
	u32 new_val;

	AMBA_COHERENCY_PROTOCOL_SET(&reg_val, sdev->coherency_protocol);

	gpu_write(sdev->iomem, AM_SYS_AMBA_ENABLE, reg_val);

	/* read-back to check if value is accepted */
	new_val = gpu_read(sdev->iomem, AM_SYS_AMBA_ENABLE);
	if (AMBA_COHERENCY_PROTOCOL_GET(new_val) != sdev->coherency_protocol) {
		dev_err(sdev->dev,
			"Coherency protocol (%u) not supported by device (%u)",
			sdev->coherency_protocol,
			(u8)AMBA_COHERENCY_PROTOCOL_GET(new_val));
		return -EINVAL;
	}

	return 0;
}

static int panthor_system_suspend(struct device *dev)
{
	struct panthor_system *sdev = dev_get_drvdata(dev);
	int ret, clk_ret;

	panthor_system_clk_suspend(sdev);

	ret = panthor_system_regulator_suspend(sdev);
	if (ret)
		goto err;

	return 0;

err:
	clk_ret = panthor_system_clk_resume(sdev);
	if (clk_ret)
		return clk_ret;

	return ret;
}

static int panthor_system_resume(struct device *dev)
{
	struct panthor_system *sdev = dev_get_drvdata(dev);
	int ret;

	ret = panthor_system_regulator_resume(sdev);
	if (ret)
		return ret;

	ret = panthor_system_clk_resume(sdev);
	if (ret)
		goto err_regulator_suspend;

	if (atomic_read(&sdev->probed)) {
		ret = panthor_system_coherency_set(sdev);
		if (ret)
			goto err_clk_suspend;
	}

	return 0;

err_clk_suspend:
	panthor_system_clk_suspend(sdev);

err_regulator_suspend:
	panthor_system_regulator_suspend(sdev);

	return ret;
}

static void panthor_system_fini(struct device *dev)
{
	int ret;

	pm_runtime_disable(dev);

	if (!pm_runtime_status_suspended(dev)) {
		ret = panthor_system_suspend(dev);
		if (ret) {
			dev_warn(dev, "Failed to power off during teardown: %d\n", ret);
			return;
		}
	}

	pm_runtime_set_suspended(dev);
}

static int panthor_system_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct panthor_system *sdev;
	void __iomem *iomem;
	int ret;

	sdev = devm_kzalloc(dev, sizeof(*sdev), GFP_KERNEL);
	if (!sdev)
		return -ENOMEM;

	iomem = devm_platform_ioremap_resource_byname(pdev, "system");
	if (IS_ERR(iomem)) {
		return dev_err_probe(dev, PTR_ERR(iomem), "Failed to ioremap \"system\"");
	}

	sdev->dev = dev;
	sdev->iomem = iomem;
	atomic_set(&sdev->probed, 0);

	ret = panthor_system_regulator_init(sdev);
	if (ret)
		return ret;

	ret = panthor_system_clk_init(sdev);
	if (ret)
		return ret;

	dev_set_drvdata(dev, sdev);

	panthor_system_coherency_init(sdev);

	pm_runtime_enable(dev);

	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to resume device");
		goto err_rpm_disable;
	}

	if (!IS_ENABLED(CONFIG_PM)) {
		ret = panthor_system_resume(dev);
		if (ret) {
			dev_err_probe(dev, ret, "Failed to resume device");
			goto err_rpm_disable;
		}
	}

	ret = panthor_system_reset(sdev);
	if (ret) {
		dev_err(dev, "Failed to reset GPU");
		goto err_rpm_put;
	}

	ret = panthor_system_coherency_set(sdev);
	if (ret)
		goto err_rpm_put;

	/* Probe any child devices */
	ret = of_platform_populate(dev->of_node, NULL, NULL, dev);
	if (ret)
		goto err_depopulate;

	atomic_set(&sdev->probed, 1);

	pm_runtime_put_sync_suspend(dev);

	return 0;

err_depopulate:
	of_platform_depopulate(dev);
err_rpm_put:
	panthor_system_fini(dev);
	pm_runtime_put_noidle(dev);
	return ret;

err_rpm_disable:
	pm_runtime_disable(dev);
	return ret;
}

static void panthor_system_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		dev_warn(dev, "failed to resume during remove: %d", ret);

	of_platform_depopulate(dev);
	panthor_system_fini(dev);

	if (ret >= 0)
		pm_runtime_put_noidle(dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(panthor_system_pm_ops,
				 panthor_system_suspend,
				 panthor_system_resume,
				 NULL);

static const struct of_device_id panthor_system_dt_match[] = {
	{ .compatible = "arm,mali-gen5-am-system" },
	{}
};
MODULE_DEVICE_TABLE(of, panthor_system_dt_match);

static struct platform_driver panthor_system_driver = {
	.probe = panthor_system_probe,
	.remove = panthor_system_remove,
	.driver = {
		.name = "panthor_system",
		.pm = pm_ptr(&panthor_system_pm_ops),
		.of_match_table = panthor_system_dt_match,
	},
};

module_platform_driver(panthor_system_driver);

MODULE_AUTHOR("ARM Ltd.");
MODULE_DESCRIPTION("GPU system driver for AM GPUs");
MODULE_LICENSE("Dual MIT/GPL");
