// SPDX-License-Identifier: GPL-2.0
/*
 * dwc3-xilinx.c - Xilinx DWC3 controller specific glue driver
 *
 * Authors: Manish Narani <manish.narani@xilinx.com>
 *          Anurag Kumar Vulisha <anurag.kumar.vulisha@xilinx.com>
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/consumer.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/of_address.h>
#include <linux/delay.h>
#include <linux/firmware/xlnx-zynqmp.h>
#include <linux/io.h>

#include <linux/phy/phy.h>

#include "core.h"
#include "glue.h"

/* USB phy reset mask register */
#define XLNX_USB_PHY_RST_EN			0x001C
#define XLNX_PHY_RST_MASK			0x1

/* Xilinx USB 3.0 IP Register */
#define XLNX_USB_TRAFFIC_ROUTE_CONFIG		0x005C
#define XLNX_USB_TRAFFIC_ROUTE_FPD		0x1

/* USB 2.0 IP Register */
#define XLNX_USB2_TRAFFIC_ROUTE_CONFIG		0x0044

#define XLNX_USB_FPD_PIPE_CLK			0x7c
#define PIPE_CLK_DESELECT			1
#define PIPE_CLK_SELECT				0
#define XLNX_USB_FPD_POWER_PRSNT		0x80
#define FPD_POWER_PRSNT_OPTION			BIT(0)

#define XLNX_MMI_USB_TX_DEEMPH_DEF		0x8c45

struct dwc3_xlnx;

struct dwc3_xlnx_platdata {
	int (*init)(struct dwc3_xlnx *priv_data);
	void (*teardown)(void *data);
	bool flat;
};

struct dwc3_xlnx {
	int				num_clocks;
	struct clk_bulk_data		*clks;
	struct device			*dev;
	void __iomem			*regs;
	const struct dwc3_xlnx_platdata	*plat;
	struct dwc3			dwc;
	struct phy			*usb3_phy;
	struct reset_control		*usb_crst;
	struct reset_control		*usb_hibrst;
	struct reset_control		*usb_apbrst;
};

#define to_dwc3_xlnx(d)	container_of((d), struct dwc3_xlnx, dwc)

/*
 * The flat model hands the glue device over to the DWC3 core, which stores
 * its own context in the driver data. The legacy model keeps the glue
 * context there. Use the match data, which is available either way, to tell
 * the two apart.
 */
static struct dwc3_xlnx *dwc3_xlnx_get_priv(struct device *dev)
{
	const struct dwc3_xlnx_platdata *plat = device_get_match_data(dev);

	if (plat && plat->flat)
		return to_dwc3_xlnx(dev_get_drvdata(dev));

	return dev_get_drvdata(dev);
}

static void dwc3_xlnx_mask_phy_rst(struct dwc3_xlnx *priv_data, bool mask)
{
	u32 reg;

	/*
	 * Enable or disable ULPI PHY reset from USB Controller.
	 * This does not actually reset the phy, but just controls
	 * whether USB controller can or cannot reset ULPI PHY.
	 */
	reg = readl(priv_data->regs + XLNX_USB_PHY_RST_EN);

	if (mask)
		reg &= ~XLNX_PHY_RST_MASK;
	else
		reg |= XLNX_PHY_RST_MASK;

	writel(reg, priv_data->regs + XLNX_USB_PHY_RST_EN);
}

static void dwc3_xlnx_set_coherency(struct dwc3_xlnx *priv_data, u32 coherency_offset)
{
	struct device		*dev = priv_data->dev;
	u32			reg;

	/*
	 * This routes the USB DMA traffic to go through FPD path instead
	 * of reaching DDR directly. This traffic routing is needed to
	 * make SMMU and CCI work with USB DMA.
	 */
	if (of_dma_is_coherent(dev->of_node) || device_iommu_mapped(dev)) {
		reg = readl(priv_data->regs + coherency_offset);
		reg |= XLNX_USB_TRAFFIC_ROUTE_FPD;
		writel(reg, priv_data->regs + coherency_offset);
	}
}

static int dwc3_xlnx_init_versal(struct dwc3_xlnx *priv_data)
{
	struct device		*dev = priv_data->dev;
	struct reset_control	*crst;
	int			ret;

	crst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(crst))
		return dev_err_probe(dev, PTR_ERR(crst), "failed to get reset signal\n");

	dwc3_xlnx_mask_phy_rst(priv_data, false);

	/* assert and deassert reset */
	ret = reset_control_reset(crst);
	if (ret)
		return dev_err_probe(dev, ret, "failed to assert and deassert reset\n");

	dwc3_xlnx_mask_phy_rst(priv_data, true);
	dwc3_xlnx_set_coherency(priv_data, XLNX_USB2_TRAFFIC_ROUTE_CONFIG);

	return 0;
}

static void dwc3_xlnx_versal2_teardown(void *data)
{
	struct dwc3_xlnx *priv_data = data;

	phy_power_off(priv_data->usb3_phy);
	reset_control_assert(priv_data->usb_crst);
	phy_exit(priv_data->usb3_phy);
}

static int dwc3_xlnx_init_versal2(struct dwc3_xlnx *priv_data)
{
	struct device *dev = priv_data->dev;
	int ret;

	priv_data->usb3_phy = devm_phy_optional_get(dev, "usb3-phy");
	if (IS_ERR(priv_data->usb3_phy))
		return dev_err_probe(dev, PTR_ERR(priv_data->usb3_phy),
				     "failed to get USB3 PHY\n");

	priv_data->usb_crst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(priv_data->usb_crst))
		return dev_err_probe(dev, PTR_ERR(priv_data->usb_crst),
				     "failed to get reset signal\n");

	ret = reset_control_assert(priv_data->usb_crst);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to assert reset\n");

	ret = phy_init(priv_data->usb3_phy);
	if (ret < 0)
		return ret;

	ret = reset_control_deassert(priv_data->usb_crst);
	if (ret < 0) {
		dev_err_probe(dev, ret, "failed to deassert reset\n");
		goto err_phy_exit;
	}

	ret = phy_power_on(priv_data->usb3_phy);
	if (ret < 0)
		goto err_crst_assert;

	return devm_add_action_or_reset(dev, dwc3_xlnx_versal2_teardown,
					priv_data);

err_crst_assert:
	reset_control_assert(priv_data->usb_crst);
err_phy_exit:
	phy_exit(priv_data->usb3_phy);

	return ret;
}

static void dwc3_xlnx_zynqmp_teardown(void *data)
{
	struct dwc3_xlnx *priv_data = data;

	phy_power_off(priv_data->usb3_phy);

	/*
	 * Undo only the reset cycle init performed.  As on the init error
	 * path, the unconditional deasserts are not paired with an assert
	 * here: with no usb3-phy, resetting the core could break a USB3
	 * configuration that is live but missing from the device tree.
	 */
	if (priv_data->usb3_phy) {
		reset_control_assert(priv_data->usb_hibrst);
		reset_control_assert(priv_data->usb_crst);
		reset_control_assert(priv_data->usb_apbrst);
	}

	phy_exit(priv_data->usb3_phy);
}

/*
 * Run the platform teardown explicitly, so the resets are asserted while the
 * clocks are still running.  devm_release_action() unlinks the action before
 * calling it, so devres will not run it a second time.
 */
static void dwc3_xlnx_release_teardown(struct device *dev,
				       struct dwc3_xlnx *priv_data)
{
	void (*teardown)(void *data) = priv_data->plat->teardown;

	if (teardown && devm_is_action_added(dev, teardown, priv_data))
		devm_release_action(dev, teardown, priv_data);
}

static int dwc3_xlnx_init_zynqmp(struct dwc3_xlnx *priv_data)
{
	struct device		*dev = priv_data->dev;
	struct gpio_desc	*reset_gpio;
	int			ret = 0;

	priv_data->usb3_phy = devm_phy_optional_get(dev, "usb3-phy");
	if (IS_ERR(priv_data->usb3_phy)) {
		ret = PTR_ERR(priv_data->usb3_phy);
		dev_err_probe(dev, ret,
			      "failed to get USB3 PHY\n");
		goto err;
	}

	priv_data->usb_crst = devm_reset_control_get_exclusive(dev, "usb_crst");
	if (IS_ERR(priv_data->usb_crst)) {
		ret = PTR_ERR(priv_data->usb_crst);
		dev_err_probe(dev, ret,
			      "failed to get core reset signal\n");
		goto err;
	}

	priv_data->usb_hibrst = devm_reset_control_get_exclusive(dev, "usb_hibrst");
	if (IS_ERR(priv_data->usb_hibrst)) {
		ret = PTR_ERR(priv_data->usb_hibrst);
		dev_err_probe(dev, ret,
			      "failed to get hibernation reset signal\n");
		goto err;
	}

	priv_data->usb_apbrst = devm_reset_control_get_exclusive(dev, "usb_apbrst");
	if (IS_ERR(priv_data->usb_apbrst)) {
		ret = PTR_ERR(priv_data->usb_apbrst);
		dev_err_probe(dev, ret,
			      "failed to get APB reset signal\n");
		goto err;
	}

	/*
	 * Asserting the core resets is not required unless a USB3 PHY is used.
	 * They may also break the configuration if USB3 is actually in use but
	 * the usb3-phy entry is missing from the device tree. Therefore, skip
	 * a full reset cycle and just deassert the resets if the phy is
	 * absent.
	 */
	if (priv_data->usb3_phy) {
		ret = reset_control_assert(priv_data->usb_crst);
		if (ret < 0) {
			dev_err(dev, "Failed to assert core reset\n");
			goto err;
		}

		ret = reset_control_assert(priv_data->usb_hibrst);
		if (ret < 0) {
			dev_err(dev, "Failed to assert hibernation reset\n");
			goto err;
		}

		ret = reset_control_assert(priv_data->usb_apbrst);
		if (ret < 0) {
			dev_err(dev, "Failed to assert APB reset\n");
			goto err;
		}
	}

	ret = phy_init(priv_data->usb3_phy);
	if (ret < 0)
		goto err;

	ret = reset_control_deassert(priv_data->usb_apbrst);
	if (ret < 0) {
		dev_err(dev, "Failed to release APB reset\n");
		goto err_phy_exit;
	}

	if (priv_data->usb3_phy) {
		/* Set PIPE Power Present signal in FPD Power Present Register */
		writel(FPD_POWER_PRSNT_OPTION, priv_data->regs + XLNX_USB_FPD_POWER_PRSNT);
		/* Set the PIPE Clock Select bit in FPD PIPE Clock register */
		writel(PIPE_CLK_SELECT, priv_data->regs + XLNX_USB_FPD_PIPE_CLK);
	} else {
		/* Deselect the PIPE Clock Select bit in FPD PIPE Clock register */
		writel(PIPE_CLK_DESELECT, priv_data->regs + XLNX_USB_FPD_PIPE_CLK);
	}

	ret = reset_control_deassert(priv_data->usb_crst);
	if (ret < 0) {
		dev_err(dev, "Failed to release core reset\n");
		goto err_reset_assert;
	}

	ret = reset_control_deassert(priv_data->usb_hibrst);
	if (ret < 0) {
		dev_err(dev, "Failed to release hibernation reset\n");
		goto err_reset_assert;
	}

	ret = phy_power_on(priv_data->usb3_phy);
	if (ret < 0)
		goto err_reset_assert;

	/* ulpi reset via gpio-modepin or gpio-framework driver */
	reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset_gpio)) {
		ret = PTR_ERR(reset_gpio);
		goto err_phy_power_off;
	}

	if (reset_gpio) {
		usleep_range(5000, 10000);
		gpiod_set_value_cansleep(reset_gpio, 0);
		usleep_range(5000, 10000);
	}

	dwc3_xlnx_set_coherency(priv_data, XLNX_USB_TRAFFIC_ROUTE_CONFIG);

	return devm_add_action_or_reset(dev, dwc3_xlnx_zynqmp_teardown,
					priv_data);

err_phy_power_off:
	phy_power_off(priv_data->usb3_phy);
err_reset_assert:
	/*
	 * Undo only the reset cycle performed above.  That cycle is skipped
	 * when there is no usb3-phy.  The deasserts stay unconditional so a
	 * core the bootloader left in reset still comes up, but they are
	 * deliberately not paired with an assert here: resetting a USB3
	 * configuration that is live but missing from the device tree could
	 * break it.  Asserting an already asserted reset is harmless, so one
	 * block covers however far the cycle's deasserts got.
	 */
	if (priv_data->usb3_phy) {
		reset_control_assert(priv_data->usb_hibrst);
		reset_control_assert(priv_data->usb_crst);
		reset_control_assert(priv_data->usb_apbrst);
	}
err_phy_exit:
	phy_exit(priv_data->usb3_phy);
err:
	return ret;
}

static const struct dwc3_xlnx_platdata zynqmp_platdata = {
	.init = dwc3_xlnx_init_zynqmp,
	.teardown = dwc3_xlnx_zynqmp_teardown,
};

static const struct dwc3_xlnx_platdata versal_platdata = {
	.init = dwc3_xlnx_init_versal,
};

static const struct dwc3_xlnx_platdata versal2_platdata = {
	.init = dwc3_xlnx_init_versal2,
	.teardown = dwc3_xlnx_versal2_teardown,
	.flat = true,
};

static const struct of_device_id dwc3_xlnx_of_match[] = {
	{
		.compatible = "xlnx,zynqmp-dwc3",
		.data = &zynqmp_platdata,
	},
	{
		.compatible = "xlnx,versal-dwc3",
		.data = &versal_platdata,
	},
	{
		.compatible = "amd,versal2-mmi-dwc3",
		.data = &versal2_platdata,
	},
	{ /* Sentinel */ }
};
MODULE_DEVICE_TABLE(of, dwc3_xlnx_of_match);

static int dwc3_set_swnode(struct device *dev)
{
	struct device_node *np = dev->of_node, *dwc3_np;
	struct property_entry props[2];
	int prop_idx = 0, ret = 0;

	dwc3_np = of_get_compatible_child(np, "snps,dwc3");
	if (!dwc3_np) {
		ret = -ENODEV;
		dev_err(dev, "failed to find dwc3 core child\n");
		return ret;
	}

	memset(props, 0, sizeof(struct property_entry) * ARRAY_SIZE(props));
	if (of_dma_is_coherent(dwc3_np))
		props[prop_idx++] = PROPERTY_ENTRY_U16("snps,gsbuscfg0-reqinfo",
						       0xffff);
	of_node_put(dwc3_np);

	if (prop_idx)
		ret = device_create_managed_software_node(dev, props, NULL);

	return ret;
}

/*
 * Steps both probe models share: claim the glue context, map the wrapper
 * registers where there are any, turn the clocks on and run the platform
 * init.  The models differ only in what they do with the core afterwards.
 */
static int dwc3_xlnx_probe_common(struct platform_device *pdev,
				  struct dwc3_xlnx **priv)
{
	const struct dwc3_xlnx_platdata *plat;
	struct dwc3_xlnx *priv_data;
	struct device *dev = &pdev->dev;
	int ret;

	plat = device_get_match_data(dev);
	if (!plat || !plat->init)
		return dev_err_probe(dev, -ENODEV,
				     "missing platform match data\n");

	priv_data = devm_kzalloc_obj(dev, *priv_data);
	if (!priv_data)
		return -ENOMEM;

	priv_data->plat = plat;
	priv_data->dev = dev;
	platform_set_drvdata(pdev, priv_data);

	/*
	 * Only the wrapper models have glue registers of their own.  The flat
	 * model hands the controller resource straight to the DWC3 core.
	 */
	if (!plat->flat) {
		priv_data->regs = devm_platform_ioremap_resource(pdev, 0);
		if (IS_ERR(priv_data->regs))
			return dev_err_probe(dev, PTR_ERR(priv_data->regs),
					     "failed to map registers\n");
	}

	ret = devm_clk_bulk_get_all(dev, &priv_data->clks);
	if (ret < 0)
		return ret;

	priv_data->num_clocks = ret;

	ret = clk_bulk_prepare_enable(priv_data->num_clocks, priv_data->clks);
	if (ret)
		return ret;

	ret = plat->init(priv_data);
	if (ret) {
		/*
		 * Registering the teardown is the last thing init does, so a
		 * failure here means it either never registered or has already
		 * run.  Only the clocks are left to undo.
		 */
		clk_bulk_disable_unprepare(priv_data->num_clocks,
					   priv_data->clks);
		return ret;
	}

	*priv = priv_data;

	return 0;
}

static int dwc3_xlnx_probe_flat(struct platform_device *pdev,
				struct dwc3_xlnx *priv_data)
{
	struct dwc3_probe_data probe_data = {};
	struct device *dev = &pdev->dev;
	struct resource *res;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		ret = -ENODEV;
		goto err_clk_put;
	}

	priv_data->dwc.dev = dev;
	probe_data.dwc = &priv_data->dwc;
	probe_data.res = res;
	probe_data.ignore_clocks_and_resets = true;
	probe_data.properties = DWC3_DEFAULT_PROPERTIES;

	if (of_dma_is_coherent(dev->of_node))
		probe_data.properties.gsbuscfg0_reqinfo = 0xf0f0;

	probe_data.properties.csr_tx_deemph_field_1 = XLNX_MMI_USB_TX_DEEMPH_DEF;

	ret = dwc3_core_probe(&probe_data);
	if (ret)
		goto err_clk_put;

	return 0;

err_clk_put:
	dwc3_xlnx_release_teardown(dev, priv_data);
	clk_bulk_disable_unprepare(priv_data->num_clocks, priv_data->clks);

	return ret;
}

static int dwc3_xlnx_probe_legacy(struct platform_device *pdev,
				  struct dwc3_xlnx *priv_data)
{
	struct device_node *np = pdev->dev.of_node;
	struct device *dev = &pdev->dev;
	int ret;

	ret = dwc3_set_swnode(dev);
	if (ret)
		goto err_clk_put;

	ret = of_platform_populate(np, NULL, NULL, dev);
	if (ret)
		goto err_clk_put;

	pm_runtime_set_active(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret < 0)
		goto err_pm_set_suspended;

	pm_suspend_ignore_children(dev, false);
	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		goto err_pm_set_suspended;

	return 0;

err_pm_set_suspended:
	of_platform_depopulate(dev);
	pm_runtime_set_suspended(dev);

err_clk_put:
	dwc3_xlnx_release_teardown(dev, priv_data);
	clk_bulk_disable_unprepare(priv_data->num_clocks, priv_data->clks);

	return ret;
}

static int dwc3_xlnx_probe(struct platform_device *pdev)
{
	struct dwc3_xlnx *priv_data;
	int ret;

	ret = dwc3_xlnx_probe_common(pdev, &priv_data);
	if (ret)
		return ret;

	if (priv_data->plat->flat)
		return dwc3_xlnx_probe_flat(pdev, priv_data);

	return dwc3_xlnx_probe_legacy(pdev, priv_data);
}

static void dwc3_xlnx_remove(struct platform_device *pdev)
{
	struct device		*dev = &pdev->dev;
	struct dwc3_xlnx	*priv_data = dwc3_xlnx_get_priv(dev);

	if (priv_data->plat->flat)
		dwc3_core_remove(&priv_data->dwc);
	else
		of_platform_depopulate(dev);

	/*
	 * This is also what makes .shutdown behave the same as .remove:
	 * device_shutdown() does not call devres_release_all(), so a teardown
	 * left to devres would never run on the shutdown path.
	 */
	dwc3_xlnx_release_teardown(dev, priv_data);

	clk_bulk_disable_unprepare(priv_data->num_clocks, priv_data->clks);
	priv_data->num_clocks = 0;

	if (priv_data->plat->flat)
		return;

	pm_runtime_put_noidle(dev);
	pm_runtime_set_suspended(dev);
}

static int __maybe_unused dwc3_xlnx_runtime_suspend(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);
	int ret;

	/* Quiesce the core while its register interface is still clocked. */
	if (priv_data->plat->flat) {
		ret = dwc3_runtime_suspend(&priv_data->dwc);
		if (ret)
			return ret;
	}

	clk_bulk_disable(priv_data->num_clocks, priv_data->clks);

	return 0;
}

static int __maybe_unused dwc3_xlnx_runtime_resume(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);
	int ret;

	ret = clk_bulk_enable(priv_data->num_clocks, priv_data->clks);
	if (ret)
		return ret;

	if (priv_data->plat->flat) {
		ret = dwc3_runtime_resume(&priv_data->dwc);
		if (ret)
			clk_bulk_disable(priv_data->num_clocks, priv_data->clks);
	}

	return ret;
}

static int __maybe_unused dwc3_xlnx_runtime_idle(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);

	if (priv_data->plat->flat)
		return dwc3_runtime_idle(&priv_data->dwc);

	pm_runtime_autosuspend(dev);

	return 0;
}

static int __maybe_unused dwc3_xlnx_suspend(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);
	int ret;

	/* Quiesce the core while its register interface is still clocked. */
	if (priv_data->plat->flat) {
		ret = dwc3_pm_suspend(&priv_data->dwc);
		if (ret)
			return ret;
	}

	ret = phy_power_off(priv_data->usb3_phy);
	if (ret < 0)
		goto err_core_resume;

	ret = phy_exit(priv_data->usb3_phy);
	if (ret < 0)
		goto err_phy_power_on;

	/* Disable the clocks */
	clk_bulk_disable(priv_data->num_clocks, priv_data->clks);

	return 0;

err_phy_power_on:
	if (phy_power_on(priv_data->usb3_phy))
		dev_err(dev, "failed to restore PHY power after suspend error\n");
err_core_resume:
	if (priv_data->plat->flat)
		dwc3_pm_resume(&priv_data->dwc);

	return ret;
}

static int __maybe_unused dwc3_xlnx_resume(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);
	int ret;

	ret = clk_bulk_enable(priv_data->num_clocks, priv_data->clks);
	if (ret)
		return ret;

	ret = phy_init(priv_data->usb3_phy);
	if (ret < 0)
		goto err_clk_disable;

	ret = phy_power_on(priv_data->usb3_phy);
	if (ret < 0)
		goto err_phy_exit;

	if (priv_data->plat->flat) {
		ret = dwc3_pm_resume(&priv_data->dwc);
		if (ret)
			goto err_phy_power_off;
	}

	return 0;

err_phy_power_off:
	phy_power_off(priv_data->usb3_phy);
err_phy_exit:
	phy_exit(priv_data->usb3_phy);
err_clk_disable:
	clk_bulk_disable(priv_data->num_clocks, priv_data->clks);

	return ret;
}

#ifdef CONFIG_PM_SLEEP
static void dwc3_xlnx_complete(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);

	if (priv_data->plat->flat)
		dwc3_pm_complete(&priv_data->dwc);
}

static int dwc3_xlnx_prepare(struct device *dev)
{
	struct dwc3_xlnx *priv_data = dwc3_xlnx_get_priv(dev);

	if (priv_data->plat->flat)
		return dwc3_pm_prepare(&priv_data->dwc);

	return 0;
}
#else
#define dwc3_xlnx_complete NULL
#define dwc3_xlnx_prepare NULL
#endif /* CONFIG_PM_SLEEP */

static const struct dev_pm_ops dwc3_xlnx_dev_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(dwc3_xlnx_suspend, dwc3_xlnx_resume)
	SET_RUNTIME_PM_OPS(dwc3_xlnx_runtime_suspend,
			   dwc3_xlnx_runtime_resume, dwc3_xlnx_runtime_idle)
	.complete = dwc3_xlnx_complete,
	.prepare = dwc3_xlnx_prepare,
};

static struct platform_driver dwc3_xlnx_driver = {
	.probe		= dwc3_xlnx_probe,
	.remove		= dwc3_xlnx_remove,
	.shutdown	= dwc3_xlnx_remove,
	.driver		= {
		.name		= "dwc3-xilinx",
		.of_match_table	= dwc3_xlnx_of_match,
		.pm		= &dwc3_xlnx_dev_pm_ops,
	},
};

module_platform_driver(dwc3_xlnx_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Xilinx DWC3 controller specific glue driver");
MODULE_AUTHOR("Manish Narani <manish.narani@xilinx.com>");
MODULE_AUTHOR("Anurag Kumar Vulisha <anurag.kumar.vulisha@xilinx.com>");
