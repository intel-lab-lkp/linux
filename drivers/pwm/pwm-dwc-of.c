// SPDX-License-Identifier: GPL-2.0
/*
 * DesignWare PWM Controller driver (OF part)
 *
 * Copyright (C) 2026 SiFive, Inc.
 *
 * Limitations:
 * - The timer clock rate must not exceed 1 GHz, as the nanosecond based
 *   waveform description cannot distinguish adjacent counter values then.
 */

#include <linux/clk.h>
#include <linux/err.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/pwm.h>
#include <linux/reset.h>
#include <linux/time.h>

#include "pwm-dwc.h"

static int dwc_pwm_plat_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int enabled = 0;
	struct pwm_chip *chip;
	struct dwc_pwm *dwc;
	unsigned int i;
	int ret;

	chip = dwc_pwm_alloc(dev);
	if (IS_ERR(chip))
		return PTR_ERR(chip);
	dwc = to_dwc_pwm(chip);

	dwc->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dwc->base))
		return PTR_ERR(dwc->base);

	dwc->bus_clk = devm_clk_get(dev, "bus");
	if (IS_ERR(dwc->bus_clk))
		return dev_err_probe(dev, PTR_ERR(dwc->bus_clk),
				     "Failed to get bus clock\n");

	dwc->clk = devm_clk_get(dev, "timer");
	if (IS_ERR(dwc->clk))
		return dev_err_probe(dev, PTR_ERR(dwc->clk),
				     "Failed to get timer clock\n");

	ret = clk_prepare_enable(dwc->bus_clk);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to enable bus clock\n");

	ret = clk_prepare_enable(dwc->clk);
	if (ret) {
		ret = dev_err_probe(dev, ret,
				    "Failed to enable timer clock\n");
		goto err_disable_bus_clk;
	}

	/* The register values depend on the timer clock rate, so lock it. */
	ret = devm_clk_rate_exclusive_get(dev, dwc->clk);
	if (ret) {
		ret = dev_err_probe(dev, ret,
				    "Failed to get exclusive clock rate\n");
		goto err_disable_clks;
	}

	dwc->clk_rate = clk_get_rate(dwc->clk);
	if (!dwc->clk_rate || dwc->clk_rate > NSEC_PER_SEC) {
		ret = dev_err_probe(dev, -EINVAL,
				    "Unsupported timer clock rate %lu\n",
				    dwc->clk_rate);
		goto err_disable_clks;
	}

	dwc->rst = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(dwc->rst)) {
		ret = dev_err_probe(dev, PTR_ERR(dwc->rst),
				    "Failed to get reset control\n");
		goto err_disable_clks;
	}

	/* Accessing the registers requires the device to be out of reset */
	ret = reset_control_deassert(dwc->rst);
	if (ret) {
		ret = dev_err_probe(dev, ret, "Failed to deassert reset\n");
		goto err_disable_clks;
	}

	/* Count the channels that are already running */
	for (i = 0; i < chip->npwm; i++) {
		if (dwc_pwm_readl(dwc, DWC_TIM_CTRL(i)) & DWC_TIM_CTRL_EN)
			enabled++;
	}

	/*
	 * Only reset the IP when no channel is running, so a PWM channel
	 * left enabled by the firmware isn't disturbed.
	 */
	if (!enabled) {
		ret = reset_control_reset(dwc->rst);
		if (ret) {
			ret = dev_err_probe(dev, ret,
					    "Failed to reset device\n");
			goto err_disable_clks;
		}
	}

	dwc_pwm_detect_features(dwc);

	platform_set_drvdata(pdev, chip);

	/*
	 * The device is operational now, so mark it active. Hold one runtime
	 * PM reference for probe() and one for each channel that is already
	 * running; the clocks are only gated by the runtime suspend callback.
	 */
	pm_runtime_get_noresume(dev);
	for (i = 0; i < enabled; i++)
		pm_runtime_get_noresume(dev);
	ret = pm_runtime_set_active(dev);
	if (ret) {
		ret = dev_err_probe(dev, ret,
				    "Failed to mark device as active\n");
		goto err_release_refs;
	}
	pm_runtime_enable(dev);

	ret = pwmchip_add(chip);
	if (ret) {
		ret = dev_err_probe(dev, ret, "Failed to add pwm chip\n");
		goto err_pm_disable;
	}

	pm_runtime_put(dev);

	return 0;

err_pm_disable:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
err_release_refs:
	pm_runtime_put_noidle(dev);
	for (i = 0; i < enabled; i++)
		pm_runtime_put_noidle(dev);
err_disable_clks:
	clk_disable_unprepare(dwc->clk);
err_disable_bus_clk:
	clk_disable_unprepare(dwc->bus_clk);

	return ret;
}

static void dwc_pwm_plat_remove(struct platform_device *pdev)
{
	struct pwm_chip *chip = platform_get_drvdata(pdev);
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	struct device *dev = &pdev->dev;
	unsigned int i;
	u32 ctrl;
	int ret;

	pwmchip_remove(chip);

	ret = pm_runtime_resume_and_get(dev);
	pm_runtime_disable(dev);
	if (ret < 0)
		/* The device is suspended and so its clocks are off already */
		return;

	/* Each enabled channel holds a runtime PM reference */
	for (i = 0; i < chip->npwm; i++) {
		ctrl = dwc_pwm_readl(dwc, DWC_TIM_CTRL(i));
		if (ctrl & DWC_TIM_CTRL_EN) {
			dwc_pwm_writel(dwc, ctrl & ~DWC_TIM_CTRL_EN,
				       DWC_TIM_CTRL(i));
			pm_runtime_put_noidle(dev);
		}
	}

	pm_runtime_set_suspended(dev);
	pm_runtime_put_noidle(dev);

	clk_disable_unprepare(dwc->clk);
	clk_disable_unprepare(dwc->bus_clk);
}

static int dwc_pwm_runtime_suspend(struct device *dev)
{
	struct pwm_chip *chip = dev_get_drvdata(dev);
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	unsigned int i;

	for (i = 0; i < chip->npwm; i++) {
		dwc->ctx[i].cnt = dwc_pwm_readl(dwc, DWC_TIM_LD_CNT(i));
		dwc->ctx[i].cnt2 = dwc_pwm_readl(dwc, DWC_TIM_LD_CNT2(i));
		dwc->ctx[i].ctrl = dwc_pwm_readl(dwc, DWC_TIM_CTRL(i));
	}

	clk_disable_unprepare(dwc->clk);
	clk_disable_unprepare(dwc->bus_clk);

	return 0;
}

static int dwc_pwm_runtime_resume(struct device *dev)
{
	struct pwm_chip *chip = dev_get_drvdata(dev);
	struct dwc_pwm *dwc = to_dwc_pwm(chip);
	unsigned int i;
	int ret;

	ret = clk_prepare_enable(dwc->bus_clk);
	if (ret) {
		dev_err(dev, "Failed to enable bus clock: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(dwc->clk);
	if (ret) {
		dev_err(dev, "Failed to enable timer clock: %d\n", ret);
		clk_disable_unprepare(dwc->bus_clk);
		return ret;
	}

	for (i = 0; i < chip->npwm; i++) {
		const struct dwc_pwm_ctx *ctx = &dwc->ctx[i];

		/*
		 * Follow the flow from the specification: Program the timer
		 * while it is disabled and only enable it afterwards.
		 */
		dwc_pwm_writel(dwc, ctx->ctrl & ~DWC_TIM_CTRL_EN,
			       DWC_TIM_CTRL(i));
		dwc_pwm_writel(dwc, ctx->cnt, DWC_TIM_LD_CNT(i));
		dwc_pwm_writel(dwc, ctx->cnt2, DWC_TIM_LD_CNT2(i));
		if (ctx->ctrl & DWC_TIM_CTRL_EN)
			dwc_pwm_writel(dwc, ctx->ctrl, DWC_TIM_CTRL(i));
	}

	return 0;
}

static const struct dev_pm_ops dwc_pwm_pm_ops = {
	RUNTIME_PM_OPS(dwc_pwm_runtime_suspend, dwc_pwm_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static const struct of_device_id dwc_pwm_dt_ids[] = {
	{ .compatible = "snps,dw-apb-timers-pwm2" },
	{ .compatible = "eswin,eic7700-pwm" },
	{ }
};
MODULE_DEVICE_TABLE(of, dwc_pwm_dt_ids);

static struct platform_driver dwc_pwm_plat_driver = {
	.driver = {
		.name = "dwc-pwm",
		.pm = pm_ptr(&dwc_pwm_pm_ops),
		.of_match_table = dwc_pwm_dt_ids,
	},
	.probe = dwc_pwm_plat_probe,
	.remove = dwc_pwm_plat_remove,
};
module_platform_driver(dwc_pwm_plat_driver);

MODULE_AUTHOR("Ben Dooks <ben.dooks@codethink.co.uk>");
MODULE_AUTHOR("Xuyang Dong <dongxuyang@eswincomputing.com>");
MODULE_DESCRIPTION("DesignWare PWM Controller (OF bus)");
MODULE_LICENSE("GPL");
