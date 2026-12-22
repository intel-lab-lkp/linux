// SPDX-License-Identifier: (GPL-2.0-or-later OR BSD-3-Clause)
/*
 * Copyright 2026 NXP
 *
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/string.h>

#include <ufs/ufshcd.h>
#include <ufs/unipro.h>

#include "ufshcd-pltfrm.h"
#include "ufshcd-dwc.h"
#include "ufshci-dwc.h"

/* SCM Register Offsets. */
#define SCM_ONE_US_TICK			0x2C
#define SCM_STATUS			0x30

/* SCM_ONE_US_TICK Register. */
#define SCM_ONE_US_TICK_MASK		GENMASK(8, 0)

/* SCM_STATUS (MPHY_RAM_CONFIG_STATUS in the RM) register fields. */
#define SCM_STATUS_PHY_RESET_MASK		BIT(0)
#define SCM_STATUS_SRAM_BYPASS_MASK		BIT(1)
#define SCM_STATUS_SRAM_EXT_LD_DONE_MASK	BIT(2)
#define SCM_STATUS_SRAM_INIT_DONE_MASK		BIT(16)

#define SCM_STATUS_PHY_RESET(val)		\
	FIELD_PREP(SCM_STATUS_PHY_RESET_MASK, val)

#define SCM_STATUS_SRAM_BYPASS(val)		\
	FIELD_PREP(SCM_STATUS_SRAM_BYPASS_MASK, val)

/* Driver-defined upper bound for the M-PHY SRAM init to complete: 3 s. */
#define CFG_MPHY_INIT_TIMEOUT_VALUE_US	3000000
/* Driver-defined poll interval while waiting for SRAM_INIT_DONE: 1 ms. */
#define CFG_MPHY_INIT_POLL_INTERVAL_US	1000

/* Clock validation limits. */
#define MAX_VALID_ONE_US_TICK		SCM_ONE_US_TICK_MASK

/* CPort definitions */
#define CPORT_0				0

/* Driver-defined upper bound for completing a Hibern8 transition: 1 s. */
#define HBRN8_POLL_TOUT_MS		1000

/* The M-PHY sequences below program exactly two lanes per direction. */
#define S32N7_NUM_LANES			2

/**
 * struct s32n7_phy_reg - PHY CR (config-register) write entry
 * @reg: Register offset/address
 * @val: Value to write
 */
struct s32n7_phy_reg {
	u32 reg;
	u32 val;
};

/**
 * struct s32n7_soc_data - SoC-specific configuration data
 * @vops: UFS host controller variant operations
 * @reset_config: MPHY reset DME attributes (programmed while PHY held in reset)
 * @reset_config_count: number of entries in @reset_config
 * @calib_mphy_disabled: CR calibration writes performed while the MPHY is disabled
 * @calib_mphy_disabled_count: number of entries in @calib_mphy_disabled
 * @calib_mphy_enabled: CR calibration writes performed while the MPHY is enabled
 * @calib_mphy_enabled_count: number of entries in @calib_mphy_enabled
 */
struct s32n7_soc_data {
	struct ufs_hba_variant_ops vops;
	const struct ufshcd_dme_attr_val *reset_config;
	size_t reset_config_count;
	const struct s32n7_phy_reg *calib_mphy_disabled;
	size_t calib_mphy_disabled_count;
	const struct s32n7_phy_reg *calib_mphy_enabled;
	size_t calib_mphy_enabled_count;
};

/**
 * struct s32n7_ufs - S32N7 UFS host controller data
 * @reg_scm: SCM register base address
 * @one_us_tick: ONE_US_TICK/HCLKDIV value derived from the core clock
 * @soc_data: SoC-specific configuration data
 */
struct s32n7_ufs {
	void __iomem *reg_scm;
	unsigned long one_us_tick;
	const struct s32n7_soc_data *soc_data;
};

/**
 * ufs_s32n7_phy_write_sequence - Write a sequence of PHY registers
 * @hba: UFS host controller instance
 * @cfg: Array of register configurations
 * @count: Number of entries in the array
 *
 * Return: 0 on success, error code on failure
 */
static int ufs_s32n7_phy_write_sequence(struct ufs_hba *hba,
					const struct s32n7_phy_reg *cfg,
					size_t count)
{
	int ret;
	size_t i;

	for (i = 0; i < count; i++) {
		ret = ufshcd_dwc_phy_reg_write(hba, cfg[i].reg, cfg[i].val);
		if (ret) {
			dev_err(hba->dev,
				"Failed to write PHY reg 0x%x = 0x%x (step %zu)\n",
				cfg[i].reg, cfg[i].val, i);
			return ret;
		}
	}

	return 0;
}

/**
 * ufs_s32n7_get_one_us_tick - Derive ONE_US_TICK from the core clock
 * @hba: UFS host controller instance
 * @one_us_tick: returned ONE_US_TICK/HCLKDIV value
 *
 * The core reference clock is managed by the UFS core (it is listed in the
 * DT via clock-names as a fixed rate clock and added to hba->clk_list_head).
 * Read its rate from there to derive ONE_US_TICK/HCLKDIV.
 *
 * Return: 0 on success, -EINVAL if the clock is missing or its rate is out of
 * range.
 */
static int ufs_s32n7_get_one_us_tick(struct ufs_hba *hba,
				     unsigned long *one_us_tick)
{
	struct device *dev = hba->dev;
	struct ufs_clk_info *clki;
	unsigned long clk_rate = 0;
	unsigned long tick;

	list_for_each_entry(clki, &hba->clk_list_head, list) {
		if (!IS_ERR_OR_NULL(clki->clk) &&
		    !strcmp(clki->name, "core")) {
			clk_rate = clk_get_rate(clki->clk);
			break;
		}
	}

	if (!clk_rate)
		return dev_err_probe(dev, -EINVAL,
				     "Failed to get valid clock rate.\n");

	tick = clk_rate / USEC_PER_SEC;
	if (tick == 0 || tick > MAX_VALID_ONE_US_TICK)
		return dev_err_probe(dev, -EINVAL,
				     "Invalid one_us_tick value: %lu (clk_rate: %lu Hz).\n",
				     tick, clk_rate);

	dev_dbg(dev, "Core clock rate: %lu Hz, one_us_tick = %lu.\n",
		clk_rate, tick);

	*one_us_tick = tick;

	return 0;
}

/*
 * Configure the micro-second tick rate generator based on the core clock
 * rate validated in ufs_s32n7_init().
 */
static void ufs_s32n7_configure_clocks(struct ufs_hba *hba)
{
	struct s32n7_ufs *ufs = ufshcd_get_variant(hba);

	writel(ufs->one_us_tick, ufs->reg_scm + SCM_ONE_US_TICK);
	ufshcd_dwc_program_clk_div(hba, ufs->one_us_tick);
}

static int ufs_s32n7_hce_enable_notify(struct ufs_hba *hba,
				       enum ufs_notify_change_status status)
{
	u32 reg;

	if (status != POST_CHANGE)
		return 0;

	/*
	 * Clear the DWC low-power gating (BUSTHRTL) so a doorbell write can
	 * wake the link out of hibernate. LP_PGE (generic low-power) and
	 * LP_AH8_PGE (Auto-Hibern8) both reset to 1.
	 * Clock gating is not supported either, so also clear CGE (resets
	 * to 1) to stop the core from generating ufs_idle_ind.
	 */
	reg = ufshcd_readl(hba, DWC_UFS_REG_BUSTHRTL);
	reg &= ~(DWC_UFS_BUSTHRTL_CGE | DWC_UFS_BUSTHRTL_LP_PGE |
		 DWC_UFS_BUSTHRTL_LP_AH8_PGE);
	ufshcd_writel(hba, reg, DWC_UFS_REG_BUSTHRTL);

	return 0;
}

static int ufs_s32n7_phy_initial_calib(struct ufs_hba *hba)
{
	struct s32n7_ufs *ufs = ufshcd_get_variant(hba);
	int ret;

	/* Calibrations that must run while the MPHY is disabled. */
	ret = ufs_s32n7_phy_write_sequence(hba, ufs->soc_data->calib_mphy_disabled,
					   ufs->soc_data->calib_mphy_disabled_count);
	if (ret)
		return ret;

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(VS_MPHYCFGUPDT, 0), 0x1);
	if (ret)
		return ret;

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(VS_MPHYDISABLE, 0), 0x0);
	if (ret)
		return ret;

	/* Calibrations that must run while the MPHY is enabled. */
	ret = ufs_s32n7_phy_write_sequence(hba, ufs->soc_data->calib_mphy_enabled,
					   ufs->soc_data->calib_mphy_enabled_count);
	if (ret)
		return ret;

	return ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(VS_MPHYCFGUPDT, 0), 0x1);
}

static int ufs_s32n7_link_startup_pre_change(struct ufs_hba *hba)
{
	struct s32n7_ufs *ufs = ufshcd_get_variant(hba);
	struct device *dev = hba->dev;
	int ret;
	u32 reg;

	ufs_s32n7_configure_clocks(hba);

	/*
	 * Each MPHY start-up sequence must begin with the PHY held in reset.
	 * The PHY may still be running here (host reset / error recovery), so
	 * first restore the register to its reset value (PHY_RESET = 1) before
	 * changing the SRAM configuration. No delay or readback is required
	 * between the two writes.
	 */
	writel(SCM_STATUS_PHY_RESET(1), ufs->reg_scm + SCM_STATUS);

	/*
	 * The M-PHY firmware runs from the internal ROM:
	 *  SCM_STATUS.SRAM_BYPASS = 1
	 *  SCM_STATUS.SRAM_EXT_LD_DONE = 0
	 */
	writel(SCM_STATUS_PHY_RESET(1) | SCM_STATUS_SRAM_BYPASS(1),
	       ufs->reg_scm + SCM_STATUS);

	/* MPHY reset configuration: vendor attributes set while PHY in reset. */
	ret = ufshcd_dwc_dme_set_attrs(hba, ufs->soc_data->reset_config,
				       ufs->soc_data->reset_config_count);
	if (ret)
		return ret;

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(VS_MPHYCFGUPDT, 0), 0x1);
	if (ret)
		return ret;

	/* Release PHY_RESET. */
	writel(readl(ufs->reg_scm + SCM_STATUS) & ~SCM_STATUS_PHY_RESET_MASK,
	       ufs->reg_scm + SCM_STATUS);

	/* Wait until SRAM_INIT_DONE = 1. */
	ret = readl_poll_timeout(ufs->reg_scm + SCM_STATUS, reg,
				 reg & SCM_STATUS_SRAM_INIT_DONE_MASK,
				 CFG_MPHY_INIT_POLL_INTERVAL_US,
				 CFG_MPHY_INIT_TIMEOUT_VALUE_US);
	if (ret) {
		dev_err(dev, "UFS MPHY init not done!\n");
		return ret;
	}

	/* Start of initial calibration */
	ret = ufs_s32n7_phy_initial_calib(hba);
	if (ret) {
		dev_err(dev, "UFS MPHY initial calibration failed!\n");
		return ret;
	}

	/* Network layer: set Local DeviceID. */
	ret = ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(N_DEVICEID, 0), 0x0);
	if (ret)
		return ret;

	/* End of Gear1 settings */

	return ufshcd_dme_check_tx_hibern8(hba, hba->lanes_per_direction,
					   HBRN8_POLL_TOUT_MS);
}

static int ufs_s32n7_link_startup_post_change(struct ufs_hba *hba)
{
	static const struct ufshcd_dme_attr_val cport_setup[] = {
		{ UIC_ARG_MIB_SEL(T_CONNECTIONSTATE, CPORT_0),
				CPORT_IDLE, DME_LOCAL },
		{ UIC_ARG_MIB_SEL(T_CPORTFLAGS, CPORT_0),
				CPORT_DEF_FLAGS, DME_LOCAL },
		{ UIC_ARG_MIB_SEL(T_CONNECTIONSTATE, CPORT_0),
				CPORT_CONNECTED, DME_LOCAL },
	};
	u32 data = 0;
	int ret;

	/* Set Connection State to IDLE (it allows CPort Attributes to be set). */
	ret = ufshcd_dwc_dme_set_attrs(hba, cport_setup, ARRAY_SIZE(cport_setup));
	if (ret)
		return ret;

	ret = ufshcd_dme_get(hba, UIC_ARG_MIB_SEL(T_CONNECTIONSTATE, CPORT_0), &data);
	if (ret)
		return ret;

	if (data != CPORT_CONNECTED) {
		dev_err(hba->dev, "CPort 0 not connected (state %u)\n", data);
		return -EIO;
	}

	return 0;
}

static int ufs_s32n7_link_startup_notify(struct ufs_hba *hba,
					 enum ufs_notify_change_status status)
{
	int err;

	if (status == PRE_CHANGE)
		return ufs_s32n7_link_startup_pre_change(hba);

	/* POST_CHANGE */
	err = ufshcd_dwc_link_is_up(hba);
	if (err) {
		dev_err(hba->dev, "Link is not up.\n");
		return err;
	}

	return ufs_s32n7_link_startup_post_change(hba);
}

static int ufs_s32n7_pwr_change_pre_change(struct ufs_hba *hba,
					   const struct ufs_pa_layer_attr *pwr)
{
	u32 rate;
	int ret;

	/* Rate change only applies to the HS power modes. */
	if (!ufshcd_is_hs_mode(pwr))
		return 0;

	/*
	 * Select the M-PHY rate (rate series) that matches the mode the core
	 * has negotiated with the device.
	 */
	rate = (pwr->hs_rate == PA_HS_MODE_B) ? CB_RATE_B : CB_RATE_A;

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(CBRATESEL, 0), rate);
	if (ret)
		return ret;

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB_SEL(VS_MPHYCFGUPDT, 0), 0x1);
	if (ret)
		return ret;

	/* Apply the RX rate-select override now that the target rate is set. */
	return ufshcd_dwc_phy_rx_ratesel(hba, S32N7_NUM_LANES);
}

static int ufs_s32n7_pwr_change_notify(struct ufs_hba *hba,
				       enum ufs_notify_change_status status,
				       struct ufs_pa_layer_attr *pwr)
{
	int err = 0;

	if (status == PRE_CHANGE) {
		err = ufs_s32n7_pwr_change_pre_change(hba, pwr);
		if (err)
			dev_err(hba->dev, "Power mode pre-change failed (%d).\n",
				err);
	}

	return err;
}

static int ufs_s32n7_init(struct ufs_hba *hba)
{
	struct device *dev = hba->dev;
	struct platform_device *pdev = to_platform_device(dev);
	struct s32n7_ufs *ufs;
	int ret;

	ufs = devm_kzalloc(dev, sizeof(*ufs), GFP_KERNEL);
	if (!ufs)
		return -ENOMEM;

	ufs->soc_data = container_of_const(hba->vops, struct s32n7_soc_data, vops);

	if (hba->lanes_per_direction != S32N7_NUM_LANES)
		return dev_err_probe(dev, -EINVAL,
				     "unsupported lanes-per-direction %u (expected %u)\n",
				     hba->lanes_per_direction, S32N7_NUM_LANES);

	hba->quirks |= UFSHCD_QUIRK_PERFORM_LINK_STARTUP_ONCE;
	hba->spm_lvl = UFS_PM_LVL_5;

	ufs->reg_scm = devm_platform_ioremap_resource_byname(pdev, "scm");
	if (IS_ERR(ufs->reg_scm))
		return dev_err_probe(dev, PTR_ERR(ufs->reg_scm),
				     "ioremap failed for SCM registers.\n");

	ret = ufs_s32n7_get_one_us_tick(hba, &ufs->one_us_tick);
	if (ret)
		return ret;

	ufshcd_set_variant(hba, ufs);

	return 0;
}

/*
 * MPHY reset configuration: vendor DME attributes programmed while the PHY is
 * held in reset. Programs the reference-clock, RX squelch, RX Rhold and
 * CR-parallel control attributes.
 */
static const struct ufshcd_dme_attr_val s32n79_reset_config[] = {
	/*
	 * Disable reference clock gating support and override the UniPro and
	 * application reference clock enable inputs to 0.
	 */
	{ UIC_ARG_MIB_SEL(CBREFCLKCTRL2, 0),
		CBREFREFCLK_GATE_OVR_EN | CBREFCLK_EN_UNIPRO_OVR_EN |
		CBREFCLK_EN_APP_OVR_EN, DME_LOCAL },
	/* RX squelch control. */
	{ UIC_ARG_MIB_SEL(RXSQCONTROL, SELIND_LN0_RX), 0x1, DME_LOCAL },
	{ UIC_ARG_MIB_SEL(RXSQCONTROL, SELIND_LN1_RX), 0x1, DME_LOCAL },
	/* RX Rhold control option. */
	{ UIC_ARG_MIB_SEL(RXRHOLDCTRLOPT, SELIND_LN0_RX), 0x2, DME_LOCAL },
	{ UIC_ARG_MIB_SEL(RXRHOLDCTRLOPT, SELIND_LN1_RX), 0x2, DME_LOCAL },
	/* CR parallel selection. */
	{ UIC_ARG_MIB_SEL(CBCRCTRL, 0), 0x1, DME_LOCAL },
};

/* Calibrations that must run while the MPHY is disabled. */
static const struct s32n7_phy_reg s32n79_calib_mphy_disabled[] = {
	/* Bypass RX AFE calibration. */
	{ FAST_FLAGS(0), MPHY_FAST_RX_AFE_CAL },
	{ FAST_FLAGS(1), MPHY_FAST_RX_AFE_CAL },
};

/* Calibrations that must run while the MPHY is enabled. */
static const struct s32n7_phy_reg s32n79_calib_mphy_enabled[] = {
	/* Write ATT offset compensation code to internal DAC. */
	{ RX_DAC_CTRL_OVRD(0), 0x1 },
	{ RX_DAC_CTRL_OVRD(1), 0x1 },
	{ RX_DAC_CTRL(0), 0x8E },
	{ RX_DAC_CTRL(1), 0x91 },
	{ RX_DAC_CTRL_SEL(0), 0x1 },
	{ RX_DAC_CTRL_SEL(1), 0x1 },
	{ RX_DAC_CTRL_EN(0), 0x1 },
	{ RX_DAC_CTRL_EN(1), 0x1 },
	{ RX_DAC_CTRL_OVRD(0), 0x0 },
	{ RX_DAC_CTRL_OVRD(1), 0x0 },
	/* Write CTLE offset compensation code to internal DAC. */
	{ RX_DAC_CTRL_OVRD(0), 0x1 },
	{ RX_DAC_CTRL_OVRD(1), 0x1 },
	{ RX_DAC_CTRL(0), 0x71 },
	{ RX_DAC_CTRL(1), 0x7F },
	{ RX_DAC_CTRL_SEL(0), 0x2 },
	{ RX_DAC_CTRL_SEL(1), 0x2 },
	{ RX_DAC_CTRL_EN(0), 0x1 },
	{ RX_DAC_CTRL_EN(1), 0x1 },
	{ RX_DAC_CTRL_OVRD(0), 0x0 },
	{ RX_DAC_CTRL_OVRD(1), 0x0 },
	/* FW Calibration configuration. */
	{ FW_CALIB_CCFG(0), MPHY_FW_CALIB_CFG_VAL },
	{ FW_CALIB_CCFG(1), MPHY_FW_CALIB_CFG_VAL },
};

static const struct s32n7_soc_data s32n79_soc_data = {
	.vops = {
		.name = "s32n79",
		.init = ufs_s32n7_init,
		.link_startup_notify = ufs_s32n7_link_startup_notify,
		.hce_enable_notify = ufs_s32n7_hce_enable_notify,
		.pwr_change_notify = ufs_s32n7_pwr_change_notify,
	},
	.reset_config = s32n79_reset_config,
	.reset_config_count = ARRAY_SIZE(s32n79_reset_config),
	.calib_mphy_disabled = s32n79_calib_mphy_disabled,
	.calib_mphy_disabled_count = ARRAY_SIZE(s32n79_calib_mphy_disabled),
	.calib_mphy_enabled = s32n79_calib_mphy_enabled,
	.calib_mphy_enabled_count = ARRAY_SIZE(s32n79_calib_mphy_enabled),
};

static const struct of_device_id ufs_s32n7_match[] = {
	{
		.compatible = "nxp,s32n79-ufshc",
		.data = &s32n79_soc_data,
	},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ufs_s32n7_match);

static int ufs_s32n7_probe(struct platform_device *pdev)
{
	const struct s32n7_soc_data *soc_data;

	soc_data = device_get_match_data(&pdev->dev);
	if (!soc_data)
		return -ENODEV;

	return ufshcd_pltfrm_init(pdev, &soc_data->vops,
				  UFSHCD_PLTFRM_FIXED_RATE_CLKS);
}

static const struct dev_pm_ops ufs_s32n7_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(ufshcd_system_suspend, ufshcd_system_resume)
	RUNTIME_PM_OPS(ufshcd_runtime_suspend, ufshcd_runtime_resume, NULL)
	.prepare	= pm_sleep_ptr(ufshcd_suspend_prepare),
	.complete	= pm_sleep_ptr(ufshcd_resume_complete),
};

static struct platform_driver ufs_s32n7_driver = {
	.probe = ufs_s32n7_probe,
	.remove = ufshcd_pltfrm_remove,
	.driver	= {
		.name	= "ufs-s32n7",
		.pm	= pm_ptr(&ufs_s32n7_pm_ops),
		.of_match_table	= ufs_s32n7_match,
	},
};

module_platform_driver(ufs_s32n7_driver);

MODULE_AUTHOR("Larisa Grigore <larisa.grigore@oss.nxp.com>");
MODULE_DESCRIPTION("NXP S32N7 UFS Host Controller platform driver");
MODULE_LICENSE("Dual BSD/GPL");
