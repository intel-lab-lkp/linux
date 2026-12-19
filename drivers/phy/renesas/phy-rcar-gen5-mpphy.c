// SPDX-License-Identifier: GPL-2.0-only
/*
 * Renesas Multi-Protocol PHY device driver
 *
 * Copyright (C) 2025-2026 Renesas Electronics Corporation
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#include <dt-bindings/phy/phy.h>

#define MPPHY_NUM_CHANNELS			4
#define MPPHY_NUM_PCIE				2

/* Common registers */
#define MPPHY_CMNCNT1				0x80000
#define MPPHY_CMNCNT1_PROT_SEL(ch, mode)	((mode) << (((ch) & 3) * 8))
#define MPPHY_CMNCNT1_PROT_SEL_PCIE0		0
#define MPPHY_CMNCNT1_PROT_SEL_XPCS		1
#define MPPHY_CMNCNT1_PROT_SEL_PCIE1		2
#define MPPHY_CMNCNT1_PROT_SEL_USB3		3
#define MPPHY_CMNCNT2				0x80004

/* Channel register base and offsets */
#define MPPHY_CHAN_BASE(ch)			(0x81000 + (ch) * 0x1000)

#define MPPHY_PXCNTXT1(ch)			(MPPHY_CHAN_BASE(ch) + 0x4)

#define MPPHY_PXCNTXT2(ch)			(MPPHY_CHAN_BASE(ch) + 0x8)

#define MPPHY_PXTEST(ch)			(MPPHY_CHAN_BASE(ch) + 0xc)
#define MPPHY_PXTEST_BIT			BIT(0)

#define MPPHY_PXREFCLK(ch)			(MPPHY_CHAN_BASE(ch) + 0x14)
#define MPPHY_PXREFCLK_VAL_ETH			0x55

#define MPPHY_PXRXREQ1(ch)			(MPPHY_CHAN_BASE(ch) + 0x24)

#define MPPHY_PXRXCNT(ch)			(MPPHY_CHAN_BASE(ch) + 0x38)
#define MPPHY_PXRXCNT_RESET_VAL			0x202

#define MPPHY_PXSRAMCNT(ch)			(MPPHY_CHAN_BASE(ch) + 0x40)
#define SRAM_EXT_LD_DONE			BIT(4)
#define SRAM_INIT_DONE				BIT(5)

#define MPPHY_PXTXREQ(ch)			(MPPHY_CHAN_BASE(ch) + 0x44)

#define MPPHY_PCS0CFGOVRD4(ch)			(MPPHY_CHAN_BASE(ch) + 0x10c)

#define MPPHY_PCS0REG1				0x85000
#define MPPHY_PCS0REG1_VAL			BIT(16)

#define MPPHY_PCS0REG5				0x85010
#define MPPHY_PCS0REG5_CH(ch)			GENMASK(25 + (2 * (ch)), 24 + (2 * (ch)))

/* TCA (Type-C Adapter) Register Offsets within MP-PHY base */
#define TCA_OFFSET(ch)				(0x90000 + (((ch) & 1) ? 0x10000 : 0))
#define TCA_INTR_EN				0x04
#define TCA_INTR_STS				0x08
#define TCA_TCPC				0x14
#define TCA_TCPC_VALID				BIT(4)
#define TCA_TCPC_ORIENTATION_FLIPPED		BIT(3)
#define TCA_TCPC_MUX_CONTRL			GENMASK(2, 0)
#define TCA_TCPC_MUX_CONTRL_NO_CONN		0
#define TCA_TCPC_MUX_CONTRL_USB_CONN		1
#define TCA_PSTATE_1				0x54

/* Firmware update */
#define MPPHY_FW_BASE				0x10000
#define MPPHY_FW_CH_OFFSET			0x20000
#define MPPHY_FW_CH_SIZE			0x10000
#define MPPHY_FW_NAME				"rcar_gen5_mp_phy.bin"

struct mp_phy_chan_priv {
	struct phy			*phy;
	struct mp_phy_priv		*priv;
	unsigned int			ch;
	u8				phy_type;
	bool				initialized;
};

struct mp_phy_priv {
	void __iomem			*base;
	struct device			*dev;
	struct dev_pm_domain_list	*pd_list;
	struct reset_control_bulk_data	resets[MPPHY_NUM_CHANNELS + 1];
	struct clk_bulk_data		*clks;
	int				num_clks;
	const struct firmware		*fw;
	struct regmap			*map;
	struct mp_phy_chan_priv		chan[MPPHY_NUM_CHANNELS];
	u32				cmncnt[2];
	u8				sramcnt[MPPHY_NUM_CHANNELS];
	u8				num_lanes[MPPHY_NUM_PCIE];
};

#define MPPHY_PX_RD_RANGE(n)						\
	regmap_reg_range(MPPHY_PXCNTXT1(n), MPPHY_PXTEST(n)),		\
	regmap_reg_range(MPPHY_PXREFCLK(n), MPPHY_PXREFCLK(n)),		\
	regmap_reg_range(MPPHY_PXRXREQ1(n), MPPHY_PXRXREQ1(n)),		\
	regmap_reg_range(MPPHY_PXRXCNT(n), MPPHY_PXRXCNT(n)),		\
	regmap_reg_range(MPPHY_PXSRAMCNT(n), MPPHY_PXTXREQ(n)),		\
	regmap_reg_range(MPPHY_PCS0CFGOVRD4(n), MPPHY_PCS0CFGOVRD4(n))

static const struct regmap_range mp_phy_readable_range[] = {
	regmap_reg_range(MPPHY_CMNCNT1, MPPHY_CMNCNT2),
	MPPHY_PX_RD_RANGE(0), MPPHY_PX_RD_RANGE(1),
	MPPHY_PX_RD_RANGE(2), MPPHY_PX_RD_RANGE(3),
	regmap_reg_range(MPPHY_PCS0REG1, MPPHY_PCS0REG1),
	regmap_reg_range(MPPHY_PCS0REG5, MPPHY_PCS0REG5),
	regmap_reg_range(TCA_OFFSET(0) + TCA_INTR_EN, TCA_OFFSET(0) + TCA_INTR_STS),
	regmap_reg_range(TCA_OFFSET(0) + TCA_TCPC, TCA_OFFSET(0) + TCA_TCPC),
	regmap_reg_range(TCA_OFFSET(0) + TCA_PSTATE_1, TCA_OFFSET(0) + TCA_PSTATE_1),
	regmap_reg_range(TCA_OFFSET(1) + TCA_INTR_EN, TCA_OFFSET(1) + TCA_INTR_STS),
	regmap_reg_range(TCA_OFFSET(1) + TCA_TCPC, TCA_OFFSET(1) + TCA_TCPC),
	regmap_reg_range(TCA_OFFSET(1) + TCA_PSTATE_1, TCA_OFFSET(1) + TCA_PSTATE_1),
};

static const struct regmap_access_table mp_phy_readable_table = {
	.yes_ranges = mp_phy_readable_range,
	.n_yes_ranges = ARRAY_SIZE(mp_phy_readable_range),
};

#define MPPHY_PX_FW_RANGE(n)						\
	regmap_reg_range(MPPHY_FW_BASE + (n) * MPPHY_FW_CH_OFFSET,	\
			 MPPHY_FW_BASE + (n) * MPPHY_FW_CH_OFFSET + MPPHY_FW_CH_SIZE - 2)

#define MPPHY_PX_WR_RANGE(n)						\
	regmap_reg_range(MPPHY_PXCNTXT1(n), MPPHY_PXTEST(n)),		\
	regmap_reg_range(MPPHY_PXREFCLK(n), MPPHY_PXREFCLK(n)),		\
	regmap_reg_range(MPPHY_PXRXCNT(n), MPPHY_PXRXCNT(n)),		\
	regmap_reg_range(MPPHY_PXSRAMCNT(n), MPPHY_PXTXREQ(n)),		\
	regmap_reg_range(MPPHY_PCS0CFGOVRD4(n), MPPHY_PCS0CFGOVRD4(n))

static const struct regmap_range mp_phy_writeable_range[] = {
	MPPHY_PX_FW_RANGE(0), MPPHY_PX_FW_RANGE(1),
	MPPHY_PX_FW_RANGE(2), MPPHY_PX_FW_RANGE(3),
	regmap_reg_range(MPPHY_CMNCNT1, MPPHY_CMNCNT2),
	MPPHY_PX_WR_RANGE(0), MPPHY_PX_WR_RANGE(1),
	MPPHY_PX_WR_RANGE(2), MPPHY_PX_WR_RANGE(3),
	regmap_reg_range(MPPHY_PCS0REG1, MPPHY_PCS0REG1),
	regmap_reg_range(MPPHY_PCS0REG5, MPPHY_PCS0REG5),
	regmap_reg_range(TCA_OFFSET(0) + TCA_INTR_EN, TCA_OFFSET(0) + TCA_INTR_STS),
	regmap_reg_range(TCA_OFFSET(0) + TCA_TCPC, TCA_OFFSET(0) + TCA_TCPC),
	regmap_reg_range(TCA_OFFSET(0) + TCA_PSTATE_1, TCA_OFFSET(0) + TCA_PSTATE_1),
	regmap_reg_range(TCA_OFFSET(1) + TCA_INTR_EN, TCA_OFFSET(1) + TCA_INTR_STS),
	regmap_reg_range(TCA_OFFSET(1) + TCA_TCPC, TCA_OFFSET(1) + TCA_TCPC),
	regmap_reg_range(TCA_OFFSET(1) + TCA_PSTATE_1, TCA_OFFSET(1) + TCA_PSTATE_1),
};

static const struct regmap_access_table mp_phy_writeable_table = {
	.yes_ranges = mp_phy_writeable_range,
	.n_yes_ranges = ARRAY_SIZE(mp_phy_writeable_range),
};

#define MPPHY_PX_VL_RANGE(n)						\
	regmap_reg_range(MPPHY_PXRXREQ1(n), MPPHY_PXRXREQ1(n)),		\
	regmap_reg_range(MPPHY_PXSRAMCNT(n), MPPHY_PXTXREQ(n))

static const struct regmap_range mp_phy_volatile_range[] = {
	MPPHY_PX_VL_RANGE(0), MPPHY_PX_VL_RANGE(1),
	MPPHY_PX_VL_RANGE(2), MPPHY_PX_VL_RANGE(3),
	regmap_reg_range(TCA_OFFSET(0) + TCA_INTR_STS, TCA_OFFSET(0) + TCA_INTR_STS),
	regmap_reg_range(TCA_OFFSET(0) + TCA_PSTATE_1, TCA_OFFSET(0) + TCA_PSTATE_1),
	regmap_reg_range(TCA_OFFSET(1) + TCA_INTR_STS, TCA_OFFSET(1) + TCA_INTR_STS),
	regmap_reg_range(TCA_OFFSET(1) + TCA_PSTATE_1, TCA_OFFSET(1) + TCA_PSTATE_1),
};

static const struct regmap_access_table mp_phy_volatile_table = {
	.yes_ranges = mp_phy_volatile_range,
	.n_yes_ranges = ARRAY_SIZE(mp_phy_volatile_range),
};

static const struct regmap_config mp_phy_regmap_config = {
	.fast_io	= true,
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= TCA_OFFSET(1) + TCA_PSTATE_1,
	.name		= "mpphy",
	.rd_table	= &mp_phy_readable_table,
	.wr_table	= &mp_phy_writeable_table,
	.volatile_table	= &mp_phy_volatile_table,
	.cache_type	= REGCACHE_NONE,
};

#define CH(type, idx)	{ PHY_TYPE_##type, (idx) }
static const struct {
	struct {
		u8 phy_type;
		u8 mode_idx;
	} ch[MPPHY_NUM_CHANNELS];
	u8 num_lanes[MPPHY_NUM_PCIE];
} mp_phy_valid_configs[] = {
	/* PHY0,1,2,3: PCIe.0 x8 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(PCIE, 0), CH(PCIE, 0) }, { 8, 0 } },
	/* PHY0,1: PCIe.0 x4 , PHY2,3: PCIe.1 x4 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(PCIE, 1), CH(PCIE, 1) }, { 4, 4 } },
	/* PHY0,1: PCIe.0 x4 , PHY2: PCIe.1 x2 , PHY3: USB.1 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(PCIE, 1), CH(USB3, 1) }, { 4, 2 } },
	/* PHY0,1: PCIe.0 x4 , PHY2: PCIe.1 x2 , PHY3: ETH.3 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(PCIE, 1), CH(XPCS, 3) }, { 4, 2 } },
	/* PHY0,1: PCIe.0 x4 , PHY2: USB.0 , PHY3: USB.1 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(USB3, 0), CH(USB3, 1) }, { 4, 0 } },
	/* PHY0,1: PCIe.0 x4 , PHY2: USB.0 , PHY3: ETH.3 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(USB3, 0), CH(XPCS, 3) }, { 4, 0 } },
	/* PHY0,1: PCIe.0 x4 , PHY2: ETH.2 , PHY3: USB.1 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(XPCS, 2), CH(USB3, 1) }, { 4, 0 } },
	/* PHY0,1: PCIe.0 x4 , PHY2: ETH.2 , PHY3: ETH.3 */
	{ { CH(PCIE, 0), CH(PCIE, 0), CH(XPCS, 2), CH(XPCS, 3) }, { 4, 0 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2,3: PCIe.1 x4 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(PCIE, 1), CH(PCIE, 1) }, { 2, 4 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2 PCIe.1 x2 , PHY3: USB.1 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(PCIE, 1), CH(USB3, 1) }, { 2, 2 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2 PCIe.1 x2 , PHY3: ETH.3 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(PCIE, 1), CH(XPCS, 3) }, { 2, 2 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2 USB.0 , PHY3: USB.1 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(USB3, 0), CH(USB3, 1) }, { 2, 0 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2 USB.0 , PHY3: ETH.3 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(USB3, 0), CH(XPCS, 3) }, { 2, 0 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2 ETH.2 , PHY3: USB.1 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(XPCS, 2), CH(USB3, 1) }, { 2, 0 } },
	/* PHY0: PCIe.0 x2 , PHY1: ETH.1 , PHY2 ETH.2 , PHY3: ETH.3 */
	{ { CH(PCIE, 0), CH(XPCS, 1), CH(XPCS, 2), CH(XPCS, 3) }, { 2, 0 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2,3: PCIe.1 x4 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(PCIE, 1), CH(PCIE, 1) }, { 0, 4 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2 PCIe.1 x2 , PHY3: USB.1 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(PCIE, 1), CH(USB3, 1) }, { 0, 2 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2 PCIe.1 x2 , PHY3: ETH.3 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(PCIE, 1), CH(XPCS, 3) }, { 0, 2 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2 USB.0 , PHY3: USB.1 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(USB3, 0), CH(USB3, 1) }, { 0, 0 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2 USB.0 , PHY3: ETH.3 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(USB3, 0), CH(XPCS, 3) }, { 0, 0 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2 ETH.2 , PHY3: USB.1 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(XPCS, 2), CH(USB3, 1) }, { 0, 0 } },
	/* PHY0: ETH.0 , PHY1: ETH.1 , PHY2 ETH.2 , PHY3: ETH.3 */
	{ { CH(XPCS, 0), CH(XPCS, 1), CH(XPCS, 2), CH(XPCS, 3) }, { 0, 0 } },
};

#undef CH

static int mp_phy_reg_wait(struct mp_phy_priv *priv, u32 offs, u32 mask, u32 expected)
{
	u32 val;
	int ret;

	ret = regmap_read_poll_timeout(priv->map, offs, val,
				       (val & mask) == expected,
				       1000, 1000000);
	if (ret) {
		dev_err(priv->dev,
			"Timeout waiting for offset: 0x%x, mask: 0x%x, expected: 0x%x\n",
			offs, mask, expected);
	}

	return ret;
}

static void mp_phy_write_firmware(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;

	for (unsigned int i = 0; i < priv->fw->size; i += 2) {
		writew(get_unaligned_le16(priv->fw->data + i),
		       priv->base + MPPHY_FW_BASE + (MPPHY_FW_CH_OFFSET * chan->ch) + i);
	}
}

static int mp_phy_update_firmware_multi(struct phy *phy,
					unsigned int ch_first, unsigned int ch_last)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	for (unsigned int ch = ch_first; ch <= ch_last; ch++) {
		ret = mp_phy_reg_wait(priv, MPPHY_PXSRAMCNT(ch), SRAM_INIT_DONE, SRAM_INIT_DONE);
		if (ret)
			return ret;
	}

	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		mp_phy_write_firmware(priv->chan[ch].phy);

	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		regmap_set_bits(priv->map, MPPHY_PXSRAMCNT(ch), SRAM_EXT_LD_DONE);

	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		regmap_clear_bits(priv->map, MPPHY_PCS0REG5, MPPHY_PCS0REG5_CH(ch));

	for (unsigned int ch = ch_first; ch <= ch_last; ch++) {
		ret = mp_phy_reg_wait(priv, MPPHY_PXRXREQ1(ch), BIT(1), 0);
		if (ret)
			return ret;
	}

	return 0;
}

static int mp_phy_init_dom_multi(struct mp_phy_priv *priv,
				 unsigned int ch_first, unsigned int ch_last)
{
	unsigned int ch;
	int ret;

	ret = pm_runtime_resume_and_get(priv->dev);
	if (ret < 0) {
		dev_err(priv->dev, "Failed to power on domain for PHY: %pe\n",
			ERR_PTR(ret));
		return ret;
	}

	for (ch = ch_first; ch <= ch_last; ch++) {
		ret = pm_runtime_resume_and_get(priv->pd_list->pd_devs[ch + 1]);
		if (ret < 0) {
			dev_err(priv->dev, "Failed to power on domain for channel %u: %pe\n",
				ch, ERR_PTR(ret));
			goto err_phy;
		}
	}

	for (ch = ch_first; ch <= ch_last; ch++) {
		ret = reset_control_reset(priv->resets[ch + 1].rstc);
		if (ret) {
			dev_err(priv->dev, "Failed to toggle reset for channel %u: %pe\n",
				ch, ERR_PTR(ret));
			goto err_rst;
		}
	}

	return 0;

err_rst:
	for (ch = ch_first; ch <= ch_last; ch++)
		reset_control_assert(priv->resets[ch + 1].rstc);

	ch = ch_last + 1;
err_phy:
	while (ch != ch_first) {
		ch--;
		pm_runtime_put_sync(priv->pd_list->pd_devs[ch + 1]);
	}

	pm_runtime_put(priv->dev);

	return ret;
}

static int mp_phy_exit_dom_multi(struct mp_phy_priv *priv,
				 unsigned int ch_first, unsigned int ch_last)
{
	int ret, rv = 0;

	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		regmap_set_bits(priv->map, MPPHY_PCS0REG5, MPPHY_PCS0REG5_CH(ch));

	for (unsigned int ch = ch_first; ch <= ch_last; ch++) {
		ret = reset_control_assert(priv->resets[ch + 1].rstc);
		if (ret) {
			dev_err(priv->dev, "Failed to assert reset for channel %u: %pe\n",
				ch, ERR_PTR(ret));
			/* Try to stop the hardware, but return error at the end */
			rv = ret;
		}
	}

	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		pm_runtime_put_sync(priv->pd_list->pd_devs[ch + 1]);

	pm_runtime_put(priv->dev);

	return rv;
}

static int mp_phy_validate_pcie4(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;

	if (chan->ch != 0 && chan->ch != 1) {
		dev_err(priv->dev, "Invalid PHY ID %d for PCIe 0 or 1\n", chan->ch);
		return -EINVAL;
	}

	if (priv->num_lanes[chan->ch] != 2 &&
	    priv->num_lanes[chan->ch] != 4 &&
	    priv->num_lanes[chan->ch] != 8) {
		dev_err(priv->dev, "Invalid lane count for PCIe %d\n", chan->ch);
		return -EINVAL;
	}

	return 0;
}

static int mp_phy_validate_usb(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;

	if (chan->ch != 2 && chan->ch != 3) {
		dev_err(priv->dev, "Invalid PHY ID %d for USB 0 or 1\n", chan->ch);
		return -EINVAL;
	}

	return 0;
}

static int mp_phy_validate_xpcs(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;

	if (chan->ch > 3) {
		dev_err(priv->dev, "Invalid PHY ID %d for XPCS\n", chan->ch);
		return -EINVAL;
	}

	return 0;
}

static int mp_phy_validate(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);

	switch (chan->phy_type) {
	case PHY_TYPE_PCIE:
		return mp_phy_validate_pcie4(phy);
	case PHY_TYPE_XPCS:
		return mp_phy_validate_xpcs(phy);
	case PHY_TYPE_USB3:
		return mp_phy_validate_usb(phy);
	default:
		return -EINVAL;
	}
}

static void mp_phy_init_pcie4_ch_req(struct mp_phy_priv *priv,
				     unsigned int ch_first, unsigned int ch_last,
				     const u32 cntxt2, const u32 txreq)
{
	for (unsigned int ch = ch_first; ch <= ch_last; ch++) {
		regmap_set_bits(priv->map, MPPHY_PXCNTXT1(ch), 0x2010002);
		regmap_set_bits(priv->map, MPPHY_PXCNTXT2(ch), cntxt2);
		regmap_set_bits(priv->map, MPPHY_PXTXREQ(ch), txreq);
	}
}

static void mp_phy_init_pcie4_ch_clk(struct mp_phy_priv *priv,
				     unsigned int ch_first, unsigned int ch_last)
{
	for (unsigned int ch = ch_first; ch <= ch_last; ch++) {
		regmap_set_bits(priv->map, MPPHY_PXREFCLK(ch), 0x30);
		regmap_set_bits(priv->map, MPPHY_PXREFCLK(ch), 0x4);
		regmap_set_bits(priv->map, MPPHY_PXREFCLK(ch), 0x1);
	}
}

static void mp_phy_init_pcie4_ch_rst(struct mp_phy_priv *priv,
				     unsigned int ch_first, unsigned int ch_last)
{
	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		regmap_set_bits(priv->map, MPPHY_PXRXCNT(ch), MPPHY_PXRXCNT_RESET_VAL);

	for (unsigned int ch = ch_first; ch <= ch_last; ch++)
		regmap_clear_bits(priv->map, MPPHY_PXRXCNT(ch), MPPHY_PXRXCNT_RESET_VAL);
}

static int mp_phy_init_pcie4(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	switch (priv->num_lanes[chan->ch]) {
	case 2:
		if (chan->ch == 0) {
			ret = mp_phy_init_dom_multi(priv, 0, 0);
			if (ret)
				return ret;

			mp_phy_init_pcie4_ch_req(priv, 0, 0, 0x2020201, 0x80004);
			mp_phy_init_pcie4_ch_clk(priv, 0, 0);
			mp_phy_init_pcie4_ch_rst(priv, 0, 0);
		} else {
			ret = mp_phy_init_dom_multi(priv, 2, 2);
			if (ret)
				return ret;

			mp_phy_init_pcie4_ch_req(priv, 2, 2, 0x2020202, 0x8);
			mp_phy_init_pcie4_ch_clk(priv, 2, 2);
			mp_phy_init_pcie4_ch_rst(priv, 2, 2);
		}
		break;
	case 4:
		if (chan->ch == 0) {
			ret = mp_phy_init_dom_multi(priv, 0, 1);
			if (ret)
				return ret;

			mp_phy_init_pcie4_ch_req(priv, 0, 1, 0x2020201, 0x80008);
			mp_phy_init_pcie4_ch_clk(priv, 0, 1);
			/* No reset pulse here. */
		} else {
			ret = mp_phy_init_dom_multi(priv, 2, 3);
			if (ret)
				return ret;

			mp_phy_init_pcie4_ch_req(priv, 2, 3, 0x2020202, 0x8);
			mp_phy_init_pcie4_ch_clk(priv, 2, 3);
			mp_phy_init_pcie4_ch_rst(priv, 2, 3);
		}
		break;
	case 8:
		ret = mp_phy_init_dom_multi(priv, 0, 3);
		if (ret)
			return ret;

		mp_phy_init_pcie4_ch_req(priv, 0, 0, 0x2020201, 0x8);
		mp_phy_init_pcie4_ch_req(priv, 1, 3, 0x2020202, 0x8);
		/* No clk settings here. */
		mp_phy_init_pcie4_ch_rst(priv, 0, 3);
		break;
	}

	return 0;
}

static int mp_phy_init_usb(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	ret = mp_phy_init_dom_multi(priv, chan->ch, chan->ch);
	if (ret)
		return ret;

	ret = mp_phy_update_firmware_multi(phy, chan->ch, chan->ch);
	if (ret)
		goto err_fw;

	return 0;

err_fw:
	mp_phy_exit_dom_multi(priv, chan->ch, chan->ch);
	return ret;
}

static int mp_phy_init_xpcs(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	ret = mp_phy_init_dom_multi(priv, chan->ch, chan->ch);
	if (ret)
		return ret;

	regmap_write(priv->map, MPPHY_PXRXCNT(chan->ch), MPPHY_PXRXCNT_RESET_VAL);
	regmap_set_bits(priv->map, MPPHY_PXREFCLK(chan->ch), MPPHY_PXREFCLK_VAL_ETH);
	regmap_clear_bits(priv->map, MPPHY_PXRXCNT(chan->ch), MPPHY_PXRXCNT_RESET_VAL);

	ret = mp_phy_update_firmware_multi(phy, chan->ch, chan->ch);
	if (ret)
		goto err_fw;

	regmap_set_bits(priv->map, MPPHY_PXTXREQ(chan->ch), BIT(19) | BIT(3));

	return 0;

err_fw:
	mp_phy_exit_dom_multi(priv, chan->ch, chan->ch);
	return ret;
}

static int mp_phy_init(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	if (chan->initialized)
		return 0;

	ret = mp_phy_validate(phy);
	if (ret)
		return ret;

	switch (chan->phy_type) {
	case PHY_TYPE_PCIE:
		ret = mp_phy_init_pcie4(phy);
		break;
	case PHY_TYPE_USB3:
		ret = mp_phy_init_usb(phy);
		break;
	case PHY_TYPE_XPCS:
		ret = mp_phy_init_xpcs(phy);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	if (ret)
		return ret;

	chan->initialized = true;
	dev_dbg(priv->dev,
		"Channel %d successfully initialized for protocol %d\n",
		chan->ch, chan->phy_type);

	return 0;
}

static int mp_phy_exit(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	if (!chan->initialized)
		return 0;

	ret = mp_phy_validate(phy);
	if (ret)
		return ret;

	chan->initialized = false;

	switch (chan->phy_type) {
	case PHY_TYPE_PCIE:
		return mp_phy_exit_dom_multi(priv, 2 * chan->ch,
					     (2 * chan->ch) + (priv->num_lanes[chan->ch] / 2) - 1);
	case PHY_TYPE_USB3:
		return mp_phy_exit_dom_multi(priv, chan->ch, chan->ch);
	case PHY_TYPE_XPCS:
		return mp_phy_exit_dom_multi(priv, chan->ch, chan->ch);
	default:
		return -EINVAL;
	}
}

static int mp_phy_power_on_pcie4(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	ret = mp_phy_update_firmware_multi(phy, 2 * chan->ch,
					   (2 * chan->ch) + (priv->num_lanes[chan->ch] / 2) - 1);
	if (ret)
		return ret;

	for (unsigned int ch = 2 * chan->ch;
	     ch <= (2 * chan->ch) + (priv->num_lanes[chan->ch] / 2) - 1; ch++) {
		ret = mp_phy_reg_wait(priv, MPPHY_PXTXREQ(ch), BIT(9), 0);
		if (ret) {
			dev_err(priv->dev, "TX ack timeout for channel %u\n", ch);
			return ret;
		}
	}

	return 0;
}

static int mp_phy_power_on_usb(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	ret = mp_phy_reg_wait(priv, TCA_OFFSET(chan->ch) + TCA_PSTATE_1, 0x3, 0x3);
	if (ret)
		return ret;

	regmap_set_bits(priv->map, TCA_OFFSET(chan->ch) + TCA_INTR_EN, 0x3);
	regmap_set_bits(priv->map, TCA_OFFSET(chan->ch) + TCA_TCPC, TCA_TCPC_VALID);
	ret = mp_phy_reg_wait(priv, TCA_OFFSET(chan->ch) + TCA_INTR_STS, 0x1, 0x1);
	if (ret)
		return ret;

	regmap_write(priv->map, TCA_OFFSET(chan->ch) + TCA_INTR_STS, 0x1503);
	regmap_write_bits(priv->map, TCA_OFFSET(chan->ch) + TCA_TCPC,
			  TCA_TCPC_VALID | TCA_TCPC_MUX_CONTRL,
			  TCA_TCPC_VALID |
			  FIELD_PREP(TCA_TCPC_MUX_CONTRL,
				     TCA_TCPC_MUX_CONTRL_USB_CONN));
	ret = mp_phy_reg_wait(priv, TCA_OFFSET(chan->ch) + TCA_INTR_STS, 0x1, 0x1);
	if (ret)
		return ret;

	regmap_write(priv->map, TCA_OFFSET(chan->ch) + TCA_INTR_STS, 0x1503);

	return 0;
}

static int mp_phy_power_on(struct phy *phy)
{
	struct mp_phy_chan_priv *chan = phy_get_drvdata(phy);
	struct mp_phy_priv *priv = chan->priv;
	int ret;

	if (!chan->initialized) {
		dev_err(priv->dev, "Channel %d not initialized\n", chan->ch);
		return -EINVAL;
	}

	ret = mp_phy_validate(phy);
	if (ret)
		return ret;

	/*
	 * The datasheet describes initialization procedure without full
	 * information about the registers. Therefore, the source code is
	 * based on the bare metal code shared by the board team.
	 */
	switch (chan->phy_type) {
	case PHY_TYPE_PCIE:
		return mp_phy_power_on_pcie4(phy);
	case PHY_TYPE_USB3:
		return mp_phy_power_on_usb(phy);
	case PHY_TYPE_XPCS:
		return 0; /* Init did it all. */
	default:
		return -EINVAL;
	}
}

static const struct phy_ops mp_phy_ops = {
	.init		= mp_phy_init,
	.exit		= mp_phy_exit,
	.power_on	= mp_phy_power_on,
	.owner		= THIS_MODULE,
};

static struct phy *mp_phy_xlate(struct device *dev,
				const struct of_phandle_args *args)
{
	struct mp_phy_priv *priv = dev_get_drvdata(dev);
	u32 id;

	if (args->args_count != 2) {
		dev_err(dev, "Invalid args_count: %u\n", args->args_count);
		return ERR_PTR(-EINVAL);
	}

	id = args->args[0];

	if (id >= MPPHY_NUM_CHANNELS) {
		dev_err(dev, "Invalid channel ID: %u\n", id);
		return ERR_PTR(-EINVAL);
	}

	return priv->chan[id].phy;
}

static int mp_phy_parse_dt(struct platform_device *pdev, struct mp_phy_priv *priv)
{
	u32 phy_type[2 * MPPHY_NUM_CHANNELS];
	u32 ext_ref_clk[MPPHY_NUM_CHANNELS];
	u32 out_ref_clk[MPPHY_NUM_CHANNELS];
	struct device *dev = &pdev->dev;
	unsigned int i, prot_sel;
	int ret;

	ret = device_property_read_u32_array(dev, "renesas,phy-type", phy_type, 8);
	if (ret < 0)
		return dev_err_probe(dev, -EINVAL, "Failed to read PHY configuration\n");

	ret = device_property_read_u32_array(dev, "renesas,external-ref-clock",
					     ext_ref_clk, 4);
	if (ret < 0)
		return dev_err_probe(dev, -EINVAL, "Failed to read PHY clock configuration\n");

	ret = device_property_read_u32_array(dev, "renesas,output-repeat-ref-clock",
					     out_ref_clk, 4);
	if (ret < 0)
		return dev_err_probe(dev, -EINVAL, "Failed to read PHY clock out configuration\n");

	/* Test whether the supplied configuration is valid. */
	for (i = 0; i < ARRAY_SIZE(mp_phy_valid_configs); i++) {
		if (phy_type[0] == mp_phy_valid_configs[i].ch[0].phy_type &&
		    phy_type[1] == mp_phy_valid_configs[i].ch[0].mode_idx &&
		    phy_type[2] == mp_phy_valid_configs[i].ch[1].phy_type &&
		    phy_type[3] == mp_phy_valid_configs[i].ch[1].mode_idx &&
		    phy_type[4] == mp_phy_valid_configs[i].ch[2].phy_type &&
		    phy_type[5] == mp_phy_valid_configs[i].ch[2].mode_idx &&
		    phy_type[6] == mp_phy_valid_configs[i].ch[3].phy_type &&
		    phy_type[7] == mp_phy_valid_configs[i].ch[3].mode_idx)
			break;
	}

	if (i == ARRAY_SIZE(mp_phy_valid_configs))
		return dev_err_probe(dev, -EINVAL, "Incorrect PHY configuration\n");

	/* Infer PCIe lane count from renesas,phy-type DT property. */
	priv->num_lanes[0] = mp_phy_valid_configs[i].num_lanes[0];
	priv->num_lanes[1] = mp_phy_valid_configs[i].num_lanes[1];

	priv->cmncnt[0] = 0;
	priv->cmncnt[1] = 0x33330000;	/* All res_{ack,req}_in_sel are 1 */

	for (unsigned int ch = 0; ch < MPPHY_NUM_CHANNELS; ch++) {
		priv->chan[ch].initialized = false;
		priv->chan[ch].priv = priv;
		priv->chan[ch].ch = ch;
		priv->chan[ch].phy_type = phy_type[2 * ch];

		switch (priv->chan[ch].phy_type) {
		case PHY_TYPE_PCIE:
			priv->sramcnt[ch] = 0x3;
			/* Channel 0 or Channel 1 */
			if (phy_type[(2 * ch) + 1] == 0)
				prot_sel = MPPHY_CMNCNT1_PROT_SEL_PCIE0;
			else if (phy_type[(2 * ch) + 1] == 1)
				prot_sel = MPPHY_CMNCNT1_PROT_SEL_PCIE1;
			else
				return -EINVAL;
			break;
		case PHY_TYPE_USB3:
			priv->sramcnt[ch] = 0x9;
			prot_sel = MPPHY_CMNCNT1_PROT_SEL_USB3;
			break;
		case PHY_TYPE_XPCS:
			priv->sramcnt[ch] = 0x0;
			prot_sel = MPPHY_CMNCNT1_PROT_SEL_XPCS;
			break;
		default:	/* Cannot be reached. */
			return -EINVAL;
		}

		priv->cmncnt[0] |= MPPHY_CMNCNT1_PROT_SEL(ch, prot_sel);

		if (ext_ref_clk[ch])
			priv->cmncnt[1] |= BIT(ch * 4);

		if (out_ref_clk[ch])
			priv->cmncnt[1] |= BIT((ch * 4) + 1);
	}

	return 0;
}

static void mp_phy_release_fw(void *fw)
{
	release_firmware(fw);
}

static int mp_phy_request_fw(struct platform_device *pdev, struct mp_phy_priv *priv)
{
	struct device *dev = &pdev->dev;
	int ret;

	ret = request_firmware(&priv->fw, MPPHY_FW_NAME, dev);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, mp_phy_release_fw, (void *)(priv->fw));
	if (ret)
		return ret;

	/* Firmware blob size must be even. */
	if (priv->fw->size % 2) {
		return dev_err_probe(dev, -EINVAL, "Firmware blob size %zu is odd!\n",
				     priv->fw->size);
	}

	/* Firmware blob size must be bounded. */
	if (priv->fw->size > MPPHY_FW_CH_SIZE) {
		return dev_err_probe(dev, -EINVAL, "Firmware blob size %zu too large!\n",
				     priv->fw->size);
	}

	return 0;
}

static int mp_phy_probe(struct platform_device *pdev)
{
	static const char *const pd_names[] = {
		"core", "mpphy0", "mpphy1", "mpphy2", "mpphy3"
	};
	const struct dev_pm_domain_attach_data pd_attach_data = {
		.pd_names = pd_names,
		.num_pd_names = ARRAY_SIZE(pd_names),
		.pd_flags = PD_FLAG_NO_DEV_LINK,
	};
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct mp_phy_priv *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;

	ret = mp_phy_parse_dt(pdev, priv);
	if (ret)
		return ret;

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return dev_err_probe(dev, PTR_ERR(priv->base), "Failed to map PHY registers\n");

	priv->map = devm_regmap_init_mmio(dev, priv->base, &mp_phy_regmap_config);
	if (IS_ERR(priv->map))
		return PTR_ERR(priv->map);

	priv->num_clks = devm_clk_bulk_get_all_enabled(dev, &priv->clks);
	if (priv->num_clks < 0)
		return dev_err_probe(dev, priv->num_clks, "Failed to get PHY clocks\n");

	priv->resets[0].id = "core";
	priv->resets[1].id = "mpphy0";
	priv->resets[2].id = "mpphy1";
	priv->resets[3].id = "mpphy2";
	priv->resets[4].id = "mpphy3";
	ret = devm_reset_control_bulk_get_exclusive(dev, ARRAY_SIZE(priv->resets),
						    priv->resets);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get PHY resets\n");

	ret = mp_phy_request_fw(pdev, priv);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, priv);

	ret = devm_pm_domain_attach_list(dev, &pd_attach_data, &priv->pd_list);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to attach power domains\n");
	if (ret != MPPHY_NUM_CHANNELS + 1)
		return dev_err_probe(dev, -ENODEV, "Failed to attach all power domains\n");

	for (unsigned int ch = 0; ch < MPPHY_NUM_CHANNELS; ch++) {
		priv->chan[ch].phy = devm_phy_create(dev, NULL, &mp_phy_ops);
		if (IS_ERR(priv->chan[ch].phy)) {
			return dev_err_probe(dev, PTR_ERR(priv->chan[ch].phy),
					     "Failed to create PHY %d\n", ch);
		}

		phy_set_drvdata(priv->chan[ch].phy, &(priv->chan[ch]));
	}

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable runtime PM\n");

	provider = devm_of_phy_provider_register(dev, mp_phy_xlate);
	if (IS_ERR(provider)) {
		return dev_err_probe(dev, PTR_ERR(provider),
				     "Failed to register PHY provider\n");
	}

	return 0;
}

static int mp_phy_suspend(struct device *dev)
{
	struct mp_phy_priv *priv = dev_get_drvdata(dev);
	int ret;

	for (unsigned int i = 0; i < MPPHY_NUM_CHANNELS; i++) {
		/* All resets set */
		regmap_set_bits(priv->map, MPPHY_PCS0REG5, MPPHY_PCS0REG5_CH(i));
		regmap_set_bits(priv->map, MPPHY_PXTEST(i), MPPHY_PXTEST_BIT);
	}

	ret = reset_control_assert(priv->resets[0].rstc);
	if (ret) {
		dev_err(dev, "Failed to assert PHY core reset\n");
		return ret;
	}

	pm_runtime_put(priv->pd_list->pd_devs[0]);

	return 0;
}

static int mp_phy_resume(struct device *dev)
{
	struct mp_phy_priv *priv = dev_get_drvdata(dev);
	int ret;

	ret = pm_runtime_resume_and_get(priv->pd_list->pd_devs[0]);
	if (ret < 0) {
		dev_err(dev, "Failed to power on PHY core\n");
		return ret;
	}

	ret = reset_control_reset(priv->resets[0].rstc);
	if (ret) {
		dev_err(dev, "Failed to deassert PHY core reset\n");
		goto err_reset;
	}

	for (unsigned int i = 0; i < MPPHY_NUM_CHANNELS; i++) {
		/* All resets set */
		regmap_set_bits(priv->map, MPPHY_PXTEST(i), MPPHY_PXTEST_BIT);
		regmap_set_bits(priv->map, MPPHY_PCS0REG5, MPPHY_PCS0REG5_CH(i));
		/* Ext loading not set */
		regmap_clear_bits(priv->map, MPPHY_PXSRAMCNT(i), SRAM_EXT_LD_DONE);
	}

	/* Reload configuration */
	regmap_write(priv->map, MPPHY_CMNCNT1, priv->cmncnt[0]);
	regmap_write(priv->map, MPPHY_CMNCNT2, priv->cmncnt[1]);

	for (unsigned int i = 0; i < MPPHY_NUM_CHANNELS; i++) {
		regmap_set_bits(priv->map, MPPHY_PXTEST(i), MPPHY_PXTEST_BIT);
		regmap_write(priv->map, MPPHY_PXSRAMCNT(i), priv->sramcnt[i]);

		if (priv->chan[i].phy_type == PHY_TYPE_XPCS) {
			regmap_write(priv->map, MPPHY_PCS0CFGOVRD4(i), 0xff0ff);
			regmap_write(priv->map, MPPHY_PXCNTXT1(i), 0x180023);
		}

		regmap_clear_bits(priv->map, MPPHY_PXTEST(i), MPPHY_PXTEST_BIT);
	}

	regmap_clear_bits(priv->map, MPPHY_PCS0REG1, MPPHY_PCS0REG1_VAL);

	return 0;

err_reset:
	pm_runtime_put(priv->pd_list->pd_devs[0]);

	return ret;
}

static const struct dev_pm_ops mp_phy_pm_ops = {
	RUNTIME_PM_OPS(mp_phy_suspend, mp_phy_resume, NULL)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static const struct of_device_id mp_phy_of_match[] = {
	{ .compatible = "renesas,rcar-gen5-mpphy" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mp_phy_of_match);

static struct platform_driver mp_phy_driver = {
	.probe	= mp_phy_probe,
	.driver	= {
		.name		= "renesas-mpphy",
		.of_match_table	= mp_phy_of_match,
		.pm		= pm_ptr(&mp_phy_pm_ops),
		.probe_type	= PROBE_PREFER_ASYNCHRONOUS,
	},
};

module_platform_driver(mp_phy_driver);

MODULE_AUTHOR("Thanh Quan");
MODULE_DESCRIPTION("Renesas Multi-Protocol PHY driver");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(MPPHY_FW_NAME);
