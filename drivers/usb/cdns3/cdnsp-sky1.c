// SPDX-License-Identifier: GPL-2.0
/*
 * cdnsp-sky1.c - CIX Sky1 glue for Cadence USBSSP DRD controller
 *
 * Copyright (C) 2026 CIX Technology Group Co., Ltd.
 */

#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include <linux/usb.h>
#include <linux/usb/hcd.h>

#include "cdnsp-sky1.h"
#include "core.h"

static const char *cix_usb_clk_names[CIX_USB_CLK_NUM] = {
	"sof",
	"axi",
	"lpm",
	"apb",
};

static int cdnsp_sky1_set_mode(struct device *dev, int mode)
{
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);

	return regmap_update_bits(data->usb_syscon, data->strap_offset,
				  GENMASK(data->strap_bit + 1, data->strap_bit),
				  mode << data->strap_bit);
}

/**
 * cdnsp_sky1_clk_enable() - enable the clocks selected by @mask
 * @dev:	Pointer to the device of platform_device
 * @mask:	Bit mask of the clocks to enable
 *
 * Enabling is tracked per clock, so a clock that is already on is not
 * prepared and enabled a second time.
 */

static int cdnsp_sky1_clk_enable(struct device *dev, unsigned long mask)
{
	int i, ret;
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);
	struct clk **cix_usb_clks = data->cix_usb_clks;

	for_each_set_bit(i, &mask, CIX_USB_CLK_NUM) {
		if (test_and_set_bit(i, &data->clks_enabled))
			continue;

		ret = clk_prepare_enable(cix_usb_clks[i]);
		if (ret) {
			clear_bit(i, &data->clks_enabled);
			dev_err(dev, "failed to enable clock %s: %d\n",
				cix_usb_clk_names[i], ret);
			return ret;
		}
	}

	return 0;
}

/**
 * cdnsp_sky1_clk_disable() - disable the clocks selected by @mask
 * @dev:	Pointer to the device of platform_device
 * @mask:	Bit mask of the clocks to disable
 *
 * Only clocks that are recorded as enabled are disabled, so the enable
 * and prepare counts cannot underflow after a partial enable or resume.
 */

static void cdnsp_sky1_clk_disable(struct device *dev, unsigned long mask)
{
	int i;
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);
	struct clk **cix_usb_clks = data->cix_usb_clks;

	for_each_set_bit(i, &mask, CIX_USB_CLK_NUM) {
		if (!test_and_clear_bit(i, &data->clks_enabled))
			continue;

		clk_disable_unprepare(cix_usb_clks[i]);
	}
}

/**
 * cdnsp_sky1_clk_enable_all() - get and enable all clocks of the controller
 * @dev:	Pointer to the device of platform_device
 *
 */

static int cdnsp_sky1_clk_enable_all(struct device *dev)
{
	int i, ret = 0;
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);
	struct clk **cix_usb_clks = data->cix_usb_clks;

	for (i = 0; i < CIX_USB_CLK_NUM; i++) {
		cix_usb_clks[i] = devm_clk_get(dev, cix_usb_clk_names[i]);
		if (IS_ERR(cix_usb_clks[i]))
			return dev_err_probe(dev, PTR_ERR(cix_usb_clks[i]),
					     "could not get %s clock\n",
					     cix_usb_clk_names[i]);
	}

	ret = cdnsp_sky1_clk_enable(dev, CIX_USB_CLK_ALL_MASK);
	if (ret)
		cdnsp_sky1_clk_disable(dev, CIX_USB_CLK_ALL_MASK);

	dev_dbg(dev, "enable sky1 USB clock done\n");
	return ret;
}

/**
 * cdnsp_sky1_clk_disable_all() - disable all clocks for usb controller
 * @dev:	Pointer to the device of platform_device
 *
 */

static void cdnsp_sky1_clk_disable_all(struct device *dev)
{
	cdnsp_sky1_clk_disable(dev, CIX_USB_CLK_ALL_MASK);
}

/**
 * cdnsp_sky1_clk_enable_resume() - enable the clocks that are turned
 * off while suspend
 * @dev:	Pointer to the device of platform_device
 *
 */

static int cdnsp_sky1_clk_enable_resume(struct device *dev)
{
	return cdnsp_sky1_clk_enable(dev, CIX_USB_CLK_SUSPEND_MASK);
}

/**
 * cdnsp_sky1_clk_disable_suspend() - disable the clocks which are not
 * needed when suspend
 * @dev:	Pointer to the device of platform_device
 *
 */

static void cdnsp_sky1_clk_disable_suspend(struct device *dev)
{
	cdnsp_sky1_clk_disable(dev, CIX_USB_CLK_SUSPEND_MASK);
}

static u32 sky1_rcsu_read_status(struct cdnsp_sky1 *data)
{
	return readl(data->rcsu_base + data->rcsu_status_offset);
}

static int sky1_rcsu_handshake(struct cdnsp_sky1 *data, u32 mask, u32 done,
			       u64 timeout_us)
{
	u32	result;
	int	ret;

	ret = readl_poll_timeout(data->rcsu_base + data->rcsu_status_offset,
				 result,
				 (result & mask) == done ||
				 result == U32_MAX,
				 10, timeout_us);
	if (result == U32_MAX)		/* card removed */
		return -ENODEV;
	return ret;
}

static int cdns_sky1_platform_suspend(struct device *dev,
				      bool suspend, bool wakeup)
{
	struct cdns *cdns = dev_get_drvdata(dev);
	struct platform_device *xhci_dev = cdns->host_dev;
	struct usb_hcd  *hcd;
	struct device *parent = cdns->dev->parent;
	struct cdnsp_sky1 *data = dev_get_drvdata(parent);
	u32 value;
	int poll;
	int ret = 0;
	int count = 3;

	if (cdns->role != USB_ROLE_HOST)
		return 0;

	if (!xhci_dev) {
		dev_dbg(dev, "host controller has not been registered\n");
		return 0;
	}

	hcd = dev_get_drvdata(&xhci_dev->dev);
	if (!hcd) {
		dev_dbg(dev, "host controller have not registered\n");
		return 0;
	}

	if (suspend) {
		while (count--) {
			value = readl(hcd->regs + XECP_PM_PMCSR);
			value &= ~PS_MASK;
			value |= PS_D3;
			if (wakeup)
				value |= PS_PME_En;
			else
				value &= ~PS_PME_En;
			writel(value, hcd->regs + XECP_PM_PMCSR);
			/* After controller enters D3, disable AXI and SOF
			 * until AXI valid flag changes to 0.
			 */
			if (sky1_rcsu_handshake(data, AXI_CLOCK_VALID, 0,
						100ULL * 1000)) {
				u32 ctst;

				ctst = sky1_rcsu_read_status(data);
				dev_dbg(dev, "enter D3 failed, register value:%x\n",
					ctst);
			} else {
				break;
			}
		}
		if (count < 0) {
			u32 ctst;

			ctst = sky1_rcsu_read_status(data);
			dev_err(dev, "enter D3 failed after retries, register value:%x\n",
				ctst);
			/*
			 * The controller never left D0, so it is not suspended:
			 * bring it back to D0 explicitly and make sure PME
			 * wakeup stays off instead of leaving it half way.
			 */
			value &= ~PS_MASK;
			value |= PS_D0;
			value &= ~PS_PME_En;
			writel(value, hcd->regs + XECP_PM_PMCSR);
			ret = -ETIMEDOUT;
		}
	} else {
		while (count--) {
			value = readl(hcd->regs + XECP_PM_PMCSR);
			value &= ~PS_MASK;
			value |= PS_D0;
			value &= ~PS_PME_En;
			writel(value, hcd->regs + XECP_PM_PMCSR);
			/* Wait power state back to D0 */
			poll = readl_poll_timeout(hcd->regs + XECP_PM_PMCSR,
						  value,
						  (value & PS_MASK) == 0,
						  10, 100ULL * 1000);
			if (poll) {
				dev_dbg(dev, "exit D3 timeout, power state=0x%lx\n",
					value & PS_MASK);
			} else {
				break;
			}
		}
		if (count < 0) {
			dev_err(dev, "exit D3 timeout after retries, power state=0x%lx\n",
				value & PS_MASK);
			ret = -ETIMEDOUT;
		}
	}

	return ret;
}

static void cdnsp_sky1_configure_controller(struct cdnsp_sky1 *data)
{
	int clk;
	int v0, v1, v2, v3;
	u32 dev_cap, xhci_cap;
	u32 val = 0;

	if (data->u3_disable) {
		dev_dbg(data->dev, "disable u3 port\n");
		writel(D_XEC_CFG_3XPORT_MODE_VALUE, data->device_base
			+ D_XEC_CFG_3XPORT_MODE);
	}
	dev_cap = readl(data->device_base + D_XEC_AXI_CAP);
	xhci_cap = readl(data->xhci_base + D_XEC_AXI_CAP);
	writel(dev_cap | AXI_HALT, data->device_base + D_XEC_AXI_CAP);
	writel(xhci_cap | AXI_HALT, data->xhci_base + D_XEC_AXI_CAP);
	writel(data->axi_bmax_value, data->device_base + D_XEC_AXI_CTRL0);
	writel(data->axi_bmax_value, data->xhci_base + D_XEC_AXI_CTRL0);
	writel(dev_cap & ~AXI_HALT, data->device_base + D_XEC_AXI_CAP);
	writel(xhci_cap & ~AXI_HALT, data->xhci_base + D_XEC_AXI_CAP);
	clk = data->sof_clk_freq;
	v0 =  25 * clk / 100000000;
	v1 = clk / 10000;
	v2 = clk / 10;
	v3 = 125 * clk / 1000000;
	writel(((v0 > 1) ? v0 - 1 : 1), data->device_base
		+ D_XEC_PRE_REG_250NS);
	writel((unsigned int)((v1 / 100 > 1) > 0 ? (v1 / 100) - 1 : 1),
	       data->device_base + D_XEC_PRE_REG_1US);
	writel((unsigned int)((v1 / 10 > 1) > 0 ? (v1 / 10) - 1 : 1),
	       data->device_base + D_XEC_PRE_REG_10US);
	writel(((v1) > 1 ? v1 - 1 : 1), data->device_base
		+ D_XEC_PRE_REG_100US);
	writel((unsigned int)(v3 > 1 ? v3 - 1 : 1),
	       data->device_base + D_XEC_PRE_REG_125US);
	writel(((v2 / 100 > 1) ? (v2 / 100) - 1 : 1), data->device_base
		+ D_XEC_PRE_REG_1MS);
	writel(((v2 / 10 > 1) ? (v2 / 10) - 1 : 1), data->device_base
		+ D_XEC_PRE_REG_10MS);
	writel((v2 > 1 ? v2 - 1 : 1), data->device_base
		+ D_XEC_PRE_REG_100MS);
	dev_dbg(data->dev, "readl:%x, %x ,%x, %x, %x, %x, %x, %x\n",
		readl(data->device_base + D_XEC_PRE_REG_250NS),
		readl(data->device_base + D_XEC_PRE_REG_1US),
		readl(data->device_base + D_XEC_PRE_REG_10US),
		readl(data->device_base + D_XEC_PRE_REG_100US),
		readl(data->device_base + D_XEC_PRE_REG_125US),
		readl(data->device_base + D_XEC_PRE_REG_1MS),
		readl(data->device_base + D_XEC_PRE_REG_10MS),
		readl(data->device_base + D_XEC_PRE_REG_100MS));
	clk = data->lpm_clk_freq;
	v0 =  25 * clk / 100000000;
	v1 = clk / 10000;
	v2 = clk / 10;
	v3 = 125 * clk / 1000000;
	writel(((v0 > 1) ? v0 - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_250NS);
	writel((unsigned int)((v1 / 100 > 1) > 0 ? (v1 / 100) - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_1US);
	writel((unsigned int)((v1 / 10 > 1) > 0 ? (v1 / 10) - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_10US);
	writel(((v1) > 1 ? v1 - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_100US);
	writel((unsigned int)(v3 > 1 ? v3 - 1 : 1),
	       data->device_base + D_XEC_LPM_PRE_REG_125US);
	writel(((v2 / 100 > 1) ? (v2 / 100) - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_1MS);
	writel(((v2 / 10 > 1) ? (v2 / 10) - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_10MS);
	writel((v2 > 1 ? v2 - 1 : 1), data->device_base
		+ D_XEC_LPM_PRE_REG_100MS);
	v0 = readl(data->xhci_base + XEC_USBSSP_CHICKEN_BITS_3);
	v0 &= ~(CFG_APB_TIMEOUT_PSLVERR_EN | CFG_APB_PSLVERR_EN);
	writel(v0, data->xhci_base + XEC_USBSSP_CHICKEN_BITS_3);
	if (data->u3_disable) {
		dev_dbg(data->dev, "disable u3 port\n");
		writel(XEC_CFG_3XPORT_MODE_VALUE, data->xhci_base
			+ XEC_CFG_3XPORT_MODE);
	} else if (data->ssp_disable) {
		dev_dbg(data->dev, "disable ssp\n");
		v0 = readl(data->xhci_base + XEC_CFG_3XPORT_MODE);
		writel(v0  & CFG_3XPORT_MODE_DIS_SSP, data->xhci_base
			+ XEC_CFG_3XPORT_MODE);
	}
	clk = data->sof_clk_freq;
	v0 =  25 * clk / 100000000;
	v1 = clk / 10000;
	v2 = clk / 10;
	v3 = 125 * clk / 1000000;
	writel(((v0 > 1) ? v0 - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_250NS);
	writel((unsigned int)((v1 / 100 > 1) > 0 ? (v1 / 100) - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_1US);
	writel((unsigned int)((v1 / 10 > 1) > 0 ? (v1 / 10) - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_10US);
	writel(((v1) > 1 ? v1 - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_100US);
	writel((unsigned int)(v3 > 1 ? v3 - 1 : 0),
	       data->xhci_base + XEC_PRE_REG_125US);
	writel(((v2 / 100 > 1) ? (v2 / 100) - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_1MS);
	writel(((v2 / 10 > 1) ? (v2 / 10) - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_10MS);
	writel((v2 > 1 ? v2 - 1 : 0), data->xhci_base
		+ XEC_PRE_REG_100MS);
	clk = data->lpm_clk_freq;
	v0 =  25 * clk / 100000000;
	v1 = clk / 10000;
	v2 = clk / 10;
	v3 = 125 * clk / 1000000;
	writel(((v0 > 1) ? v0 - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_250NS);
	writel((unsigned int)((v1 / 100 > 1) > 0 ? (v1 / 100) - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_1US);
	writel((unsigned int)((v1 / 10 > 1) > 0 ? (v1 / 10) - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_10US);
	writel(((v1) > 1 ? v1 - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_100US);
	writel((unsigned int)(v3 > 1 ? v3 - 1 : 0),
	       data->xhci_base + XEC_LPM_PRE_REG_125US);
	writel(((v2 / 100 > 1) ? (v2 / 100) - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_1MS);
	writel(((v2 / 10 > 1) ? (v2 / 10) - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_10MS);
	writel((v2 > 1 ? v2 - 1 : 0), data->xhci_base
		+ XEC_LPM_PRE_REG_100MS);
	val = readl(data->xhci_base + XEC_USBSSP_CLK_GATING_CTRL);
	val |= HOST20_ACLK_GATING_DISABLE | HOST20_UTMI_GATING_DISABLE;
	writel(val, data->xhci_base + XEC_USBSSP_CLK_GATING_CTRL);
}

static int cdnsp_sky1_drd_init(struct cdnsp_sky1 *data)
{
	int ret = 0;

	reset_control_assert(data->reset);
	reset_control_assert(data->preset);
	ret = cdnsp_sky1_clk_enable_all(data->dev);
	if (ret)
		return ret;
	writel(CIX_USB_AXI_WR_CACHE_VALUE, data->rcsu_base);
	cdnsp_sky1_set_mode(data->dev, MODE_STRAP_OTG);
	reset_control_deassert(data->preset);
	cdnsp_sky1_configure_controller(data);
	reset_control_deassert(data->reset);
	return ret;
}

static void __iomem *sky1_of_get_addr_by_name(struct device_node *parent, const char *name)
{
	void __iomem *addr = NULL;
	struct device_node *node;
	int index;

	for_each_child_of_node(parent, node) {
		index = of_property_match_string(node, "reg-names", name);
		if (index >= 0) {
			addr = of_iomap(node, index);
			of_node_put(node);
			break;
		}
	}

	return addr;
}

static void __iomem *sky1_get_addr_by_name(struct device *dev, const char *name)
{
	return sky1_of_get_addr_by_name(dev->of_node, name);
}

static void sky1_put_addr(void __iomem *regs)
{
	if (regs)
		iounmap(regs);
}

struct sky1_usbssp_cfg {
	unsigned int rcsu_status_offset;
};

/* Offset of STRAP_STATUS0, the AXI clock status register, from 0x91c0314. */
static const struct sky1_usbssp_cfg sky1_usbssp_typea_cfg = {
	.rcsu_status_offset = 0xec,
};

/*
 * platform_device_release() frees the platform data of the device it is
 * called for, while of_platform_populate() neither fails nor reports how many
 * devices it created. The device tree therefore has to describe exactly one
 * enabled core node: with none the platform data would leak, with two it
 * would be freed twice.
 */
static int cdnsp_sky1_check_children(struct device *dev)
{
	struct device_node *node;
	int count = 0;

	for_each_child_of_node(dev->of_node, node) {
		if (of_device_is_available(node) &&
		    of_device_is_compatible(node, "cdns,usb3"))
			count++;
	}

	if (count != 1)
		return dev_err_probe(dev, -EINVAL,
				     "expected one enabled \"cdns,usb3\" child, found %d\n",
				     count);

	return 0;
}

static int cdnsp_sky1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct of_dev_auxdata cdns_sky1_auxdata[] = {
		{ .compatible = "cdns,usb3", },
		{},
	};
	const struct sky1_usbssp_cfg *cfg;
	struct cdnsp_sky1 *data;
	struct cdns3_platform_data *cdns_sky1_pdata;
	struct resource *res;
	unsigned int args[2];
	int ret = 0;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	cfg = of_device_get_match_data(dev);
	if (!cfg)
		return dev_err_probe(dev, -ENODEV, "unsupported device\n");
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return dev_err_probe(dev, -ENODEV, "missing register range\n");
	ret = cdnsp_sky1_check_children(dev);
	if (ret)
		return ret;
	/*
	 * The two Type-A controllers share one RCSU block and their
	 * register ranges overlap, so the range is mapped without
	 * requesting it: request_mem_region() would make the second
	 * controller fail with -EBUSY.
	 */
	data->rcsu_base = devm_ioremap(dev, res->start, resource_size(res));
	if (!data->rcsu_base)
		return dev_err_probe(dev, -ENOMEM, "failed to map registers\n");
	data->rcsu_status_offset = cfg->rcsu_status_offset;
	data->reset = devm_reset_control_get_exclusive(&pdev->dev, "core");
	if (IS_ERR(data->reset))
		return dev_err_probe(dev, PTR_ERR(data->reset),
				     "failed to get core reset\n");
	data->preset = devm_reset_control_get_exclusive(&pdev->dev, "apb");
	if (IS_ERR(data->preset))
		return dev_err_probe(dev, PTR_ERR(data->preset),
				     "failed to get APB reset\n");
	platform_set_drvdata(pdev, data);
	data->dev = dev;
	data->usb_syscon =
		syscon_regmap_lookup_by_phandle_args(node, "cix,usb-syscon",
						     2, args);
	if (IS_ERR(data->usb_syscon))
		return dev_err_probe(dev, PTR_ERR(data->usb_syscon),
				     "failed to get S5 system controller\n");
	data->strap_offset = args[0];
	data->strap_bit = args[1];
	data->u3_disable = device_property_read_bool(dev, "cix,u3-port-disable");
	data->ssp_disable = device_property_read_bool(dev, "cix,ssp-disable");
	data->sof_clk_freq = CIX_USB_CLK_8M;
	data->lpm_clk_freq = CIX_USB_CLK_32K;
	data->axi_bmax_value = AXI_BMAX_VALUE_DEFAULT;
	data->xhci_base = sky1_get_addr_by_name(dev, "xhci");
	if (!data->xhci_base) {
		ret = -ENODEV;
		goto err_put_xhci;
	}
	data->device_base = sky1_get_addr_by_name(dev, "dev");
	if (!data->device_base) {
		ret = -ENODEV;
		goto err_put_addrs;
	}
	ret = cdnsp_sky1_drd_init(data);
	if (ret == -ETIMEDOUT)
		ret = -EPROBE_DEFER;
	if (ret) {
		/*
		 * drd_init() leaves the clocks disabled and the resets
		 * asserted on failure; only the address mappings are
		 * left to release.
		 */
		goto err_put_addrs;
	}
	/*
	 * platform_device_release() kfree()s dev.platform_data, so this
	 * buffer belongs to the child device once it is created. It cannot be
	 * devm-managed. cdnsp_sky1_check_children() guarantees that exactly one
	 * child takes it over, so it is not released here, not even on failure:
	 * a child that was created and then failed to register frees it on its
	 * own.
	 */
	cdns_sky1_pdata = kzalloc(sizeof(*cdns_sky1_pdata), GFP_KERNEL);
	if (!cdns_sky1_pdata) {
		ret = -ENOMEM;
		goto err_quiesce;
	}
	cdns_sky1_pdata->platform_suspend = cdns_sky1_platform_suspend;
	cdns_sky1_pdata->quirks = CDNS3_DEFAULT_PM_RUNTIME_ALLOW;
	cdns_sky1_auxdata[0].platform_data = cdns_sky1_pdata;
	ret = of_platform_populate(node, NULL, cdns_sky1_auxdata, dev);
	if (ret) {
		dev_err(dev, "failed to create children: %d\n", ret);
		goto err_quiesce;
	}
	device_set_wakeup_capable(dev, true);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	return 0;

err_quiesce:
	reset_control_assert(data->reset);
	reset_control_assert(data->preset);
	cdnsp_sky1_clk_disable_all(dev);
err_put_addrs:
	sky1_put_addr(data->device_base);
err_put_xhci:
	sky1_put_addr(data->xhci_base);
	return ret;
}

static void cdnsp_sky1_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);

	pm_runtime_get_sync(dev);
	of_platform_depopulate(dev);
	sky1_put_addr(data->xhci_base);
	sky1_put_addr(data->device_base);
	reset_control_assert(data->reset);
	reset_control_assert(data->preset);
	cdnsp_sky1_clk_disable_all(dev);
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_put_noidle(dev);
}

static int cdnsp_sky1_find_cdns_dev(struct device *dev, void *data)
{
	struct device **cdns_dev = data;

	if (dev->of_node && of_device_is_compatible(dev->of_node, "cdns,usb3")) {
		/* keep a reference: the pointer is used after the iteration */
		*cdns_dev = get_device(dev);
		return 1;
	}
	return 0;
}

/*
 * The resets are left alone here. Asserting them throws away the OTG
 * registers programmed by cdns_drd_init(), and nothing programs them again
 * after the child device resumes, so the controller keeps its state across
 * system suspend and only the clocks are gated.
 */
static int cdnsp_sky1_system_suspend(struct device *dev)
{
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);
	struct device *cdns_dev = NULL;

	/*
	 * The wake-up interrupt and the host interrupt are the same interrupt,
	 * so gating the axi and sof clocks takes the port status change
	 * interrupt away. Keep the clocks running when the child device, which
	 * owns the interrupt, is armed for wakeup.
	 */
	device_for_each_child(dev, &cdns_dev, cdnsp_sky1_find_cdns_dev);
	if (cdns_dev) {
		bool wakeup = device_may_wakeup(cdns_dev);

		put_device(cdns_dev);
		if (wakeup)
			return 0;
	}

	/*
	 * cdns_sky1_platform_suspend() only asks for D3 in host role, so in
	 * device or idle OTG role, and when the D3 entry timed out, the
	 * controller is still clocked and its register interface is in use.
	 * Gate the clocks only once AXI_CLOCK_VALID has dropped.
	 */
	if (sky1_rcsu_read_status(data) & AXI_CLOCK_VALID)
		return 0;

	cdnsp_sky1_clk_disable_suspend(dev);

	return 0;
}

static int cdnsp_sky1_system_resume(struct device *dev)
{
	return cdnsp_sky1_clk_enable_resume(dev);
}

static const struct dev_pm_ops cdnsp_sky1_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(cdnsp_sky1_system_suspend, cdnsp_sky1_system_resume)
};

static const struct of_device_id cdns_sky1_of_match[] = {
	{
		.compatible = "cix,sky1-usbssp",
		.data = &sky1_usbssp_typea_cfg,
	},
	{}
};
MODULE_DEVICE_TABLE(of, cdns_sky1_of_match);

static void cdnsp_sky1_shutdown(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cdnsp_sky1 *data = dev_get_drvdata(dev);
	struct device *cdns_dev = NULL;

	/*
	 * The wakeup interrupt and the host interrupt are the same one, so
	 * the controller has to stay alive when wakeup is enabled on the
	 * child device, which is the one that owns the interrupt.
	 */
	device_for_each_child(dev, &cdns_dev, cdnsp_sky1_find_cdns_dev);
	if (cdns_dev && device_may_wakeup(cdns_dev)) {
		put_device(cdns_dev);
		return;
	}

	/*
	 * Same teardown as remove(): depopulate the child while its clocks
	 * are still on, so that its driver stops the controller and frees
	 * the interrupts before the resets and the clocks are taken away.
	 */
	pm_runtime_get_sync(dev);
	of_platform_depopulate(dev);
	reset_control_assert(data->reset);
	reset_control_assert(data->preset);
	cdnsp_sky1_clk_disable_all(dev);
	pm_runtime_put_noidle(dev);
	put_device(cdns_dev);
}

static struct platform_driver cdnsp_sky1_driver = {
	.probe		= cdnsp_sky1_probe,
	.remove		= cdnsp_sky1_remove,
	.shutdown	= cdnsp_sky1_shutdown,
	.driver		= {
		.name	= "cdnsp-sky1",
		.of_match_table	= cdns_sky1_of_match,
		.pm	= pm_sleep_ptr(&cdnsp_sky1_pm_ops),
	},
};

module_platform_driver(cdnsp_sky1_driver);

MODULE_ALIAS("platform:cdnsp-sky1");
MODULE_DESCRIPTION("CIX Sky1 Cadence USBSSP DRD glue driver");
MODULE_AUTHOR("Hongliang Yang <hongliang.yang@cixtech.com>");
MODULE_LICENSE("GPL");
