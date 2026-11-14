// SPDX-License-Identifier: GPL-2.0-only
/*
 * XXV (10G/25G) support
 *
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>

#include "xilinx_axienet.h"
#include "xilinx_axienet_xxv.h"

/* readl_poll_timeout() sleep interval (us) for the GT reset-done and PCS
 * block-lock polls, which both run to a DELAY_OF_ONE_MILLISEC timeout. The
 * interval and that bound come from ZynqMP/Versal bring-up; PG210 does not
 * specify either.
 */
#define XXV_LINK_POLL_INTERVAL_US	10

/* Number of XXV (10G/25G) MAC registers exposed via ethtool -d.
 * Covers configuration and status registers per Xilinx PG210.
 */
static const u32 axienet_xxv_reg_dump_offsets[XXV_REGS_N] = {
	XXV_GT_RESET_OFFSET,
	XXV_RESET_OFFSET,
	XXV_MODE_OFFSET,
	XXV_TC_OFFSET,
	XXV_RCW1_OFFSET,
	XXV_JUM_OFFSET,
	XXV_VL_LENGTH_OFFSET,
	XXV_TICKREG_OFFSET,
	XXV_CONFIG_REVISION_OFFSET,
	XXV_CONFIG_1588_OFFSET,
	XXV_CONFIG_TX_FLOW_CTRL1_OFFSET,
	XXV_CONFIG_RX_FLOW_CTRL1_OFFSET,
	XXV_CONFIG_RX_FLOW_CTRL2_OFFSET,
	XXV_CONFIG_RSFEC_OFFSET,
	XXV_CONFIG_FEC_OFFSET,
	XXV_AN_CTL1_OFFSET,
	XXV_AN_CTL2_OFFSET,
	XXV_AN_ABILITY_OFFSET,
	XXV_LT_CTL1_OFFSET,
	XXV_SWITCH_CORE_SPEED_OFFSET,
	XXV_CONFIG_1588_32BIT_OFFSET,
	XXV_TX_CONFIG_1588_OFFSET,
	XXV_RX_CONFIG_1588_OFFSET,
	XXV_GT_CTRL_OFFSET,
	XXV_STAT_TX_STATUS_OFFSET,
	XXV_STAT_RX_STATUS_OFFSET,
	XXV_STAT_STATUS_OFFSET,
	XXV_STAT_RX_BLOCK_LOCK_OFFSET,
	XXV_STAT_RX_RSFEC_STATUS_OFFSET,
	XXV_STAT_RX_FEC_STATUS_OFFSET,
	XXV_STAT_TX_RSFEC_STATUS_OFFSET,
	XXV_STAT_TX_FLOW_CTRL1_OFFSET,
	XXV_STAT_RX_FLOW_CTRL1_OFFSET,
	XXV_STAT_AN_STS_OFFSET,
	XXV_STAT_AN_ABILITY_OFFSET,
	XXV_STAT_AN_LINK_CTL_OFFSET,
	XXV_STAT_LT_STATUS1_OFFSET,
	XXV_STAT_LT_STATUS2_OFFSET,
	XXV_STAT_LT_STATUS3_OFFSET,
	XXV_STAT_LT_STATUS4_OFFSET,
	XXV_STAT_LT_COEFF0_OFFSET,
	XXV_STAT_RX_VALID_CTRL_CODE_OFFSET,
	XXV_STAT_CORE_SPEED_OFFSET,
	XXV_STAT_TSN_OFFSET,
	XXV_STAT_GT_OFFSET,
	XXV_STAT_AN_LINK_CTL2_OFFSET,
};

/* Option table for setting up XXV Ethernet hardware options */
static const struct axienet_option xxvenet_options[] = {
	{ /* Turn on FCS stripping on receive packets */
		.opt = XAE_OPTION_FCS_STRIP,
		.reg = XXV_RCW1_OFFSET,
		.m_or = XXV_RCW1_FCS_MASK,
	}, { /* Turn on FCS insertion on transmit packets */
		.opt = XAE_OPTION_FCS_INSERT,
		.reg = XXV_TC_OFFSET,
		.m_or = XXV_TC_FCS_MASK,
	}, { /* Enable transmitter */
		.opt = XAE_OPTION_TXEN,
		.reg = XXV_TC_OFFSET,
		.m_or = XXV_TC_TX_MASK,
	}, { /* Enable receiver */
		.opt = XAE_OPTION_RXEN,
		.reg = XXV_RCW1_OFFSET,
		.m_or = XXV_RCW1_RX_MASK,
	},
	{}
};

static bool axienet_xxv_ip_has_gt_status(u32 ip_version)
{
	u8 minor = FIELD_GET(XXV_MIN_MASK, ip_version);
	u8 maj = FIELD_GET(XXV_MAJ_MASK, ip_version);

	if (maj == XXV_IP_VER_GT_MAJ_MIN)
		return minor >= XXV_IP_VER_GT_MIN_MIN;
	return maj > XXV_IP_VER_GT_MAJ_MIN;
}

/**
 * axienet_xxv_probe_init - Initialize XXV-specific state at probe time
 * @lp: Pointer to the axienet_local structure
 */
static void axienet_xxv_probe_init(struct axienet_local *lp)
{
	lp->xxv_ip_version = axienet_ior(lp, XXV_CONFIG_REVISION_OFFSET);
}

/**
 * axienet_xxv_gt_reset - Pulse the XXV GT reset line
 * @lp: Pointer to the axienet_local structure
 */
static void axienet_xxv_gt_reset(struct axienet_local *lp)
{
	u32 val;

	val = axienet_ior(lp, XXV_GT_RESET_OFFSET);
	val |= XXV_GT_RESET_MASK;
	axienet_iow(lp, XXV_GT_RESET_OFFSET, val);
	/* Give the GT time to enter reset so that axienet_xxv_poll_link_ready()
	 * cannot sample a reset-done left over from before the pulse. The delay
	 * is not a documented hold time (see timeout note above).
	 */
	usleep_range(1000, 2000);
	val = axienet_ior(lp, XXV_GT_RESET_OFFSET);
	val &= ~XXV_GT_RESET_MASK;
	axienet_iow(lp, XXV_GT_RESET_OFFSET, val);
}

/**
 * axienet_xxv_poll_link_ready - Wait for XXV GT and PCS block lock
 * @ndev: Pointer to the net_device structure
 *
 * Poll GT reset-done on IP v3.2+, then RX PCS block lock. GT reset-done
 * depends only on the GT reference clock, so its timeout is treated as fatal.
 * Block-lock additionally needs a live link partner, so its failure is logged
 * but not propagated: an unplugged cable must not fail device bring-up.
 *
 * Return: 0 on success, or a negative error if GT reset-done times out.
 */
static int axienet_xxv_poll_link_ready(struct net_device *ndev)
{
	struct axienet_local *lp = netdev_priv(ndev);
	u32 val;
	int ret;

	/* Confirm XXV Ethernet is up: the GT status register exists only
	 * on IP v3.2+, so wait there for GT reset-done, then poll until
	 * RX PCS block lock is asserted.
	 */
	if (axienet_xxv_ip_has_gt_status(lp->xxv_ip_version)) {
		ret = readl_poll_timeout(lp->regs + XXV_STAT_GT_OFFSET,
					 val,
					 (val & XXV_GT_RESET_DONE) == XXV_GT_RESET_DONE,
					 XXV_LINK_POLL_INTERVAL_US,
					 DELAY_OF_ONE_MILLISEC);
		if (ret) {
			netdev_err(ndev, "XXV MAC GT reset not complete! Cross-check the MAC ref clock configuration\n");
			return ret;
		}
	}

	ret = readl_poll_timeout(lp->regs + XXV_STAT_RX_BLOCK_LOCK_OFFSET,
				 val, (val & XXV_STAT_RX_BLOCK_LOCK_MASK),
				 XXV_LINK_POLL_INTERVAL_US,
				 DELAY_OF_ONE_MILLISEC);
	if (ret)
		netdev_dbg(ndev, "XXV RX block lock not yet asserted (no link partner?)\n");

	return 0;
}

/**
 * axienet_xxv_mac_init - XXV MAC-specific bring-up after the DMA reset
 * @ndev: Pointer to the net_device structure
 *
 * Return: 0 on success or a negative error number otherwise.
 */
static int axienet_xxv_mac_init(struct net_device *ndev)
{
	struct axienet_local *lp = netdev_priv(ndev);
	int ret;

	ret = axienet_xxv_poll_link_ready(ndev);
	if (ret)
		return ret;

	/* Bound the MAC's RX max packet length to the posted buffer size so an
	 * oversized frame is truncated to a single buffer instead of spilling
	 * across several DMA descriptors (PG210 CONFIGURATION_RX_MTU).
	 */
	axienet_iow(lp, XXV_JUM_OFFSET,
		    FIELD_PREP(XXV_RX_MAX_LEN_MASK, lp->max_frm_size) |
		    XXV_RX_MIN_LEN_DEFAULT);

	lp->options |= XAE_OPTION_FCS_STRIP;
	lp->options |= XAE_OPTION_FCS_INSERT;

	return 0;
}

static void axienet_xxv_phylink_set_capabilities(struct axienet_local *lp,
						 struct phylink_config *cfg)
{
	switch (lp->phy_mode) {
	case PHY_INTERFACE_MODE_10GBASER:
		cfg->mac_capabilities |= MAC_10000FD;
		break;
	case PHY_INTERFACE_MODE_25GBASER:
		cfg->mac_capabilities |= MAC_25000FD;
		break;
	default:
		/* The binding allows only the two rates above. Leave
		 * supported_interfaces empty rather than guessing a rate;
		 * phylink_create() then rejects the devicetree and probe
		 * fails.
		 */
		dev_err(lp->dev, "unsupported phy-mode %s for XXV ethernet\n",
			phy_modes(lp->phy_mode));
		return;
	}

	__set_bit(lp->phy_mode, cfg->supported_interfaces);

	/* The integrated PCS/PMA manages the link in-band and there is no
	 * phy-handle, so resolve to MLO_AN_INBAND.
	 */
	cfg->default_an_inband = true;

	/* Flow control is not wired up for XXV yet; do not advertise pause. */
	cfg->mac_capabilities &= ~(MAC_SYM_PAUSE | MAC_ASYM_PAUSE);
}

static void axienet_xxv_pcs_get_state(struct phylink_pcs *pcs,
				      unsigned int neg_mode,
				      struct phylink_link_state *state)
{
	struct axienet_local *lp = pcs_to_axienet_local(pcs);

	state->duplex = DUPLEX_FULL;
	state->an_complete = !!(axienet_ior(lp, XXV_STAT_AN_STS_OFFSET) &
				XXV_AN_COMPLETE_MASK);
	state->link = axienet_ior(lp, XXV_STAT_RX_STATUS_OFFSET) &
		      XXV_STAT_RX_STATUS_MASK;

	/* The core runs at the single rate phylink was configured for, so
	 * derive the speed from the interface rather than from STAT_CORE_SPEED,
	 * which PG210 provides only on the 64-bit AXI4-Stream builds.
	 */
	if (state->interface == PHY_INTERFACE_MODE_10GBASER)
		state->speed = SPEED_10000;
	else
		state->speed = SPEED_25000;
}

static int axienet_xxv_pcs_config(struct phylink_pcs *pcs, unsigned int neg_mode,
				  phy_interface_t interface,
				  const unsigned long *advertising,
				  bool permit_pause_to_mac)
{
	return 0;
}

static const struct phylink_pcs_ops axienet_xxv_pcs_ops = {
	.pcs_get_state = axienet_xxv_pcs_get_state,
	.pcs_config = axienet_xxv_pcs_config,
};

/**
 * axienet_xxv_get_regs - Dump XXV MAC registers for ethtool
 * @lp: Pointer to the axienet_local structure
 * @data: Buffer for register values (zeroed and sized by the caller)
 */
static void axienet_xxv_get_regs(struct axienet_local *lp, u32 *data)
{
	bool has_gt_status = axienet_xxv_ip_has_gt_status(lp->xxv_ip_version);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(axienet_xxv_reg_dump_offsets); i++) {
		u32 off = axienet_xxv_reg_dump_offsets[i];

		/* The GT registers only exist on the IP versions that report
		 * reset-done. Leave their slots zero on the others so the
		 * dump keeps a fixed layout.
		 */
		if (!has_gt_status && (off == XXV_GT_CTRL_OFFSET ||
				       off == XXV_STAT_GT_OFFSET))
			continue;

		data[i] = axienet_ior(lp, off);
	}
}

static int axienet_10g25g_clk_init(struct axienet_local *lp)
{
	struct device *dev = lp->dev;
	struct clk *ref_clk;
	int ret;

	/* The register, RX and GT DRP clocks are mandatory for MAC+PCS
	 * operation, so fetch them as required.
	 */
	lp->axi_clk = devm_clk_get_enabled(dev, "s_axi");
	if (IS_ERR(lp->axi_clk))
		return dev_err_probe(dev, PTR_ERR(lp->axi_clk),
				     "could not get AXI clock\n");

	lp->misc_clks[0].id = "rx_core";
	lp->misc_clks[1].id = "drp";

	ret = devm_clk_bulk_get_enable(dev, XXV_NUM_MISC_CLOCKS,
				       lp->misc_clks);
	if (ret)
		return dev_err_probe(dev, ret,
				     "could not get/enable XXV clocks\n");

	/* The GT reference clock is usually a fixed oscillator that Linux does
	 * not model, but enable it for boards that describe it as a gated
	 * provider. Without it the GT never reports reset-done.
	 */
	ref_clk = devm_clk_get_optional_enabled(dev, "ref");
	if (IS_ERR(ref_clk))
		return dev_err_probe(dev, PTR_ERR(ref_clk),
				     "could not get/enable GT reference clock\n");

	return 0;
}

const struct axienet_config axienet_10g25g_config = {
	.jumbo = true,
	.sw_padding = true,
	.internal_pcs = true,
	.regs_n = XXV_REGS_N,
	.options = xxvenet_options,
	.clk_init = axienet_10g25g_clk_init,
	.probe_init = axienet_xxv_probe_init,
	.gt_reset = axienet_xxv_gt_reset,
	.mac_init = axienet_xxv_mac_init,
	.get_regs = axienet_xxv_get_regs,
	.phylink_set_caps = axienet_xxv_phylink_set_capabilities,
	.pcs_ops = &axienet_xxv_pcs_ops,
};
