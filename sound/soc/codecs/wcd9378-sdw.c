// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 Qualcomm Technologies, Inc.
 * Copyright (c) 2026, Jorijn van der Graaf
 *
 * SoundWire slave driver for the Qualcomm WCD9378 (Tambora) audio codec.
 *
 * The same silicon is fused either SDCA-compliant or not. Both fusings
 * enumerate with the same device ID (mfg 0x0217, part 0x0110) and with
 * SoundWire class ID 0, so there is nothing on the bus to tell them
 * apart and one driver serves both; the qcom,sdca-compliant device
 * property is the discriminator.
 *
 * An SDCA-compliant part is a single slave aggregating both data paths.
 * Its static SDCA topology and its probe live in wcd9378-sdca.c.
 *
 * A part that is not SDCA-compliant splits into an RX and a TX slave,
 * usually on two different masters. Only the TX slave reaches the codec
 * control space - a 32-bit paged SDCA register map - so it owns the
 * codec; the ASoC component and the analog control live in wcd9378.c.
 */

#include <linux/component.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/soundwire/sdw.h>
#include <linux/soundwire/sdw_registers.h>
#include <linux/soundwire/sdw_type.h>
#include <sound/pcm_params.h>

#include "wcd-common.h"
#include "wcd9378-sdca.h"
#include "wcd9378.h"

/*
 * Both fusings enumerate identically, so only the device property tells
 * them apart. The two paths keep unrelated driver data on the device, so
 * this deliberately does not look at drvdata: it is called from callbacks
 * that run for either fusing.
 */
static bool wcd9378_is_sdca(struct device *dev)
{
	return device_property_read_bool(dev, "qcom,sdca-compliant");
}

#define WCD9378_SDW_CH(id, pn, cmask, mmask)	\
	[id] = {				\
		.port_num = pn,			\
		.ch_mask = cmask,		\
		.master_ch_mask = mmask,	\
	}

/*
 * Each ADC sits alone on its own TX device port (channel 1); by default
 * they land on channels 1/2/3 of the same master port. The DMIC and
 * MBHC channels share device ports, so each picks its channel within
 * the shared port.
 */
static const struct wcd_sdw_ch_info wcd9378_sdw_tx_ch_info[] = {
	WCD9378_SDW_CH(WCD9378_ADC1, WCD9378_ADC_1_PORT, BIT(0), BIT(0)),
	WCD9378_SDW_CH(WCD9378_ADC2, WCD9378_ADC_2_PORT, BIT(0), BIT(1)),
	WCD9378_SDW_CH(WCD9378_ADC3, WCD9378_ADC_3_PORT, BIT(0), BIT(2)),
	WCD9378_SDW_CH(WCD9378_DMIC0, WCD9378_DMIC_0_1_MBHC_PORT, BIT(2), BIT(0)),
	WCD9378_SDW_CH(WCD9378_DMIC1, WCD9378_DMIC_0_1_MBHC_PORT, BIT(3), BIT(1)),
	WCD9378_SDW_CH(WCD9378_MBHC, WCD9378_DMIC_0_1_MBHC_PORT, BIT(2), BIT(2)),
	WCD9378_SDW_CH(WCD9378_DMIC2, WCD9378_DMIC_2_5_PORT, BIT(0), BIT(2)),
	WCD9378_SDW_CH(WCD9378_DMIC3, WCD9378_DMIC_2_5_PORT, BIT(1), BIT(3)),
	WCD9378_SDW_CH(WCD9378_DMIC4, WCD9378_DMIC_2_5_PORT, BIT(2), BIT(0)),
	WCD9378_SDW_CH(WCD9378_DMIC5, WCD9378_DMIC_2_5_PORT, BIT(3), BIT(1)),
};

static const struct wcd_sdw_ch_info wcd9378_sdw_rx_ch_info[] = {
	WCD9378_SDW_CH(WCD9378_HPH_L, WCD9378_HPH_PORT, BIT(0), BIT(0)),
	WCD9378_SDW_CH(WCD9378_HPH_R, WCD9378_HPH_PORT, BIT(1), BIT(1)),
	WCD9378_SDW_CH(WCD9378_CLSH, WCD9378_CLSH_PORT, BIT(0), BIT(0)),
	WCD9378_SDW_CH(WCD9378_COMP_L, WCD9378_COMP_PORT, BIT(0), BIT(0)),
	WCD9378_SDW_CH(WCD9378_COMP_R, WCD9378_COMP_PORT, BIT(1), BIT(1)),
	WCD9378_SDW_CH(WCD9378_LO, WCD9378_LO_PORT, BIT(0), BIT(0)),
	WCD9378_SDW_CH(WCD9378_DSD_L, WCD9378_DSD_PORT, BIT(0), BIT(0)),
	WCD9378_SDW_CH(WCD9378_DSD_R, WCD9378_DSD_PORT, BIT(1), BIT(1)),
};

static struct sdw_dpn_prop wcd9378_dpn_prop[WCD9378_MAX_SWR_PORTS] = {
	{
		.num = 1,
		.type = SDW_DPN_SIMPLE,
		.min_ch = 1,
		.max_ch = 8,
		.simple_ch_prep_sm = true,
	}, {
		.num = 2,
		.type = SDW_DPN_SIMPLE,
		.min_ch = 1,
		.max_ch = 4,
		.simple_ch_prep_sm = true,
	}, {
		.num = 3,
		.type = SDW_DPN_SIMPLE,
		.min_ch = 1,
		.max_ch = 4,
		.simple_ch_prep_sm = true,
	}, {
		.num = 4,
		.type = SDW_DPN_SIMPLE,
		.min_ch = 1,
		.max_ch = 4,
		.simple_ch_prep_sm = true,
	}, {
		.num = 5,
		.type = SDW_DPN_SIMPLE,
		.min_ch = 1,
		.max_ch = 4,
		.simple_ch_prep_sm = true,
	}
};

int wcd9378_sdw_hw_params(struct wcd9378_sdw_priv *wcd,
			  struct snd_pcm_substream *substream,
			  struct snd_pcm_hw_params *params,
			  struct snd_soc_dai *dai)
{
	struct sdw_port_config port_config[WCD9378_MAX_SWR_PORTS];
	unsigned long ch_mask;
	int i, j;

	wcd->sconfig.ch_count = 1;
	wcd->active_ports = 0;
	for (i = 0; i < WCD9378_MAX_SWR_PORTS; i++) {
		ch_mask = wcd->port_config[i].ch_mask;
		if (!ch_mask)
			continue;

		for_each_set_bit(j, &ch_mask, 4)
			wcd->sconfig.ch_count++;

		port_config[wcd->active_ports] = wcd->port_config[i];
		wcd->active_ports++;
	}

	wcd->sconfig.bps = 1;
	wcd->sconfig.frame_rate = params_rate(params);
	wcd->sconfig.direction = wcd->is_tx ? SDW_DATA_DIR_TX : SDW_DATA_DIR_RX;
	wcd->sconfig.type = SDW_STREAM_PCM;

	return sdw_stream_add_slave(wcd->sdev, &wcd->sconfig,
				    &port_config[0], wcd->active_ports,
				    wcd->sruntime);
}

/*
 * The slave ops are per driver rather than per device, so each callback
 * below dispatches on the fusing. The SDCA path only needs .read_prop;
 * for the rest it behaves as it did when it had no callback at all,
 * which the bus core treats the same as a callback returning 0.
 */
static int wcd9378_read_prop(struct sdw_slave *slave)
{
	if (wcd9378_is_sdca(&slave->dev))
		return wcd9378_sdca_read_prop(slave);

	/* The non-SDCA path sets its properties from probe(). */
	return 0;
}

static int wcd9378_update_status(struct sdw_slave *slave,
				 enum sdw_slave_status status)
{
	if (wcd9378_is_sdca(&slave->dev))
		return 0;

	return wcd_update_status(slave, status);
}

/*
 * Handle a SoundWire out-of-band interrupt event by triggering the
 * first irq of the slave_irq domain, which is then handled by the
 * regmap_irq threaded irq.
 */
static int wcd9378_interrupt_callback(struct sdw_slave *slave,
				      struct sdw_slave_intr_status *status)
{
	struct wcd9378_sdw_priv *wcd;

	if (wcd9378_is_sdca(&slave->dev))
		return 0;

	wcd = dev_get_drvdata(&slave->dev);

	return wcd_interrupt_callback(slave, wcd->slave_irq,
				      WCD9378_SWRS_SCP_SDCA_INTSTAT_1,
				      WCD9378_SWRS_SCP_SDCA_INTSTAT_2,
				      WCD9378_SWRS_SCP_SDCA_INTSTAT_3);
}

static int wcd9378_bus_config(struct sdw_slave *slave,
			      struct sdw_bus_params *params)
{
	if (wcd9378_is_sdca(&slave->dev))
		return 0;

	return wcd_bus_config(slave, params);
}

static const struct sdw_slave_ops wcd9378_slave_ops = {
	.read_prop = wcd9378_read_prop,
	.update_status = wcd9378_update_status,
	.interrupt_callback = wcd9378_interrupt_callback,
	.bus_config = wcd9378_bus_config,
};

static const struct reg_default wcd9378_defaults[] = {
	{ WCD9378_ANA_BIAS,			0x00 },
	{ WCD9378_ANA_TX_CH1,			0x20 },
	{ WCD9378_ANA_TX_CH2,			0x00 },
	{ WCD9378_ANA_TX_CH3,			0x20 },
	{ WCD9378_ANA_TX_CH3_HPF,		0x00 },
	{ WCD9378_ANA_MICB2_RAMP,		0x00 },
	{ WCD9378_BIAS_VBG_FINE_ADJ,		0x55 },
	{ WCD9378_MBHC_CTL_SPARE_1,		0x02 },
	{ WCD9378_MICB1_TEST_CTL_2,		0x00 },
	{ WCD9378_MICB2_TEST_CTL_2,		0x00 },
	{ WCD9378_MICB3_TEST_CTL_2,		0x80 },
	{ WCD9378_TX_COM_TXFE_DIV_CTL,		0x22 },
	{ WCD9378_SLEEP_CTL,			0x16 },
	{ WCD9378_TX_NEW_CH12_MUX,		0x11 },
	{ WCD9378_TX_NEW_CH34_MUX,		0x23 },
	{ WCD9378_TOP_CLK_CFG,			0x00 },
	{ WCD9378_CDC_COMP_CTL_0,		0x00 },
	{ WCD9378_CDC_ANA_TX_CLK_CTL,		0x0e },
	{ WCD9378_CDC_AMIC_CTL,			0x07 },
	{ WCD9378_PDM_WD_CTL0,			0x0f },
	{ WCD9378_PDM_WD_CTL1,			0x0f },
	{ WCD9378_PLATFORM_CTL,			0x01 },
	{ WCD9378_SYS_USAGE_CTRL,		0x00 },
	{ WCD9378_HPH_UP_T0,			0x02 },
	{ WCD9378_HPH_UP_T9,			0x02 },
	{ WCD9378_HPH_DN_T0,			0x05 },
	{ WCD9378_MICB_REMAP_TABLE_VAL_3,	0x00 },
	{ WCD9378_MICB_REMAP_TABLE_VAL_4,	0x00 },
	{ WCD9378_MICB_REMAP_TABLE_VAL_5,	0x00 },
	{ WCD9378_SM0_MB_SEL,			0x00 },
	{ WCD9378_SM1_MB_SEL,			0x00 },
	{ WCD9378_SM2_MB_SEL,			0x00 },
	{ WCD9378_MB_PULLUP_EN,			0x00 },
	{ WCD9378_SMP_AMP_FUNC_ACT,		0x00 },
	{ WCD9378_CMT_GRP_MASK,			0x00 },
	{ WCD9378_SMP_JACK_IT31_MICB,		0x00 },
	{ WCD9378_SMP_JACK_IT31_USAGE,		0x03 },
	{ WCD9378_SMP_JACK_PDE34_REQ_PS,	0x03 },
	{ WCD9378_SMP_JACK_FUNC_ACT,		0x00 },
	{ WCD9378_SMP_MIC_IT11_MICB(0),		0x00 },
	{ WCD9378_SMP_MIC_IT11_USAGE(0),	0x03 },
	{ WCD9378_SMP_MIC_PDE11_REQ_PS(0),	0x03 },
	{ WCD9378_SMP_MIC_FUNC_ACT(0),		0x00 },
	{ WCD9378_SMP_MIC_IT11_MICB(1),		0x00 },
	{ WCD9378_SMP_MIC_IT11_USAGE(1),	0x03 },
	{ WCD9378_SMP_MIC_PDE11_REQ_PS(1),	0x03 },
	{ WCD9378_SMP_MIC_FUNC_ACT(1),		0x00 },
	{ WCD9378_SMP_MIC_IT11_MICB(2),		0x00 },
	{ WCD9378_SMP_MIC_IT11_USAGE(2),	0x03 },
	{ WCD9378_SMP_MIC_PDE11_REQ_PS(2),	0x03 },
	{ WCD9378_SMP_MIC_FUNC_ACT(2),		0x00 },
	/* All SDCA interrupts are disabled out of reset; regmap-irq owns these */
	{ WCD9378_SWRS_SCP_SDCA_INTMASK_1,	0x00 },
	{ WCD9378_SWRS_SCP_SDCA_INTMASK_2,	0x00 },
	{ WCD9378_SWRS_SCP_SDCA_INTMASK_3,	0x00 },
	{ WCD9378_SWRS_SCP_SDCA_INTRTYPE_1,	0x00 },
	{ WCD9378_SWRS_SCP_SDCA_INTRTYPE_2,	0x00 },
	{ WCD9378_SWRS_SCP_SDCA_INTRTYPE_3,	0x00 },
};

static bool wcd9378_rdwr_register(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case WCD9378_ANA_BIAS:
	case WCD9378_ANA_RX_SUPPLIES:
	case WCD9378_ANA_HPH:
	case WCD9378_ANA_TX_CH1:
	case WCD9378_ANA_TX_CH2:
	case WCD9378_ANA_TX_CH3:
	case WCD9378_ANA_TX_CH3_HPF:
	case WCD9378_ANA_MICB2_RAMP:
	case WCD9378_BIAS_VBG_FINE_ADJ:
	case WCD9378_MBHC_CTL_SPARE_1:
	case WCD9378_MICB1_TEST_CTL_2:
	case WCD9378_MICB2_TEST_CTL_2:
	case WCD9378_MICB3_TEST_CTL_2:
	case WCD9378_TX_COM_TXFE_DIV_CTL:
	case WCD9378_CLASSH_MODE_2:
	case WCD9378_CLASSH_MODE_3:
	case WCD9378_FLYBACK_VNEG_CTRL_1:
	case WCD9378_FLYBACK_VNEG_CTRL_4:
	case WCD9378_FLYBACK_VNEGDAC_CTRL_2:
	case WCD9378_RX_BIAS_HPH_LOWPOWER:
	case WCD9378_RX_BIAS_FLYB_BUFF:
	case WCD9378_HPH_PA_CTL1:
	case WCD9378_SLEEP_CTL:
	case WCD9378_TX_NEW_CH12_MUX:
	case WCD9378_TX_NEW_CH34_MUX:
	case WCD9378_HPH_RDAC_GAIN_CTL:
	case WCD9378_HPH_RDAC_HD2_CTL_L:
	case WCD9378_HPH_RDAC_HD2_CTL_R:
	case WCD9378_HPH_NEW_INT_PA_MISC2:
	case WCD9378_HPH_RDAC_TIMER1:
	case WCD9378_HPH_RDAC_CLK_CTL1:
	case WCD9378_CP_CP_DTOP_CTRL_14:
	case WCD9378_CDC_HPH_GAIN_CTL:
	case WCD9378_TOP_CLK_CFG:
	case WCD9378_CDC_COMP_CTL_0:
	case WCD9378_CDC_ANA_TX_CLK_CTL:
	case WCD9378_CDC_AMIC_CTL:
	case WCD9378_PDM_WD_CTL0:
	case WCD9378_PDM_WD_CTL1:
	case WCD9378_PLATFORM_CTL:
	case WCD9378_SYS_USAGE_CTRL:
	case WCD9378_FU42_MUTE_CH1_CN:
	case WCD9378_FU42_MUTE_CH2_CN:
	case WCD9378_FU42_CH_VOL_CH1_MSB:
	case WCD9378_FU42_CH_VOL_CH1_LSB:
	case WCD9378_FU42_CH_VOL_CH2_MSB:
	case WCD9378_FU42_CH_VOL_CH2_LSB:
	case WCD9378_HPH_UP_T0:
	case WCD9378_HPH_UP_T7:
	case WCD9378_HPH_UP_T9:
	case WCD9378_HPH_DN_T0:
	case WCD9378_HPH_DN_T1:
	case WCD9378_MICB_REMAP_TABLE_VAL_3:
	case WCD9378_MICB_REMAP_TABLE_VAL_4:
	case WCD9378_MICB_REMAP_TABLE_VAL_5:
	case WCD9378_SM0_MB_SEL:
	case WCD9378_SM1_MB_SEL:
	case WCD9378_SM2_MB_SEL:
	case WCD9378_MB_PULLUP_EN:
	case WCD9378_SMP_AMP_FUNC_STAT:
	case WCD9378_SMP_AMP_FUNC_ACT:
	case WCD9378_CMT_GRP_MASK:
	case WCD9378_SMP_JACK_IT31_MICB:
	case WCD9378_SMP_JACK_IT31_USAGE:
	case WCD9378_SMP_JACK_PDE34_REQ_PS:
	case WCD9378_SMP_JACK_FUNC_STAT:
	case WCD9378_SMP_JACK_FUNC_ACT:
	case WCD9378_IT41_USAGE:
	case WCD9378_PDE47_REQ_PS:
	case WCD9378_FU42_MUTE_CH1:
	case WCD9378_FU42_MUTE_CH2:
	case WCD9378_SMP_MIC_IT11_MICB(0):
	case WCD9378_SMP_MIC_IT11_USAGE(0):
	case WCD9378_SMP_MIC_PDE11_REQ_PS(0):
	case WCD9378_SMP_MIC_FUNC_STAT(0):
	case WCD9378_SMP_MIC_FUNC_ACT(0):
	case WCD9378_SMP_MIC_IT11_MICB(1):
	case WCD9378_SMP_MIC_IT11_USAGE(1):
	case WCD9378_SMP_MIC_PDE11_REQ_PS(1):
	case WCD9378_SMP_MIC_FUNC_STAT(1):
	case WCD9378_SMP_MIC_FUNC_ACT(1):
	case WCD9378_SMP_MIC_IT11_MICB(2):
	case WCD9378_SMP_MIC_IT11_USAGE(2):
	case WCD9378_SMP_MIC_PDE11_REQ_PS(2):
	case WCD9378_SMP_MIC_FUNC_STAT(2):
	case WCD9378_SMP_MIC_FUNC_ACT(2):
	case WCD9378_SWRS_SCP_SDCA_INTMASK_1:
	case WCD9378_SWRS_SCP_SDCA_INTMASK_2:
	case WCD9378_SWRS_SCP_SDCA_INTMASK_3:
	case WCD9378_SWRS_SCP_SDCA_INTSTAT_1:
	case WCD9378_SWRS_SCP_SDCA_INTSTAT_2:
	case WCD9378_SWRS_SCP_SDCA_INTSTAT_3:
	case WCD9378_SWRS_SCP_SDCA_INTRTYPE_1:
	case WCD9378_SWRS_SCP_SDCA_INTRTYPE_2:
	case WCD9378_SWRS_SCP_SDCA_INTRTYPE_3:
		return true;
	}

	return false;
}

static bool wcd9378_volatile_register(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case WCD9378_FUNC_EXT_ID_0:
	case WCD9378_FUNC_EXT_ID_1:
	case WCD9378_FUNC_EXT_VER:
	case WCD9378_FUNC_STAT:
	case WCD9378_DEV_MANU_ID_0:
	case WCD9378_DEV_MANU_ID_1:
	case WCD9378_DEV_PART_ID_0:
	case WCD9378_DEV_PART_ID_1:
	case WCD9378_DEV_VER:
	case WCD9378_EFUSE_REG_16:
	case WCD9378_EFUSE_REG_29:
	case WCD9378_SEQ_TX0_STAT:
	case WCD9378_SEQ_TX1_STAT:
	case WCD9378_SEQ_TX2_STAT:
	case WCD9378_SMP_AMP_FUNC_STAT:
	case WCD9378_SMP_JACK_FUNC_STAT:
	case WCD9378_SMP_JACK_PDE34_ACT_PS:
	case WCD9378_PDE47_ACT_PS:
	case WCD9378_SMP_MIC_FUNC_STAT(0):
	case WCD9378_SMP_MIC_FUNC_STAT(1):
	case WCD9378_SMP_MIC_FUNC_STAT(2):
	case WCD9378_SMP_MIC_OT10_USAGE(0):
	case WCD9378_SMP_MIC_PDE11_ACT_PS(0):
	case WCD9378_SMP_MIC_OT10_USAGE(1):
	case WCD9378_SMP_MIC_PDE11_ACT_PS(1):
	case WCD9378_SMP_MIC_OT10_USAGE(2):
	case WCD9378_SMP_MIC_PDE11_ACT_PS(2):
	/* RW1C -- writing 1 clears the pending bit */
	case WCD9378_SWRS_SCP_SDCA_INTSTAT_1:
	case WCD9378_SWRS_SCP_SDCA_INTSTAT_2:
	case WCD9378_SWRS_SCP_SDCA_INTSTAT_3:
		return true;
	}

	return false;
}

static bool wcd9378_readable_register(struct device *dev, unsigned int reg)
{
	if (wcd9378_volatile_register(dev, reg))
		return true;

	return wcd9378_rdwr_register(dev, reg);
}

static const struct regmap_config wcd9378_regmap_config = {
	.name = "wcd9378_csr",
	.reg_bits = 32,
	.val_bits = 8,
	.cache_type = REGCACHE_MAPLE,
	.reg_defaults = wcd9378_defaults,
	.num_reg_defaults = ARRAY_SIZE(wcd9378_defaults),
	.max_register = WCD9378_MAX_REGISTER,
	.readable_reg = wcd9378_readable_register,
	.writeable_reg = wcd9378_rdwr_register,
	.volatile_reg = wcd9378_volatile_register,
};

static int wcd9378_sdw_probe(struct sdw_slave *pdev,
			     const struct sdw_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct wcd9378_sdw_priv *wcd;
	unsigned int num_ports;
	int ret;

	/* An SDCA-compliant part is one slave and brings its own topology. */
	if (wcd9378_is_sdca(dev))
		return wcd9378_sdca_probe(pdev, id);

	wcd = devm_kzalloc(dev, sizeof(*wcd), GFP_KERNEL);
	if (!wcd)
		return -ENOMEM;

	/*
	 * Only the TX slave reaches the codec control register space, so it
	 * is the one that references its RX peer and owns the codec.
	 */
	wcd->is_tx = of_property_present(dev->of_node, "qcom,rx-device");

	if (wcd->is_tx)
		num_ports = WCD9378_MAX_TX_SWR_PORTS;
	else
		num_ports = WCD9378_MAX_SWR_PORTS;

	/* Port map index starts at 0, however the data ports start at index 1 */
	ret = of_property_read_u32_array(dev->of_node, "qcom,port-mapping",
					 &pdev->m_port_map[1], num_ports);
	if (ret < 0)
		dev_info(dev, "Error getting static port mapping for %s (%d)\n",
			 wcd->is_tx ? "TX" : "RX", ret);

	wcd->sdev = pdev;
	dev_set_drvdata(dev, wcd);

	/*
	 * SDW_SCP_INT1_IMPL_DEF is the only route by which the bus core
	 * notifies this driver: the part enumerates with class_id 0, so the
	 * core never reads SDW_DP0_INT and the SDCA cascade is invisible to
	 * it. Without IMPL_DEF the SDCA interrupt status is never cleared and
	 * the slave re-asserts Alert forever.
	 */
	pdev->prop.scp_int1_mask = SDW_SCP_INT1_IMPL_DEF |
				   SDW_SCP_INT1_BUS_CLASH | SDW_SCP_INT1_PARITY;
	pdev->prop.lane_control_support = true;
	pdev->prop.simple_clk_stop_capable = true;
	/* The SDCA control space sits above the 16-bit address range */
	pdev->prop.paging_support = true;
	/*
	 * WCD9378 enumerates with SoundWire class_id 0 (non-SDCA ID) even though
	 * it uses SDCA control. The core only programs SDW_SCP_BUS_CLOCK_BASE /
	 * SDW_SCP_BUSCLOCK_SCALE when (class_id != 0 || clock_reg_supported).
	 * Without this the slave's clock base/scale is never programmed, the
	 * slave desyncs from the v2.x master, and the master raises a continuous
	 * MASTER_CLASH_DET storm on the control channel. Declare clock-register
	 * support so the core programs base/scale (needs bus prop.mclk_freq set).
	 */
	pdev->prop.clock_reg_supported = true;

	if (wcd->is_tx) {
		pdev->prop.source_ports = GENMASK(WCD9378_MAX_TX_SWR_PORTS, 1);
		pdev->prop.src_dpn_prop = wcd9378_dpn_prop;
		wcd->ch_info = wcd9378_sdw_tx_ch_info;
		pdev->prop.wake_capable = true;

		wcd->regmap = devm_regmap_init_sdw(pdev, &wcd9378_regmap_config);
		if (IS_ERR(wcd->regmap))
			return dev_err_probe(dev, PTR_ERR(wcd->regmap),
					     "Regmap init failed\n");

		/* Start in cache-only until device is enumerated */
		regcache_cache_only(wcd->regmap, true);
	} else {
		pdev->prop.sink_ports = GENMASK(WCD9378_MAX_SWR_PORTS, 1);
		pdev->prop.sink_dpn_prop = wcd9378_dpn_prop;
		wcd->ch_info = wcd9378_sdw_rx_ch_info;
	}

	/*
	 * The codec has no top-level device of its own: the TX slave owns
	 * the codec resources and aggregates the RX slave, which joins as
	 * a plain component.
	 */
	if (wcd->is_tx)
		return wcd9378_tx_master_probe(dev, wcd);

	return component_add(dev, &wcd_sdw_component_ops);
}

static void wcd9378_sdw_remove(struct sdw_slave *pdev)
{
	struct device *dev = &pdev->dev;
	struct wcd9378_sdw_priv *wcd;

	if (wcd9378_is_sdca(dev)) {
		wcd9378_sdca_remove(pdev);
		return;
	}

	wcd = dev_get_drvdata(dev);

	if (wcd->is_tx) {
		wcd9378_tx_master_remove(dev);
		return;
	}

	/*
	 * Runtime PM for the RX slave is enabled in wcd-common's component
	 * bind and disabled in its unbind, which this component_del()
	 * triggers when the aggregate device tears down.
	 */
	component_del(dev, &wcd_sdw_component_ops);
}

static const struct sdw_device_id wcd9378_sdw_id[] = {
	SDW_SLAVE_ENTRY(0x0217, 0x0110, 0),
	{ },
};
MODULE_DEVICE_TABLE(sdw, wcd9378_sdw_id);

static int wcd9378_runtime_suspend(struct device *dev)
{
	struct wcd9378_sdw_priv *wcd;

	if (wcd9378_is_sdca(dev))
		return wcd9378_sdca_runtime_suspend(dev);

	wcd = dev_get_drvdata(dev);

	if (wcd->regmap) {
		regcache_cache_only(wcd->regmap, true);
		regcache_mark_dirty(wcd->regmap);
	}

	return 0;
}

static int wcd9378_runtime_resume(struct device *dev)
{
	struct wcd9378_sdw_priv *wcd;

	if (wcd9378_is_sdca(dev))
		return wcd9378_sdca_runtime_resume(dev);

	wcd = dev_get_drvdata(dev);

	if (wcd->regmap) {
		regcache_cache_only(wcd->regmap, false);
		regcache_sync(wcd->regmap);
	}

	return 0;
}

/*
 * The non-SDCA path has nothing to do across a system sleep: the TX
 * slave is held runtime-active for the lifetime of the component and
 * the register cache is restored by the bus core re-enumerating the
 * slave, so these are no-ops for it.
 */
static int wcd9378_system_suspend(struct device *dev)
{
	if (wcd9378_is_sdca(dev))
		return wcd9378_sdca_system_suspend(dev);

	return 0;
}

static int wcd9378_system_resume(struct device *dev)
{
	if (wcd9378_is_sdca(dev))
		return wcd9378_sdca_system_resume(dev);

	return 0;
}

static const struct dev_pm_ops wcd9378_sdw_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(wcd9378_system_suspend, wcd9378_system_resume)
	RUNTIME_PM_OPS(wcd9378_runtime_suspend, wcd9378_runtime_resume, NULL)
};

static struct sdw_driver wcd9378_sdw_driver = {
	.probe = wcd9378_sdw_probe,
	.remove = wcd9378_sdw_remove,
	.ops = &wcd9378_slave_ops,
	.id_table = wcd9378_sdw_id,
	.driver = {
		.name = "wcd9378",
		.pm = pm_ptr(&wcd9378_sdw_pm_ops),
	}
};
module_sdw_driver(wcd9378_sdw_driver);

MODULE_DESCRIPTION("Qualcomm WCD9378 (Tambora) SoundWire codec");
MODULE_AUTHOR("Qualcomm Technologies, Inc.");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("SND_SOC_SDCA");
MODULE_IMPORT_NS("SND_SOC_SDCA_CLASS");
