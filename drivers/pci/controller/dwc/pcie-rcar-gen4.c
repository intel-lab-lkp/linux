// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCIe controller driver for Renesas R-Car Gen4 Series SoCs
 * Copyright (C) 2022-2023 Renesas Electronics Corporation
 *
 * The r8a779g0 (R-Car V4H) controller requires a specific firmware to be
 * provided, to initialize the PHY. Otherwise, the PCIe controller will not
 * work.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_pci.h>
#include <linux/pci.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>

#include "../../pci.h"
#include "../pci-host-common.h"
#include "pcie-designware.h"

/* Renesas-specific */
/* PCIe Mode Setting Register 0 */
#define PCIEMSR0		0x0000
#define APP_SRIS_MODE		BIT(6)
#define DEVICE_TYPE_EP		0
#define DEVICE_TYPE_RC		BIT(4)
#define BIFUR_MOD_SET_ON	BIT(0)

/* MSI Capability */
#define MSICAP0			0x0050
#define MSICAP0_MMESCAP_MASK	GENMASK(19, 17)
#define MSICAP0_MSIE		BIT(16)

/* PCIe Reset Status */
#define PCIERSTSTS		0x0020
#define SMLH_REQ_RST_NOT	BIT(2)
#define LINK_REQ_RST_NOT	BIT(1)
#define LINK_DOWN_RESET_MASK	(SMLH_REQ_RST_NOT | LINK_REQ_RST_NOT)

/* PCIe Interrupt Status 0 */
#define PCIEINTSTS0		0x0084

/* PCIe Reset Status Enable */
#define PCIERSTSTSEN		0x0300

/* PCIe Interrupt Status 0 Enable */
#define PCIEINTSTS0EN		0x0310
#define MSI_CTRL_INT		BIT(26)
#define SMLH_LINK_UP		BIT(7)
#define RDLH_LINK_UP		BIT(6)

/* Root Port notifications routed to intreq_pcim_lperr ("aer") */
#define AER_RC_ERR_MSI		BIT(29)
#define AER_RC_ERR_INT		BIT(27)
#define RP_AER_MASK		(AER_RC_ERR_MSI | AER_RC_ERR_INT)

/* Root Port notifications routed to intreq_pcim_sub ("msi") */
#define BW_MGT_MSI		BIT(23)
#define BW_MGT_INT		BIT(22)
#define LINK_AUTO_BW_MSI	BIT(21)
#define LINK_AUTO_BW_INT	BIT(20)
#define PME_MSI			BIT(12)
#define PME_INT			BIT(10)
#define RP_SUB_MASK		(BW_MGT_MSI | BW_MGT_INT | LINK_AUTO_BW_MSI | \
				 LINK_AUTO_BW_INT | PME_MSI | PME_INT)

/* PCIe DMA Interrupt Status Enable */
#define PCIEDMAINTSTSEN		0x0314
#define PCIEDMAINTSTSEN_INIT	GENMASK(15, 0)

/* PCIe Reset Status Clear */
#define PCIERSTSTSCLR		0x0330

/* PCIe Interrupt Status 0 Clear */
#define PCIEINTSTS0CLR		0x0340
#define RP_LATCHED_MASK		(AER_RC_ERR_MSI | BW_MGT_MSI | LINK_AUTO_BW_MSI | \
				 PME_MSI)

/* Port Logic Registers 89 */
#define PRTLGC89		0x0b70

/* Port Logic Registers 90 */
#define PRTLGC90		0x0b74

/* PCIe Reset Control Register 1 */
#define PCIERSTCTRL1		0x0014
#define APP_HOLD_PHY_RST	BIT(16)
#define APP_LTSSM_ENABLE	BIT(0)

/* INTC address */
#define AXIINTCADDR		0x0a00

/* INTC control & mask */
#define AXIINTCCONT		0x0a04
#define INTC_EN			BIT(31)
#define INTC_MASK		GENMASK(11, 3)

/* PCIe Power Management Control */
#define PCIEPWRMNGCTRL		0x0070
#define APP_CLK_REQ_N		BIT(11)
#define APP_CLK_PM_EN		BIT(10)
#define APP_READY_ENTR_L23	BIT(6)
#define APP_REQ_ENTR_L1		BIT(5)

/* PCI Express capability */
#define EXPCAP(x)		(0x0070 + (x))

#define RCAR_NUM_SPEED_CHANGE_RETRIES	10
#define RCAR_MAX_LINK_SPEED		4

#define RCAR_GEN4_PCIE_EP_FUNC_DBI_OFFSET	0x1000
#define RCAR_GEN4_PCIE_EP_FUNC_DBI2_OFFSET	0x800

#define RCAR_GEN4_PCIE_FIRMWARE_NAME		"rcar_gen4_pcie.bin"
#define RCAR_GEN4_PCIE_FIRMWARE_BASE_ADDR	0xc000
MODULE_FIRMWARE(RCAR_GEN4_PCIE_FIRMWARE_NAME);

struct rcar_gen4_pcie;
struct rcar_gen4_pcie_drvdata {
	int (*init)(struct rcar_gen4_pcie *rcar);
	void (*deinit)(struct rcar_gen4_pcie *rcar);
	/* SoC-specific register setup, repeated after a power reset */
	void (*configure)(struct rcar_gen4_pcie *rcar);
	int (*ltssm_control)(struct rcar_gen4_pcie *rcar, bool enable);
	int (*speed_control)(struct rcar_gen4_pcie *rcar);
	enum dw_pcie_device_mode mode;
};

struct rcar_gen4_pcie {
	struct dw_pcie dw;
	void __iomem *base;
	void __iomem *phy_base;
	struct phy *phy;
	bool phy_powered;
	struct platform_device *pdev;
	struct reset_control *perst;
	const struct rcar_gen4_pcie_drvdata *drvdata;
	/* intreq_pcim_sub ("msi"): iMSI-RX, reset requests, Root Port PME/bandwidth */
	int msi_irq;
	struct work_struct link_down_work;
	/* Allow Root Port event handling after enumeration and until teardown. */
	bool rp_events_armed;
	/* Virtual Root Port INTx shared by the port services */
	struct irq_domain *rp_irq_domain;
	unsigned int rp_irq;
	bool rp_irq_enabled;
	/* intreq_pcim_lperr ("aer"): Root Port AER notifications, optional */
	int aer_irq;
	/*
	 * The controller needs reinitializing; the APP interrupt sources
	 * stay masked until a reset succeeds.
	 */
	bool reinit_pending;
	/* Protects APP interrupt enable registers and their software state. */
	raw_spinlock_t app_lock;
};
#define to_rcar_gen4_pcie(_dw)	container_of(_dw, struct rcar_gen4_pcie, dw)

/* Common */
static bool rcar_gen4_pcie_link_up(struct dw_pcie *dw)
{
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);
	u32 val, mask;

	val = readl(rcar->base + PCIEINTSTS0);
	mask = RDLH_LINK_UP | SMLH_LINK_UP;
	if ((val & mask) != mask)
		return false;

	/* The APP link-up events remain latched after the link goes down. */
	return dw_pcie_link_up_debug_check(dw);
}

/*
 * Manually initiate the speed change. Return 0 if change succeeded; otherwise
 * -ETIMEDOUT.
 */
static int rcar_gen4_pcie_speed_change(struct dw_pcie *dw)
{
	u32 val;
	int i;

	val = dw_pcie_readl_dbi(dw, LINK_WIDTH_SPEED_CTRL);
	val &= ~SPEED_CHANGE;
	dw_pcie_writel_dbi(dw, LINK_WIDTH_SPEED_CTRL, val);

	val = dw_pcie_readl_dbi(dw, LINK_WIDTH_SPEED_CTRL);
	val |= SPEED_CHANGE;
	dw_pcie_writel_dbi(dw, LINK_WIDTH_SPEED_CTRL, val);

	for (i = 0; i < RCAR_NUM_SPEED_CHANGE_RETRIES; i++) {
		val = dw_pcie_readl_dbi(dw, LINK_WIDTH_SPEED_CTRL);
		if (!(val & SPEED_CHANGE))
			return 0;
		usleep_range(10000, 11000);
	}

	return -ETIMEDOUT;
}

static int rcar_gen4_pcie_speed_control(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;
	int i, changes;

	/*
	 * Require direct speed change with retrying here if the max_link_speed
	 * is PCIe Gen2 or higher.
	 */
	changes = min_not_zero(dw->max_link_speed, RCAR_MAX_LINK_SPEED) - 1;

	/*
	 * Since dw_pcie_setup_rc() sets it once, PCIe Gen2 will be trained.
	 * So, this needs remaining times for up to PCIe Gen4 if RC mode.
	 */
	if (changes && rcar->drvdata->mode == DW_PCIE_RC_TYPE)
		changes--;

	for (i = 0; i < changes; i++) {
		/* It may not be connected in EP mode yet. So, break the loop */
		if (rcar_gen4_pcie_speed_change(dw))
			break;
	}

	return 0;
}

static int rcar_gen5_pcie_speed_control(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;
	u32 lnkcap = dw_pcie_readl_dbi(dw, EXPCAP(PCI_EXP_LNKCAP));
	u32 lnksta = dw_pcie_readw_dbi(dw, EXPCAP(PCI_EXP_LNKSTA));
	u32 val;

	if ((lnksta & PCI_EXP_LNKSTA_CLS) == (lnkcap & PCI_EXP_LNKCAP_SLS))
		return 0;

	/* Retrain link */
	val = dw_pcie_readw_dbi(dw, EXPCAP(PCI_EXP_LNKCTL));
	val |= PCI_EXP_LNKCTL_RL;
	dw_pcie_writew_dbi(dw, EXPCAP(PCI_EXP_LNKCTL), val);

	/* Wait for link retrain, 500ms must be enough for all link rates. */
	return read_poll_timeout(dw_pcie_readw_dbi, lnksta, !(lnksta & PCI_EXP_LNKSTA_LT),
				 1000, 5 * PCIE_RESET_CONFIG_WAIT_MS * USEC_PER_MSEC,
				 false, dw, EXPCAP(PCI_EXP_LNKSTA));
}

/*
 * Enable LTSSM of this controller and manually initiate the speed change.
 * Always return 0.
 */
static int rcar_gen4_pcie_start_link(struct dw_pcie *dw)
{
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);
	int ret;

	/* Clear link-up events from the previous start. */
	writel(RDLH_LINK_UP | SMLH_LINK_UP, rcar->base + PCIEINTSTS0CLR);

	if (rcar->drvdata->ltssm_control) {
		ret = rcar->drvdata->ltssm_control(rcar, true);
		if (ret)
			return ret;
	}

	return rcar->drvdata->speed_control(rcar);
}

static void rcar_gen4_pcie_stop_link(struct dw_pcie *dw)
{
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);

	if (rcar->drvdata->ltssm_control)
		rcar->drvdata->ltssm_control(rcar, false);
}

/* Clocks must be enabled and the Application/Local reset deasserted. */
static int rcar_gen4_pcie_reset(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;
	u32 val;
	int ret;

	if (!reset_control_status(dw->core_rsts[DW_PCIE_PWR_RST].rstc)) {
		reset_control_assert(dw->core_rsts[DW_PCIE_PWR_RST].rstc);
		/*
		 * R-Car V4H Reference Manual R19UH0186EJ0130 Rev.1.30 Apr.
		 * 21, 2025 page 585 Figure 9.3.2 Software Reset flow (B)
		 * indicates that for peripherals in HSC domain, after
		 * reset has been asserted by writing a matching reset bit
		 * into register SRCR, it is mandatory to wait 1ms.
		 */
		fsleep(1000);
	}

	val = readl(rcar->base + PCIEMSR0);
	if (rcar->drvdata->mode == DW_PCIE_RC_TYPE) {
		val |= DEVICE_TYPE_RC;
	} else if (rcar->drvdata->mode == DW_PCIE_EP_TYPE) {
		val |= DEVICE_TYPE_EP;
	} else {
		return -EINVAL;
	}

	if (dw->num_lanes < 4)
		val |= BIFUR_MOD_SET_ON;

	writel(val, rcar->base + PCIEMSR0);

	ret = reset_control_deassert(dw->core_rsts[DW_PCIE_PWR_RST].rstc);
	if (ret)
		return ret;

	/*
	 * Assure the reset is latched and the core is ready for DBI access.
	 * On R-Car V4H, the PCIe reset is asynchronous and does not take
	 * effect immediately, but needs a short time to complete. In case
	 * DBI access happens in that short time, that access generates an
	 * SError. To make sure that condition can never happen, read back the
	 * state of the reset, which should turn the asynchronous reset into
	 * synchronous one, and wait a little over 1ms to add additional
	 * safety margin.
	 */
	reset_control_status(dw->core_rsts[DW_PCIE_PWR_RST].rstc);
	fsleep(1000);

	return 0;
}

static int rcar_gen4_pcie_common_init(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;
	int ret;

	ret = clk_bulk_prepare_enable(DW_PCIE_NUM_CORE_CLKS, dw->core_clks);
	if (ret) {
		dev_err(dw->dev, "Enabling core clocks failed\n");
		return ret;
	}

	reset_control_deassert(dw->core_rsts[DW_PCIE_CORE_RST].rstc);

	ret = rcar_gen4_pcie_reset(rcar);
	if (ret)
		goto err_unprepare;

	return 0;

err_unprepare:
	reset_control_assert(dw->core_rsts[DW_PCIE_CORE_RST].rstc);
	clk_bulk_disable_unprepare(DW_PCIE_NUM_CORE_CLKS, dw->core_clks);

	return ret;
}

static void rcar_gen4_pcie_common_deinit(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;

	reset_control_assert(dw->core_rsts[DW_PCIE_PWR_RST].rstc);
	reset_control_assert(dw->core_rsts[DW_PCIE_CORE_RST].rstc);
	clk_bulk_disable_unprepare(DW_PCIE_NUM_CORE_CLKS, dw->core_clks);
}

/* Reset and restore registers while clocks and PHY remain initialized. */
static int rcar_gen4_pcie_common_reinit(struct rcar_gen4_pcie *rcar)
{
	int ret;

	ret = rcar_gen4_pcie_reset(rcar);
	if (ret)
		return ret;

	if (rcar->drvdata->configure)
		rcar->drvdata->configure(rcar);

	return 0;
}

static void rcar_gen4_v4h_v4m_pcie_configure(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;
	u32 val;

	/* R-Car V4H and V4M specific additional initialization. */
	val = dw_pcie_readl_dbi(dw, PORT_LANE_SKEW);
	val &= ~PORT_LANE_SKEW_INSERT_MASK;
	if (dw->num_lanes < 4)
		val |= BIT(6);
	dw_pcie_writel_dbi(dw, PORT_LANE_SKEW, val);

	val = readl(rcar->base + PCIEPWRMNGCTRL);
	val |= APP_CLK_REQ_N | APP_CLK_PM_EN;
	writel(val, rcar->base + PCIEPWRMNGCTRL);
}

static int rcar_gen4_v4h_v4m_pcie_init(struct rcar_gen4_pcie *rcar)
{
	int ret;

	ret = rcar_gen4_pcie_common_init(rcar);
	if (ret)
		return ret;

	rcar_gen4_v4h_v4m_pcie_configure(rcar);

	return 0;
}

static void rcar_gen5_pcie_deinit(struct rcar_gen4_pcie *rcar)
{
	phy_exit(rcar->phy);
	rcar_gen4_pcie_common_deinit(rcar);
}

static void rcar_gen5_pcie_configure(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie *dw = &rcar->dw;
	u32 val;

	dw_pcie_dbi_ro_wr_en(dw);

	val = dw_pcie_readl_dbi(dw, PORT_LANE_SKEW);
	val &= ~PORT_LANE_SKEW_INSERT_MASK;
	if (dw->num_lanes < 8)
		val |= BIT(6);
	dw_pcie_writel_dbi(dw, PORT_LANE_SKEW, val);

	val = dw_pcie_readl_dbi(dw, MSICAP0);
	FIELD_MODIFY(MSICAP0_MMESCAP_MASK, &val, 4);
	dw_pcie_writel_dbi(dw, MSICAP0, val);

	dw_pcie_dbi_ro_wr_dis(dw);

	val = readl(rcar->base + PCIEPWRMNGCTRL);
	val |= APP_CLK_REQ_N | APP_CLK_PM_EN |
	       APP_READY_ENTR_L23 | APP_REQ_ENTR_L1;
	writel(val, rcar->base + PCIEPWRMNGCTRL);
}

static int rcar_gen5_pcie_init(struct rcar_gen4_pcie *rcar)
{
	int ret;

	ret = rcar_gen4_pcie_common_init(rcar);
	if (ret)
		return ret;

	ret = phy_init(rcar->phy);
	if (ret) {
		rcar_gen4_pcie_common_deinit(rcar);
		return ret;
	}

	rcar_gen5_pcie_configure(rcar);

	return 0;
}

static int rcar_gen4_pcie_prepare(struct rcar_gen4_pcie *rcar)
{
	struct device *dev = rcar->dw.dev;
	int err;

	pm_runtime_enable(dev);
	err = pm_runtime_resume_and_get(dev);
	if (err < 0) {
		dev_err(dev, "Runtime resume failed\n");
		pm_runtime_disable(dev);
	}

	return err;
}

static void rcar_gen4_pcie_unprepare(struct rcar_gen4_pcie *rcar)
{
	struct device *dev = rcar->dw.dev;

	pm_runtime_put(dev);
	pm_runtime_disable(dev);
}

static int rcar_gen4_pcie_get_resources(struct rcar_gen4_pcie *rcar)
{
	struct device *dev = rcar->dw.dev;
	struct device_node *root_port;

	rcar->phy_base = devm_platform_ioremap_resource_byname(rcar->pdev, "phy");
	if (IS_ERR(rcar->phy_base)) {
		rcar->phy_base = NULL;
		rcar->phy = devm_phy_get(dev, NULL);
		if (IS_ERR(rcar->phy))
			return PTR_ERR(rcar->phy);
	}

	root_port = of_get_next_available_child(dev->of_node, NULL);
	if (root_port) {
		rcar->perst = of_reset_control_get_optional_exclusive(root_port, "perst");
		of_node_put(root_port);
		if (IS_ERR(rcar->perst))
			return dev_err_probe(dev, PTR_ERR(rcar->perst), "Failed to get PERST#\n");
	}

	/* Renesas-specific registers */
	rcar->base = devm_platform_ioremap_resource_byname(rcar->pdev, "app");
	if (IS_ERR(rcar->base))
		reset_control_put(rcar->perst);

	return PTR_ERR_OR_ZERO(rcar->base);
}

static const struct dw_pcie_ops dw_pcie_ops = {
	.start_link = rcar_gen4_pcie_start_link,
	.stop_link = rcar_gen4_pcie_stop_link,
	.link_up = rcar_gen4_pcie_link_up,
};

static struct rcar_gen4_pcie *rcar_gen4_pcie_alloc(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rcar_gen4_pcie *rcar;

	rcar = devm_kzalloc(dev, sizeof(*rcar), GFP_KERNEL);
	if (!rcar)
		return ERR_PTR(-ENOMEM);

	rcar->dw.ops = &dw_pcie_ops;
	rcar->dw.dev = dev;
	rcar->pdev = pdev;
	rcar->dw.edma.mf = EDMA_MF_EDMA_UNROLL;
	dw_pcie_cap_set(&rcar->dw, REQ_RES);
	platform_set_drvdata(pdev, rcar);

	return rcar;
}

static int rcar_gen4_pcie_host_msi_addr(struct dw_pcie_rp *pp, u32 *msi_addr)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	struct device *dev = dw->dev;
	struct resource res;
	u64 addr;
	int ret;

	/*
	 * Either the "msi-parent" or the "msi-map" phandle needs to exist
	 * to obtain the MSI node.
	 */
	struct device_node *msi_node __free(device_node) = NULL;
	of_msi_xlate(dev, &msi_node, 0);
	if (!msi_node)
		return -ENODEV;

	/* Check if "msi-parent" or the "msi-map" points to ARM GICv3 ITS. */
	if (!of_device_is_compatible(msi_node, "arm,gic-v3-its"))
		return dev_err_probe(dev, -ENODEV, "Compatible MSI controller not found\n");

	/* Derive GITS_TRANSLATER address from GICv3 */
	ret = of_address_to_resource(msi_node, 0, &res);
	if (ret < 0)
		return dev_err_probe(dev, ret, "MSI controller resources not obtained\n");

	addr = res.start + GITS_TRANSLATER;
	if (addr >= SZ_4G)
		return dev_err_probe(dev, -EINVAL, "MSI controller address above 32bit range\n");

	*msi_addr = addr;
	return 0;
}

static void rcar_gen4_pcie_app_irq_sync_locked(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie_rp *pp = &rcar->dw.pp;
	bool rp_events = rcar->rp_events_armed && !rcar->reinit_pending;
	u32 val;

	lockdep_assert_held(&rcar->app_lock);

	val = readl(rcar->base + PCIEINTSTS0EN);
	val &= ~(MSI_CTRL_INT | RP_AER_MASK | RP_SUB_MASK);
	/*
	 * Note that rcar->rp_events_armed is not checked here because device
	 * removal may still need iMSI-RX interrupts after Root Port events have
	 * been disarmed.
	 */
	if (!rcar->reinit_pending && pp->use_imsi_rx && pci_msi_enabled())
		val |= MSI_CTRL_INT;
	if (rp_events && rcar->rp_irq_enabled && rcar->aer_irq > 0)
		val |= RP_AER_MASK;
	if (rp_events && rcar->rp_irq_enabled)
		val |= RP_SUB_MASK;
	writel(val, rcar->base + PCIEINTSTS0EN);

	val = readl(rcar->base + PCIERSTSTSEN);
	if (rp_events) {
		/*
		 * Clear latches recorded while the sources were masked, so
		 * stale requests do not fire as soon as they are re-enabled.
		 */
		if (!(val & LINK_DOWN_RESET_MASK))
			writel(LINK_DOWN_RESET_MASK, rcar->base + PCIERSTSTSCLR);
		val |= LINK_DOWN_RESET_MASK;
	} else {
		val &= ~LINK_DOWN_RESET_MASK;
	}
	writel(val, rcar->base + PCIERSTSTSEN);
}

static void rcar_gen4_pcie_app_irq_sync(struct rcar_gen4_pcie *rcar)
{
	guard(raw_spinlock_irqsave)(&rcar->app_lock);

	rcar_gen4_pcie_app_irq_sync_locked(rcar);
}

static int rcar_gen4_pcie_host_msi_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);
	u32 val;
	int ret;

	/* Make sure MSICAP0 MSIE is configured. */
	val = dw_pcie_readl_dbi(dw, MSICAP0);
	if (pci_msi_enabled())
		val |= MSICAP0_MSIE;
	else
		val &= ~MSICAP0_MSIE;
	dw_pcie_writel_dbi(dw, MSICAP0, val);

	if (!pci_msi_enabled() || pp->use_imsi_rx) {
		/* Clear AXIINTC mapping. */
		writel(0, rcar->base + AXIINTCADDR);
		writel(0, rcar->base + AXIINTCCONT);
	} else {
		ret = rcar_gen4_pcie_host_msi_addr(pp, &val);
		if (ret)
			goto err;

		/* Point AXIINTC to GIC ITS and enable. */
		writel(val, rcar->base + AXIINTCADDR);
		writel(INTC_EN | INTC_MASK, rcar->base + AXIINTCCONT);
	}

	/* Configure MSI interrupt signal */
	rcar_gen4_pcie_app_irq_sync(rcar);

	return 0;

err:
	/* Deconfigure MSICAP0 MSIE. */
	val = dw_pcie_readl_dbi(dw, MSICAP0);
	val &= ~MSICAP0_MSIE;
	dw_pcie_writel_dbi(dw, MSICAP0, val);

	/* Clear AXIINTC mapping. */
	writel(0, rcar->base + AXIINTCADDR);
	writel(0, rcar->base + AXIINTCCONT);

	/* Deconfigure MSI interrupt signal */
	scoped_guard(raw_spinlock_irqsave, &rcar->app_lock) {
		val = readl(rcar->base + PCIEINTSTS0EN);
		val &= ~MSI_CTRL_INT;
		writel(val, rcar->base + PCIEINTSTS0EN);
	}

	return ret;
}

/*
 * Consume a latched reset request and start recovery. Returns true if DBI
 * must be left alone: a request was just consumed or recovery is pending.
 */
static bool rcar_gen4_pcie_handle_link_down(struct rcar_gen4_pcie *rcar)
{
	u32 status;

	guard(raw_spinlock_irqsave)(&rcar->app_lock);

	status = readl(rcar->base + PCIERSTSTS) &
		 readl(rcar->base + PCIERSTSTSEN) & LINK_DOWN_RESET_MASK;
	if (status) {
		/* The sources are only enabled while armed with no reinit pending. */
		rcar->reinit_pending = true;
		rcar_gen4_pcie_app_irq_sync_locked(rcar);
		writel(status, rcar->base + PCIERSTSTSCLR);
		/* Keep recovery outside device suspend/resume. */
		queue_work(system_freezable_wq, &rcar->link_down_work);
	}

	return rcar->reinit_pending;
}

static void rcar_gen4_pcie_rp_irq_dispatch(struct rcar_gen4_pcie *rcar)
{
	/* Recheck reset requests after the parent's status read. */
	if (rcar_gen4_pcie_handle_link_down(rcar))
		return;

	generic_handle_domain_irq(rcar->rp_irq_domain, 0);
}

static void rcar_gen4_pcie_link_down_work(struct work_struct *work)
{
	struct rcar_gen4_pcie *rcar =
		container_of(work, struct rcar_gen4_pcie, link_down_work);
	struct pci_host_bridge *bridge = rcar->dw.pp.bridge;
	struct pci_dev *port;

	/* Serialize the absence check and controller reset against rescans. */
	pci_lock_rescan_remove();
	port = pci_get_slot(bridge->bus, PCI_DEVFN(0, 0));
	if (!port)
		bridge->reset_root_port(bridge, NULL);
	pci_unlock_rescan_remove();

	if (port) {
		pci_host_handle_link_down(port);
		pci_dev_put(port);
	}
}

/*
 * intreq_pcim_sub carries the iMSI-RX interrupt along with other controller
 * notifications, so the driver owns it instead of the DesignWare core (see
 * pp->msi_irq[0]) and demultiplexes the MSIs itself.
 */
static irqreturn_t rcar_gen4_pcie_msi_irq_handler(int irq, void *data)
{
	struct rcar_gen4_pcie *rcar = data;
	u32 status;

	/* Check reset requests before MSI handling, which accesses DBI. */
	if (rcar_gen4_pcie_handle_link_down(rcar))
		return IRQ_HANDLED;

	status = readl(rcar->base + PCIEINTSTS0) &
		 readl(rcar->base + PCIEINTSTS0EN);
	if (status & MSI_CTRL_INT)
		dw_handle_msi_irq(&rcar->dw.pp);
	if (status & RP_SUB_MASK)
		rcar_gen4_pcie_rp_irq_dispatch(rcar);

	if (status & (MSI_CTRL_INT | RP_SUB_MASK))
		return IRQ_HANDLED;

	return IRQ_NONE;
}

static int rcar_gen4_pcie_msi_irq_init(struct rcar_gen4_pcie *rcar)
{
	struct device *dev = rcar->dw.dev;
	int irq, ret;

	irq = platform_get_irq_byname(rcar->pdev, "msi");
	if (irq < 0)
		return irq;

	/*
	 * Child IRQ flow handlers require local IRQs to be disabled. Keep this
	 * handler in hard IRQ context on PREEMPT_RT.
	 *
	 * Keep the IRQ registered for the lifetime of the driver. .init()
	 * enables it once the controller is set up, and .deinit() disables it
	 * before the controller is powered down.
	 */
	ret = devm_request_irq(dev, irq, rcar_gen4_pcie_msi_irq_handler,
			       IRQF_NO_THREAD | IRQF_NO_AUTOEN, dev_name(dev),
			       rcar);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request \"msi\" IRQ\n");

	rcar->msi_irq = irq;

	return 0;
}

/* Keep link-down recovery out of initial PCI enumeration. */
static void rcar_gen4_pcie_rp_events_arm(struct dw_pcie_rp *pp)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);

	guard(raw_spinlock_irqsave)(&rcar->app_lock);
	rcar->rp_events_armed = true;
	rcar_gen4_pcie_app_irq_sync_locked(rcar);
}

static void rcar_gen4_pcie_rp_events_disarm(struct rcar_gen4_pcie *rcar)
{
	scoped_guard(raw_spinlock_irqsave, &rcar->app_lock) {
		rcar->rp_events_armed = false;
		rcar_gen4_pcie_app_irq_sync_locked(rcar);
	}

	/* Handlers queue the work under app_lock, so none can follow this. */
	cancel_work_sync(&rcar->link_down_work);
}

static void rcar_gen4_pcie_rp_irq_mask(struct irq_data *d)
{
	struct rcar_gen4_pcie *rcar = irq_data_get_irq_chip_data(d);

	guard(raw_spinlock_irqsave)(&rcar->app_lock);
	rcar->rp_irq_enabled = false;
	rcar_gen4_pcie_app_irq_sync_locked(rcar);
}

static void rcar_gen4_pcie_rp_irq_unmask(struct irq_data *d)
{
	struct rcar_gen4_pcie *rcar = irq_data_get_irq_chip_data(d);

	guard(raw_spinlock_irqsave)(&rcar->app_lock);
	rcar->rp_irq_enabled = true;
	rcar_gen4_pcie_app_irq_sync_locked(rcar);
}

static void rcar_gen4_pcie_rp_irq_ack(struct irq_data *d)
{
	struct rcar_gen4_pcie *rcar = irq_data_get_irq_chip_data(d);

	/*
	 * handle_level_irq() may skip the handlers after calling irq_ack().
	 * Keep notifications latched if the IRQ is disabled or in progress,
	 * so they raise a parent IRQ again after unmasking. The descriptor
	 * lock serializes this check with IRQD_IRQ_INPROGRESS.
	 */
	if (irqd_irq_disabled(d) || irqd_irq_inprogress(d))
		return;

	/* Clear APP latches before the service clears Root Error Status. */
	writel(RP_LATCHED_MASK, rcar->base + PCIEINTSTS0CLR);
}

static const struct irq_chip rcar_gen4_pcie_rp_irq_chip = {
	.name = "rcar-gen4-rp",
	.irq_mask = rcar_gen4_pcie_rp_irq_mask,
	.irq_unmask = rcar_gen4_pcie_rp_irq_unmask,
	.irq_ack = rcar_gen4_pcie_rp_irq_ack,
};

static int rcar_gen4_pcie_rp_irq_map(struct irq_domain *domain,
				     unsigned int irq, irq_hw_number_t hwirq)
{
	irq_set_chip_and_handler(irq, &rcar_gen4_pcie_rp_irq_chip,
				 handle_level_irq);
	irq_set_chip_data(irq, domain->host_data);
	irq_set_status_flags(irq, IRQ_LEVEL);
	irq_set_noprobe(irq);

	return 0;
}

static const struct irq_domain_ops rcar_gen4_pcie_rp_irq_domain_ops = {
	.map = rcar_gen4_pcie_rp_irq_map,
};

static irqreturn_t rcar_gen4_pcie_aer_irq_handler(int irq, void *data)
{
	struct rcar_gen4_pcie *rcar = data;
	u32 status;

	/* The line also fires on link down; reset requests come first. */
	if (rcar_gen4_pcie_handle_link_down(rcar))
		return IRQ_HANDLED;

	status = readl(rcar->base + PCIEINTSTS0) &
		 readl(rcar->base + PCIEINTSTS0EN);
	if (!(status & RP_AER_MASK))
		return IRQ_NONE;

	rcar_gen4_pcie_rp_irq_dispatch(rcar);

	return IRQ_HANDLED;
}

static int rcar_gen4_pcie_map_irq(const struct pci_dev *dev, u8 slot, u8 pin)
{
	struct pci_host_bridge *bridge = pci_find_host_bridge(dev->bus);
	struct rcar_gen4_pcie *rcar = dev_get_drvdata(bridge->dev.parent);

	/* Downstream devices use standard OF INTx mapping */
	if (!pci_is_root_bus(dev->bus))
		return of_irq_parse_and_map_pci(dev, slot, pin);

	/* Root Port uses the virtual IRQ (always INTA) */
	return rcar->rp_irq;
}

static int rcar_gen4_pcie_rp_irq_init(struct rcar_gen4_pcie *rcar)
{
	struct device *dev = rcar->dw.dev;
	struct fwnode_handle *fwnode;
	int irq, ret;

	irq = platform_get_irq_byname_optional(rcar->pdev, "aer");
	if (irq == -ENXIO)
		irq = 0;	/* old DT: Root Port AER stays unavailable */
	else if (irq < 0)
		return dev_err_probe(dev, irq, "Failed to get AER IRQ\n");

	fwnode = irq_domain_alloc_named_fwnode(dev_name(dev));
	if (!fwnode)
		return -ENOMEM;

	rcar->rp_irq_domain = irq_domain_create_linear(fwnode, 1,
						       &rcar_gen4_pcie_rp_irq_domain_ops,
						       rcar);
	if (!rcar->rp_irq_domain) {
		ret = -ENOMEM;
		goto err_free_fwnode;
	}

	rcar->rp_irq = irq_create_mapping(rcar->rp_irq_domain, 0);
	if (!rcar->rp_irq) {
		ret = -ENOMEM;
		goto err_remove_domain;
	}

	if (irq) {
		/*
		 * Dispatch the child IRQ in hard IRQ context, including on
		 * PREEMPT_RT. Enable it together with the "msi" parent IRQ.
		 */
		ret = devm_request_irq(dev, irq, rcar_gen4_pcie_aer_irq_handler,
				       IRQF_NO_THREAD | IRQF_NO_AUTOEN,
				       "rcar-gen4-pcie-aer", rcar);
		if (ret) {
			dev_err_probe(dev, ret, "Failed to request AER IRQ\n");
			goto err_dispose_mapping;
		}
		rcar->aer_irq = irq;
	}

	return 0;

err_dispose_mapping:
	irq_dispose_mapping(rcar->rp_irq);
err_remove_domain:
	irq_domain_remove(rcar->rp_irq_domain);
err_free_fwnode:
	irq_domain_free_fwnode(fwnode);

	return ret;
}

static void rcar_gen4_pcie_rp_irq_deinit(struct rcar_gen4_pcie *rcar)
{
	struct fwnode_handle *fwnode = rcar->rp_irq_domain->fwnode;

	irq_dispose_mapping(rcar->rp_irq);
	irq_domain_remove(rcar->rp_irq_domain);
	irq_domain_free_fwnode(fwnode);
}

static int rcar_gen4_pcie_enable_device(struct pci_host_bridge *bridge,
					struct pci_dev *dev)
{
	/*
	 * R-Car Gen4 PCIe controller has a hardware limitation of 256 Bytes
	 * Max_Payload_Size (MPS). PCIe specification indicates that the MPS
	 * must not exceed minimum MPS of any element along the packet path.
	 * The controller reports Max_Payload_Size_Supported (MPSS) 256 Bytes
	 * for header type 0 and 128 Bytes for header type 1. The PCIe core
	 * will not allow MPS to be set higher than MPSS; warn here in case
	 * something went very wrong in the core.
	 *
	 * For details, refer to chapter "104.1.1 Features" in either of:
	 * R-Car S4 R19UH0161EJ0140 Rev.1.40 Jul. 31, 2026 or
	 * R-Car V4H R19UH0186EJ0140 Rev.1.40 Aug. 7, 2026 or
	 * R-Car V4M R19UH0217EJ0110 Rev.1.10 Jun. 30, 2026.
	 */
	WARN_ON(pcie_get_mps(dev) > 256);

	/*
	 * R-Car Gen4 Reference Manual, chapter 104.4.8 Usage notes for
	 * MRRS (Max Read Request Size) states:
	 *
	 *   Please set "Max Read Request Size" to 128 bytes or 256 bytes.
	 *   If "Max Read Request Size" is set to anything other than the
	 *   above, the transferred data will not match the expected value.
	 *
	 * This limitation also seems to apply to devices issuing MRd TLPs.
	 * This limitation can be triggered by using non-HMB NVMe SSD with
	 * Max_Read_Request_Size 512 Bytes, for example Crucial P5 Plus.
	 * Any write into the SSD (MRd TLP issued by the SSD) longer than
	 * 256 Bytes wraps around at 256 Byte boundary, and the same data
	 * are written into the SSD starting at offset 0 and at 256 Bytes.
	 *
	 * Limit Max_Read_Request_Size to at most 256 Bytes for each
	 * device connected to this PCIe controller to avoid this behavior.
	 *
	 * For details, refer to aforementioned chapter in either of:
	 * R-Car S4 R19UH0161EJ0140 Rev.1.40 Jul. 31, 2026 or
	 * R-Car V4H R19UH0186EJ0140 Rev.1.40 Aug. 7, 2026 or
	 * R-Car V4M R19UH0217EJ0110 Rev.1.10 Jun. 30, 2026.
	 */
	bridge->no_inc_mrrs = 1;
	if (pcie_get_readrq(dev) > 256) {
		pci_info(dev, "Limiting MRRS to 256 bytes\n");
		pcie_set_readrq(dev, 256);
	}

	return 0;
}

static void rcar_gen4_pcie_host_perst_assert(struct dw_pcie_rp *pp, bool assert)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);

	if (dw->pe_rst) {
		gpiod_set_value_cansleep(dw->pe_rst, assert);
	} else {
		if (assert)
			reset_control_assert(rcar->perst);
		else
			reset_control_deassert(rcar->perst);
	}
}

/* Host mode */
static int rcar_gen4_pcie_host_setup(struct dw_pcie_rp *pp)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	int ret;

	/*
	 * According to the section 3.5.7.2 "RC Mode" in DWC PCIe Dual Mode
	 * Rev.5.20a and 3.5.6.1 "RC mode" in DWC PCIe RC databook v5.20a, we
	 * should disable two BARs to avoid unnecessary memory assignment
	 * during device enumeration.
	 */
	dw_pcie_writel_dbi2(dw, PCI_BASE_ADDRESS_0, 0x0);
	dw_pcie_writel_dbi2(dw, PCI_BASE_ADDRESS_1, 0x0);

	ret = rcar_gen4_pcie_host_msi_init(pp);
	if (ret)
		return ret;

	/*
	 * Root Port MSIs are not delivered. Hide the MSI/MSI-X capabilities
	 * so port services use the virtual INTx IRQ.
	 */
	dw_pcie_remove_capability(dw, PCI_CAP_ID_MSI);
	dw_pcie_remove_capability(dw, PCI_CAP_ID_MSIX);

	msleep(PCIE_T_PVPERL_MS);	/* pe_rst requires 100msec delay */
	rcar_gen4_pcie_host_perst_assert(pp, false);

	return 0;
}

static void rcar_gen4_pcie_quiesce_irqs(struct rcar_gen4_pcie *rcar)
{
	scoped_guard(raw_spinlock_irqsave, &rcar->app_lock) {
		rcar->reinit_pending = true;
		rcar_gen4_pcie_app_irq_sync_locked(rcar);
	}

	/* The MSI status lives in DBI; keep the handler away during the reset. */
	disable_irq(rcar->msi_irq);
	if (rcar->aer_irq > 0)
		disable_irq(rcar->aer_irq);
}

static void rcar_gen4_pcie_resume_irqs(struct rcar_gen4_pcie *rcar,
				       bool recovered)
{
	scoped_guard(raw_spinlock_irqsave, &rcar->app_lock) {
		rcar->reinit_pending = !recovered;
		rcar_gen4_pcie_app_irq_sync_locked(rcar);
	}

	if (rcar->aer_irq > 0)
		enable_irq(rcar->aer_irq);
	enable_irq(rcar->msi_irq);
}

/*
 * R-Car Gen4 SoC PCIe controllers and R-Car Gen5 SoC PCIe4 controller have
 * a single Root Port per instance, so the 'pci_dev' is ignored and the whole
 * controller is reset. The PCI core serializes the callers through its
 * device locks.
 */
static int rcar_gen4_pcie_reset_root_port(struct pci_host_bridge *bridge,
					  struct pci_dev *pdev)
{
	struct rcar_gen4_pcie *rcar = dev_get_drvdata(bridge->dev.parent);
	struct dw_pcie *dw = &rcar->dw;
	struct dw_pcie_rp *pp = &dw->pp;
	struct device *dev = dw->dev;
	int ret;

	/* A failed resume may have left the controller powered down. */
	if (dw->suspended)
		return -EBUSY;

	rcar_gen4_pcie_quiesce_irqs(rcar);

	dw_pcie_stop_link(dw);

	rcar_gen4_pcie_host_perst_assert(pp, true);

	ret = rcar_gen4_pcie_common_reinit(rcar);
	if (ret)
		goto out;

	ret = rcar_gen4_pcie_host_setup(pp);
	if (ret)
		goto out;

	ret = dw_pcie_setup_rc(pp);
	if (ret)
		goto out;

	ret = dw_pcie_start_link(dw);
	if (ret)
		goto out;

	/* Ignore errors, the link may come up later */
	dw_pcie_wait_for_link(dw);
	dev_dbg(dev, "Root Port reset completed\n");

out:
	rcar_gen4_pcie_resume_irqs(rcar, !ret);
	if (ret)
		dev_err(dev, "Root Port reset failed (%d); interrupts stay masked until a reset succeeds\n",
			ret);

	return ret;
}

static int rcar_gen4_pcie_host_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);
	int ret;

	if (pp->bridge) {
		pp->bridge->enable_device = rcar_gen4_pcie_enable_device;
		pp->bridge->reset_root_port = rcar_gen4_pcie_reset_root_port;
		/* Route Root Port INTx to the virtual IRQ. */
		pp->bridge->map_irq = rcar_gen4_pcie_map_irq;
	}

	rcar_gen4_pcie_host_perst_assert(pp, true);

	ret = rcar->drvdata->init(rcar);
	if (ret)
		return ret;

	ret = rcar_gen4_pcie_host_setup(pp);
	if (ret)
		goto err;

	/*
	 * Undo IRQF_NO_AUTOEN at probe, or the disable in .deinit() on resume.
	 * The iMSI-RX interrupts stay disabled until dw_pcie_setup_rc(), so the
	 * handler cannot run before the MSI domain exists.
	 */
	rcar_gen4_pcie_resume_irqs(rcar, true);

	return 0;

err:
	rcar->drvdata->deinit(rcar);
	return ret;
}

static void rcar_gen4_pcie_host_deinit(struct dw_pcie_rp *pp)
{
	struct dw_pcie *dw = to_dw_pcie_from_pp(pp);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);

	/* Re-arm Root Port events in .post_init, after link setup. */
	rcar_gen4_pcie_rp_events_disarm(rcar);

	/* Stop the handler before asserting reset and disabling the clocks. */
	rcar_gen4_pcie_quiesce_irqs(rcar);

	rcar_gen4_pcie_host_perst_assert(pp, true);
	rcar->drvdata->deinit(rcar);
}

static const struct dw_pcie_host_ops rcar_gen4_pcie_host_ops = {
	.init = rcar_gen4_pcie_host_init,
	.deinit = rcar_gen4_pcie_host_deinit,
	.post_init = rcar_gen4_pcie_rp_events_arm,
};

static int rcar_gen4_add_dw_pcie_rp(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie_rp *pp = &rcar->dw.pp;
	int ret;

	if (!IS_ENABLED(CONFIG_PCIE_RCAR_GEN4_HOST))
		return -ENODEV;

	raw_spin_lock_init(&rcar->app_lock);
	INIT_WORK(&rcar->link_down_work, rcar_gen4_pcie_link_down_work);

	ret = rcar_gen4_pcie_rp_irq_init(rcar);
	if (ret)
		return ret;

	ret = rcar_gen4_pcie_msi_irq_init(rcar);
	if (ret)
		goto err_rp_irq_deinit;

	pp->num_vectors = MAX_MSI_IRQS;
	/* Reserve an iATU window for the generic PME_Turn_Off implementation. */
	pp->use_atu_msg = true;
	/*
	 * intreq_pcim_sub ("msi") is shared with other controller
	 * notifications: the driver requests it itself and demultiplexes the
	 * iMSI-RX MSIs from its own handler.
	 */
	pp->msi_irq[0] = -ENODEV;
	pp->ops = &rcar_gen4_pcie_host_ops;

	ret = dw_pcie_host_init(pp);
	if (ret)
		goto err_rp_irq_deinit;

	return 0;

err_rp_irq_deinit:
	rcar_gen4_pcie_rp_irq_deinit(rcar);
	return ret;
}

static void rcar_gen4_remove_dw_pcie_rp(struct rcar_gen4_pcie *rcar)
{
	/* Cancel recovery work before removing the PCI bus */
	rcar_gen4_pcie_rp_events_disarm(rcar);
	dw_pcie_host_deinit(&rcar->dw.pp);
	rcar_gen4_pcie_rp_irq_deinit(rcar);
}

/* Endpoint mode */
static int rcar_gen4_pcie_ep_pre_init(struct dw_pcie_ep *ep)
{
	struct dw_pcie *dw = to_dw_pcie_from_ep(ep);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);
	int ret;

	writel(0, rcar->base + PCIEDMAINTSTSEN);

	ret = rcar->drvdata->init(rcar);
	if (ret)
		return ret;

	writel(PCIEDMAINTSTSEN_INIT, rcar->base + PCIEDMAINTSTSEN);

	return 0;
}

static void rcar_gen4_pcie_ep_post_deinit(struct dw_pcie_ep *ep)
{
	struct dw_pcie *dw = to_dw_pcie_from_ep(ep);
	struct rcar_gen4_pcie *rcar = to_rcar_gen4_pcie(dw);

	writel(0, rcar->base + PCIEDMAINTSTSEN);
	rcar->drvdata->deinit(rcar);
}

static int rcar_gen4_pcie_ep_raise_irq(struct dw_pcie_ep *ep, u8 func_no,
				       unsigned int type, u16 interrupt_num)
{
	struct dw_pcie *dw = to_dw_pcie_from_ep(ep);

	switch (type) {
	case PCI_IRQ_INTX:
		return dw_pcie_ep_raise_intx_irq(ep, func_no);
	case PCI_IRQ_MSI:
		return dw_pcie_ep_raise_msi_irq(ep, func_no, interrupt_num);
	default:
		dev_err(dw->dev, "Unknown IRQ type\n");
		return -EINVAL;
	}

	return 0;
}

static const struct pci_epc_features rcar_gen4_pcie_epc_features = {
	DWC_EPC_COMMON_FEATURES,
	.msi_capable = true,
	.bar[BAR_0] = { .type = BAR_RESIZABLE, },
	.bar[BAR_1] = { .type = BAR_DISABLED, },
	.bar[BAR_2] = { .type = BAR_RESIZABLE, },
	.bar[BAR_3] = { .type = BAR_DISABLED, },
	.bar[BAR_4] = { .type = BAR_FIXED, .fixed_size = 256 },
	.bar[BAR_5] = { .type = BAR_DISABLED, },
	.align = SZ_4K,
};

static const struct pci_epc_features*
rcar_gen4_pcie_ep_get_features(struct dw_pcie_ep *ep)
{
	return &rcar_gen4_pcie_epc_features;
}

static unsigned int rcar_gen4_pcie_ep_get_dbi_offset(struct dw_pcie_ep *ep,
						       u8 func_no)
{
	return func_no * RCAR_GEN4_PCIE_EP_FUNC_DBI_OFFSET;
}

static unsigned int rcar_gen4_pcie_ep_get_dbi2_offset(struct dw_pcie_ep *ep,
						      u8 func_no)
{
	return func_no * RCAR_GEN4_PCIE_EP_FUNC_DBI2_OFFSET;
}

static const struct dw_pcie_ep_ops pcie_ep_ops = {
	.pre_init = rcar_gen4_pcie_ep_pre_init,
	.post_deinit = rcar_gen4_pcie_ep_post_deinit,
	.raise_irq = rcar_gen4_pcie_ep_raise_irq,
	.get_features = rcar_gen4_pcie_ep_get_features,
	.get_dbi_offset = rcar_gen4_pcie_ep_get_dbi_offset,
	.get_dbi2_offset = rcar_gen4_pcie_ep_get_dbi2_offset,
};

static int rcar_gen4_add_dw_pcie_ep(struct rcar_gen4_pcie *rcar)
{
	struct dw_pcie_ep *ep = &rcar->dw.ep;
	struct device *dev = rcar->dw.dev;
	int ret;

	if (!IS_ENABLED(CONFIG_PCIE_RCAR_GEN4_EP))
		return -ENODEV;

	ep->ops = &pcie_ep_ops;

	ret = dw_pcie_ep_init(ep);
	if (ret)
		return ret;

	ret = dw_pcie_ep_init_registers(ep);
	if (ret) {
		dev_err(dev, "Failed to initialize DWC endpoint registers\n");
		dw_pcie_ep_deinit(ep);
	}

	pci_epc_init_notify(ep->epc);

	return ret;
}

static void rcar_gen4_remove_dw_pcie_ep(struct rcar_gen4_pcie *rcar)
{
	dw_pcie_ep_deinit(&rcar->dw.ep);
}

/* Common */
static int rcar_gen4_add_dw_pcie(struct rcar_gen4_pcie *rcar)
{
	rcar->drvdata = of_device_get_match_data(&rcar->pdev->dev);
	if (!rcar->drvdata)
		return -EINVAL;

	switch (rcar->drvdata->mode) {
	case DW_PCIE_RC_TYPE:
		return rcar_gen4_add_dw_pcie_rp(rcar);
	case DW_PCIE_EP_TYPE:
		return rcar_gen4_add_dw_pcie_ep(rcar);
	default:
		return -EINVAL;
	}
}

static int rcar_gen4_pcie_probe(struct platform_device *pdev)
{
	struct rcar_gen4_pcie *rcar;
	int err;

	rcar = rcar_gen4_pcie_alloc(pdev);
	if (IS_ERR(rcar))
		return PTR_ERR(rcar);

	err = rcar_gen4_pcie_get_resources(rcar);
	if (err)
		return err;

	err = rcar_gen4_pcie_prepare(rcar);
	if (err)
		goto err_prepare;

	err = rcar_gen4_add_dw_pcie(rcar);
	if (err)
		goto err_unprepare;

	return 0;

err_unprepare:
	rcar_gen4_pcie_unprepare(rcar);

err_prepare:
	reset_control_put(rcar->perst);

	return err;
}

static void rcar_gen4_remove_dw_pcie(struct rcar_gen4_pcie *rcar)
{
	switch (rcar->drvdata->mode) {
	case DW_PCIE_RC_TYPE:
		rcar_gen4_remove_dw_pcie_rp(rcar);
		break;
	case DW_PCIE_EP_TYPE:
		rcar_gen4_remove_dw_pcie_ep(rcar);
		break;
	default:
		break;
	}
}

static void rcar_gen4_pcie_remove(struct platform_device *pdev)
{
	struct rcar_gen4_pcie *rcar = platform_get_drvdata(pdev);

	rcar_gen4_remove_dw_pcie(rcar);
	rcar_gen4_pcie_unprepare(rcar);
	reset_control_put(rcar->perst);
}

static int r8a779f0_pcie_ltssm_control(struct rcar_gen4_pcie *rcar, bool enable)
{
	u32 val;

	val = readl(rcar->base + PCIERSTCTRL1);
	if (enable) {
		val |= APP_LTSSM_ENABLE;
		val &= ~APP_HOLD_PHY_RST;
	} else {
		/*
		 * Since the datasheet of R-Car doesn't mention how to assert
		 * the APP_HOLD_PHY_RST, don't assert it again. Otherwise,
		 * hang-up issue happened in the dw_edma_core_off() when
		 * the controller didn't detect a PCI device.
		 */
		val &= ~APP_LTSSM_ENABLE;
	}
	writel(val, rcar->base + PCIERSTCTRL1);

	return 0;
}

static int rcar_gen5_pcie_ltssm_control(struct rcar_gen4_pcie *rcar, bool enable)
{
	u32 val;

	val = readl(rcar->base + PCIERSTCTRL1);
	if (enable) {
		val |= APP_LTSSM_ENABLE;
		val &= ~APP_HOLD_PHY_RST;
	} else {
		val &= ~APP_LTSSM_ENABLE;
		val |= APP_HOLD_PHY_RST;
	}
	writel(val, rcar->base + PCIERSTCTRL1);

	/* A reset retry may find the PHY already powered off. */
	if (enable == rcar->phy_powered)
		return 0;

	if (enable)
		phy_power_on(rcar->phy);
	else
		phy_power_off(rcar->phy);

	rcar->phy_powered = enable;

	return 0;
}

static void rcar_gen4_pcie_phy_reg_update_bits(struct rcar_gen4_pcie *rcar,
					       u32 offset, u32 mask, u32 val)
{
	u32 tmp;

	tmp = readl(rcar->phy_base + offset);
	tmp &= ~mask;
	tmp |= val;
	writel(tmp, rcar->phy_base + offset);
}

/*
 * SoC datasheet suggests checking port logic register bits during firmware
 * write. If read returns non-zero value, then this function returns -EAGAIN
 * indicating that the write needs to be done again. If read returns zero,
 * then return 0 to indicate success.
 */
static int rcar_gen4_pcie_reg_test_bit(struct rcar_gen4_pcie *rcar,
				       u32 offset, u32 mask)
{
	struct dw_pcie *dw = &rcar->dw;

	if (dw_pcie_readl_dbi(dw, offset) & mask)
		return -EAGAIN;

	return 0;
}

static int rcar_gen4_pcie_download_phy_firmware(struct rcar_gen4_pcie *rcar)
{
	/* The check_addr values are magical numbers in the datasheet */
	static const u32 check_addr[] = {
		0x00101018,
		0x00101118,
		0x00101021,
		0x00101121,
	};
	struct dw_pcie *dw = &rcar->dw;
	const struct firmware *fw;
	unsigned int i, timeout;
	u32 data;
	int ret;

	ret = request_firmware(&fw, RCAR_GEN4_PCIE_FIRMWARE_NAME, dw->dev);
	if (ret) {
		dev_err(dw->dev, "Failed to load firmware (%s): %d\n",
			RCAR_GEN4_PCIE_FIRMWARE_NAME, ret);
		return ret;
	}

	for (i = 0; i < (fw->size / 2); i++) {
		data = fw->data[(i * 2) + 1] << 8 | fw->data[i * 2];
		timeout = 100;
		do {
			dw_pcie_writel_dbi(dw, PRTLGC89, RCAR_GEN4_PCIE_FIRMWARE_BASE_ADDR + i);
			dw_pcie_writel_dbi(dw, PRTLGC90, data);
			if (!rcar_gen4_pcie_reg_test_bit(rcar, PRTLGC89, BIT(30)))
				break;
			if (!(--timeout)) {
				ret = -ETIMEDOUT;
				goto exit;
			}
			usleep_range(100, 200);
		} while (1);
	}

	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x0f8, BIT(17), BIT(17));

	for (i = 0; i < ARRAY_SIZE(check_addr); i++) {
		timeout = 100;
		do {
			dw_pcie_writel_dbi(dw, PRTLGC89, check_addr[i]);
			ret = rcar_gen4_pcie_reg_test_bit(rcar, PRTLGC89, BIT(30));
			ret |= rcar_gen4_pcie_reg_test_bit(rcar, PRTLGC90, BIT(0));
			if (!ret)
				break;
			if (!(--timeout)) {
				ret = -ETIMEDOUT;
				goto exit;
			}
			usleep_range(100, 200);
		} while (1);
	}

exit:
	release_firmware(fw);

	return ret;
}

static int rcar_gen4_pcie_ltssm_control(struct rcar_gen4_pcie *rcar, bool enable)
{
	struct dw_pcie *dw = &rcar->dw;
	u32 val;
	int ret;

	if (!enable) {
		val = readl(rcar->base + PCIERSTCTRL1);
		val &= ~APP_LTSSM_ENABLE;
		writel(val, rcar->base + PCIERSTCTRL1);

		return 0;
	}

	val = dw_pcie_readl_dbi(dw, PORT_FORCE_LINK);
	val |= PORT_FORCE_LINK_DDFS;
	dw_pcie_writel_dbi(dw, PORT_FORCE_LINK, val);

	val = readl(rcar->base + PCIEMSR0);
	val |= APP_SRIS_MODE;
	writel(val, rcar->base + PCIEMSR0);

	/*
	 * The R-Car Gen4 datasheet doesn't describe the PHY registers' name.
	 * But, the initialization procedure describes these offsets. So,
	 * this driver has magical offset numbers.
	 */
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x700, BIT(28), 0);
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x700, BIT(20), 0);
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x700, BIT(12), 0);
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x700, BIT(4), 0);

	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x148, GENMASK(23, 22), BIT(22));
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x148, GENMASK(18, 16), GENMASK(17, 16));
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x148, GENMASK(7, 6), BIT(6));
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x148, GENMASK(2, 0), GENMASK(1, 0));
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x1d4, GENMASK(16, 15), GENMASK(16, 15));
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x514, BIT(26), BIT(26));
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x0f8, BIT(16), 0);
	rcar_gen4_pcie_phy_reg_update_bits(rcar, 0x0f8, BIT(19), BIT(19));

	val = readl(rcar->base + PCIERSTCTRL1);
	val &= ~APP_HOLD_PHY_RST;
	writel(val, rcar->base + PCIERSTCTRL1);

	ret = readl_poll_timeout(rcar->phy_base + 0x0f8, val, val & BIT(18), 100, 10000);
	if (ret < 0)
		return ret;

	ret = rcar_gen4_pcie_download_phy_firmware(rcar);
	if (ret)
		return ret;

	val = readl(rcar->base + PCIERSTCTRL1);
	val |= APP_LTSSM_ENABLE;
	writel(val, rcar->base + PCIERSTCTRL1);

	return 0;
}

static int rcar_gen4_pcie_suspend_noirq(struct device *dev)
{
	struct rcar_gen4_pcie *rcar = dev_get_drvdata(dev);

	if (rcar->drvdata->mode != DW_PCIE_RC_TYPE)
		return 0;

	if (rcar->dw.suspended)
		return 0;

	/*
	 * Recovery work queued after the workqueues were frozen cannot run
	 * until thaw. Abort suspend so it runs then, instead of touching DBI
	 * here. This also catches requests latched after the parent IRQs were
	 * suspended.
	 */
	if (rcar_gen4_pcie_handle_link_down(rcar)) {
		dev_warn(dev, "Controller needs reinitializing, aborting suspend\n");
		return -EBUSY;
	}

	return dw_pcie_suspend_noirq(&rcar->dw, false);
}

static int rcar_gen4_pcie_resume_noirq(struct device *dev)
{
	struct rcar_gen4_pcie *rcar = dev_get_drvdata(dev);

	if (rcar->drvdata->mode != DW_PCIE_RC_TYPE)
		return 0;

	return dw_pcie_resume_noirq(&rcar->dw);
}

static struct rcar_gen4_pcie_drvdata drvdata_r8a779f0_pcie = {
	.init = rcar_gen4_pcie_common_init,
	.deinit = rcar_gen4_pcie_common_deinit,
	.ltssm_control = r8a779f0_pcie_ltssm_control,
	.speed_control = rcar_gen4_pcie_speed_control,
	.mode = DW_PCIE_RC_TYPE,
};

static struct rcar_gen4_pcie_drvdata drvdata_r8a779f0_pcie_ep = {
	.init = rcar_gen4_pcie_common_init,
	.deinit = rcar_gen4_pcie_common_deinit,
	.ltssm_control = r8a779f0_pcie_ltssm_control,
	.speed_control = rcar_gen4_pcie_speed_control,
	.mode = DW_PCIE_EP_TYPE,
};

static struct rcar_gen4_pcie_drvdata drvdata_rcar_gen4_pcie = {
	.init = rcar_gen4_v4h_v4m_pcie_init,
	.deinit = rcar_gen4_pcie_common_deinit,
	.configure = rcar_gen4_v4h_v4m_pcie_configure,
	.ltssm_control = rcar_gen4_pcie_ltssm_control,
	.speed_control = rcar_gen4_pcie_speed_control,
	.mode = DW_PCIE_RC_TYPE,
};

static struct rcar_gen4_pcie_drvdata drvdata_rcar_gen4_pcie_ep = {
	.init = rcar_gen4_v4h_v4m_pcie_init,
	.deinit = rcar_gen4_pcie_common_deinit,
	.configure = rcar_gen4_v4h_v4m_pcie_configure,
	.ltssm_control = rcar_gen4_pcie_ltssm_control,
	.speed_control = rcar_gen4_pcie_speed_control,
	.mode = DW_PCIE_EP_TYPE,
};

static struct rcar_gen4_pcie_drvdata drvdata_rcar_gen5_pcie = {
	.init = rcar_gen5_pcie_init,
	.deinit = rcar_gen5_pcie_deinit,
	.configure = rcar_gen5_pcie_configure,
	.ltssm_control = rcar_gen5_pcie_ltssm_control,
	.speed_control = rcar_gen5_pcie_speed_control,
	.mode = DW_PCIE_RC_TYPE,
};

static const struct of_device_id rcar_gen4_pcie_of_match[] = {
	{
		.compatible = "renesas,r8a779f0-pcie",
		.data = &drvdata_r8a779f0_pcie,
	},
	{
		.compatible = "renesas,r8a779f0-pcie-ep",
		.data = &drvdata_r8a779f0_pcie_ep,
	},
	{
		.compatible = "renesas,rcar-gen4-pcie",
		.data = &drvdata_rcar_gen4_pcie,
	},
	{
		.compatible = "renesas,rcar-gen4-pcie-ep",
		.data = &drvdata_rcar_gen4_pcie_ep,
	},
	{
		.compatible = "renesas,rcar-gen5-pcie4",
		.data = &drvdata_rcar_gen5_pcie,
	},
	{},
};
MODULE_DEVICE_TABLE(of, rcar_gen4_pcie_of_match);

static DEFINE_NOIRQ_DEV_PM_OPS(rcar_gen4_pcie_pm_ops,
			       rcar_gen4_pcie_suspend_noirq,
			       rcar_gen4_pcie_resume_noirq);

static struct platform_driver rcar_gen4_pcie_driver = {
	.driver = {
		.name = "pcie-rcar-gen4",
		.of_match_table = rcar_gen4_pcie_of_match,
		.pm = pm_sleep_ptr(&rcar_gen4_pcie_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = rcar_gen4_pcie_probe,
	.remove = rcar_gen4_pcie_remove,
};
module_platform_driver(rcar_gen4_pcie_driver);

MODULE_DESCRIPTION("Renesas R-Car Gen4 PCIe controller driver");
MODULE_LICENSE("GPL");
