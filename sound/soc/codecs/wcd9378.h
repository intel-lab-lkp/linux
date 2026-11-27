/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026, Jorijn van der Graaf
 * Copyright (c) 2026 Qualcomm Technologies, Inc.
 *
 * Register map for the Qualcomm WCD9378 audio codec.
 *
 * The codec exposes its control registers in the SoundWire SDCA control
 * address space (bit 30 set, SDCA function number in bits 25:22), accessed
 * through the TX SoundWire slave. The analog core registers (function 0,
 * implementation-defined region at +0x180000) are layout-compatible with
 * the WCD937x family; on top of that the chip adds SDCA functions
 * (SmartMIC0/1/2, SmartJACK, SmartAMP) whose sequencers drive the analog
 * power-up autonomously.
 */

#ifndef __WCD9378_H__
#define __WCD9378_H__

#include <linux/regmap.h>
#include <linux/soundwire/sdw.h>
#include <linux/soundwire/sdw_type.h>
#include <sound/soc.h>

/* SDCA function 0 (extension unit): device identity */
#define WCD9378_FUNC_EXT_ID_0			0x40000048
#define WCD9378_FUNC_EXT_ID_1			0x40000049
#define WCD9378_FUNC_EXT_VER			0x40000050
#define WCD9378_FUNC_STAT			0x40080000

/*
 * FUNC_STAT sticky (write-1-to-clear) bits are everything except the
 * live FUNCTION_BUSY flag, as in sound/soc/sdca.
 */
#define WCD9378_FUNC_STAT_STICKY_MASK		((u8)~SDCA_CTL_ENTITY_0_FUNCTION_BUSY)
#define WCD9378_DEV_MANU_ID_0			0x40100060
#define WCD9378_DEV_MANU_ID_1			0x40100061
#define WCD9378_DEV_PART_ID_0			0x40100068
#define WCD9378_DEV_PART_ID_1			0x40100069
#define WCD9378_DEV_VER				0x40100070

/* Analog core (WCD937x-compatible layout), function 0 + 0x180000 */
#define WCD9378_ANA_PAGE			0x40180000
#define WCD9378_ANA_BIAS			0x40180001
#define WCD9378_ANA_BIAS_ANALOG_BIAS_EN		BIT(7)
#define WCD9378_ANA_BIAS_PRECHRG_EN		BIT(6)
#define WCD9378_ANA_RX_SUPPLIES			0x40180008
#define WCD9378_ANA_HPH				0x40180009
#define WCD9378_ANA_TX_CH1			0x4018000e
#define WCD9378_ANA_TX_CH2			0x4018000f
#define WCD9378_ANA_TX_CH2_HPF1_INIT		BIT(6)
#define WCD9378_ANA_TX_CH2_HPF2_INIT		BIT(5)
#define WCD9378_ANA_TX_CH3			0x40180010
#define WCD9378_ANA_TX_CH3_HPF			0x40180011
#define WCD9378_ANA_TX_CH3_HPF3_INIT		BIT(6)
#define WCD9378_ANA_MICB1			0x40180022
#define WCD9378_ANA_MICB2			0x40180023
#define WCD9378_ANA_MICB2_RAMP			0x40180024
#define WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK	GENMASK(4, 2)
#define WCD9378_ANA_MICB2_RAMP_EN		BIT(7)
#define WCD9378_ANA_MICB3			0x40180025
#define WCD9378_BIAS_VBG_FINE_ADJ		0x40180029
#define WCD9378_MBHC_CTL_SPARE_1		0x40180058
#define WCD9378_MICB1_TEST_CTL_2		0x4018006c
#define WCD9378_MICB2_TEST_CTL_2		0x4018006f
#define WCD9378_MICB3_TEST_CTL_2		0x40180072
#define WCD9378_TX_COM_TXFE_DIV_CTL		0x4018007b
#define WCD9378_TX_COM_TXFE_DIV_SEQ_BYPASS	BIT(7)
/* Class-H supply control, driven by wcd-clsh-v2 */
#define WCD9378_CLASSH_MODE_2			0x40180098
#define WCD9378_CLASSH_MODE_3			0x40180099
#define WCD9378_FLYBACK_VNEG_CTRL_1		0x401800a5
#define WCD9378_FLYBACK_VNEG_CTRL_4		0x401800a8
#define WCD9378_FLYBACK_VNEGDAC_CTRL_2		0x401800af
#define WCD9378_RX_BIAS_HPH_LOWPOWER		0x401800bf
#define WCD9378_RX_BIAS_FLYB_BUFF		0x401800c7
#define WCD9378_HPH_PA_CTL1			0x401800d1
#define WCD9378_HPH_RDAC_CLK_CTL1		0x401800d9
#define WCD9378_SLEEP_CTL			0x40180103
#define WCD9378_SLEEP_CTL_BG_CTL_MASK		GENMASK(3, 1)
#define WCD9378_SLEEP_CTL_BG_EN			BIT(7)
#define WCD9378_SLEEP_CTL_LDOL_BG_SEL		BIT(6)
#define WCD9378_TX_NEW_CH12_MUX			0x4018012e
#define WCD9378_TX_NEW_CH12_MUX_CH1_SEL_MASK	GENMASK(2, 0)
#define WCD9378_TX_NEW_CH12_MUX_CH2_SEL_MASK	GENMASK(5, 3)
#define WCD9378_TX_NEW_CH34_MUX			0x4018012f
#define WCD9378_TX_NEW_CH34_MUX_CH3_SEL_MASK	GENMASK(2, 0)
#define WCD9378_HPH_RDAC_GAIN_CTL		0x40180132
#define WCD9378_HPH_RDAC_HD2_CTL_L		0x40180133
#define WCD9378_HPH_RDAC_HD2_CTL_R		0x40180136
#define WCD9378_HPH_NEW_INT_PA_MISC2		0x40180138
#define WCD9378_HPH_RDAC_TIMER1			0x4018013a
#define WCD9378_CP_CP_DTOP_CTRL_14		0x4018016a

/* Digital page */
#define WCD9378_TOP_CLK_CFG			0x40180407
#define WCD9378_CDC_COMP_CTL_0			0x40180414
#define WCD9378_CDC_COMP_CTL_0_HPHR_COMP_EN	BIT(0)
#define WCD9378_CDC_COMP_CTL_0_HPHL_COMP_EN	BIT(1)
#define WCD9378_CDC_ANA_TX_CLK_CTL		0x40180417
#define WCD9378_CDC_ANA_TXSCBIAS_CLK_EN		BIT(0)
#define WCD9378_CDC_HPH_GAIN_CTL		0x4018044e
#define WCD9378_CDC_HPH_GAIN_CTL_HPHL_RX_EN	BIT(2)
#define WCD9378_CDC_HPH_GAIN_CTL_HPHR_RX_EN	BIT(3)
#define WCD9378_CDC_AMIC_CTL			0x4018045a
#define WCD9378_PDM_WD_CTL0			0x40180465
#define WCD9378_PDM_WD_CTL1			0x40180466
#define WCD9378_PDM_WD_CTL2			0x40180467
#define WCD9378_EFUSE_REG_16			0x401804c0
#define WCD9378_EFUSE_REG_29			0x401804cd
#define WCD9378_PLATFORM_CTL			0x401804f0

/* Sequencer block (SEQR) */
#define WCD9378_SYS_USAGE_CTRL			0x40180501
#define WCD9378_SYS_USAGE_CTRL_MASK		GENMASK(3, 0)
#define WCD9378_HPH_UP_T0			0x40180510
#define WCD9378_HPH_UP_T7			0x40180517
#define WCD9378_HPH_UP_T9			0x40180519
#define WCD9378_HPH_DN_T0			0x4018051b
#define WCD9378_HPH_DN_T1			0x4018051c
#define WCD9378_SEQ_TX0_STAT			0x40180592
#define WCD9378_SEQ_TX1_STAT			0x40180593
#define WCD9378_SEQ_TX2_STAT			0x40180594
#define WCD9378_MICB_REMAP_TABLE_VAL_3		0x401805a3
#define WCD9378_MICB_REMAP_TABLE_VAL_4		0x401805a4
#define WCD9378_MICB_REMAP_TABLE_VAL_5		0x401805a5
#define WCD9378_SM0_MB_SEL			0x401805b0
#define WCD9378_SM1_MB_SEL			0x401805b1
#define WCD9378_SM2_MB_SEL			0x401805b2
#define WCD9378_SM_MB_SEL_MASK			GENMASK(1, 0)
#define WCD9378_MB_PULLUP_EN			0x401805b3

/* SmartAMP SDCA function */
#define WCD9378_SMP_AMP_FUNC_STAT		0x40880000
#define WCD9378_SMP_AMP_FUNC_ACT		0x40880008

/* SmartJACK SDCA function (hosts ADC2 when fed from AMIC2, and HPH PDE47) */
#define WCD9378_CMT_GRP_MASK			0x40c00008
#define WCD9378_FU42_MUTE_CH1			0x40c00309
#define WCD9378_FU42_MUTE_CH2			0x40c0030a
#define WCD9378_FU42_CH_VOL_CH1			0x40c00311
#define WCD9378_FU42_CH_VOL_CH2			0x40c00312
/*
 * Two bits of an SDCA control address select how the control is reached:
 * "Next" addresses the shadow copy that the following bank switch commits,
 * and "MBQ" addresses the high byte of a multi-byte control. Channel Volume
 * is a 16-bit value, so its high byte needs both bits set and its low byte
 * only Next.
 */
#define WCD9378_CN_ENABLE_MASK			0x4000
#define WCD9378_MBQ_ENABLE_MASK			0x2000
#define WCD9378_FU42_MUTE_CH1_CN	(WCD9378_FU42_MUTE_CH1 | WCD9378_CN_ENABLE_MASK)
#define WCD9378_FU42_MUTE_CH2_CN	(WCD9378_FU42_MUTE_CH2 | WCD9378_CN_ENABLE_MASK)
#define WCD9378_FU42_CH_VOL_CH1_MSB	(WCD9378_FU42_CH_VOL_CH1 | WCD9378_CN_ENABLE_MASK | \
					 WCD9378_MBQ_ENABLE_MASK)
#define WCD9378_FU42_CH_VOL_CH1_LSB	(WCD9378_FU42_CH_VOL_CH1 | WCD9378_CN_ENABLE_MASK)
#define WCD9378_FU42_CH_VOL_CH2_MSB	(WCD9378_FU42_CH_VOL_CH2 | WCD9378_CN_ENABLE_MASK | \
					 WCD9378_MBQ_ENABLE_MASK)
#define WCD9378_FU42_CH_VOL_CH2_LSB	(WCD9378_FU42_CH_VOL_CH2 | WCD9378_CN_ENABLE_MASK)
/*
 * Channel Volume is a signed Q7.8 number of dB, so a step of 0x180 is
 * -1.5dB. The control runs from 0 (-30dB) to 20 (0dB, the reset value).
 */
#define WCD9378_HPH_VOL_STEP			0x180
#define WCD9378_HPH_VOL_STEPS			20
#define WCD9378_IT41_USAGE			0x40c000a0
#define WCD9378_SMP_JACK_IT31_MICB		0x40c00798
#define WCD9378_SMP_JACK_IT31_USAGE		0x40c007a0
#define WCD9378_SMP_JACK_PDE34_REQ_PS		0x40c00808
#define WCD9378_PDE47_REQ_PS			0x40c00488
#define WCD9378_SMP_JACK_FUNC_STAT		0x40c80000
#define WCD9378_SMP_JACK_FUNC_ACT		0x40c80008
#define WCD9378_SMP_JACK_PDE34_ACT_PS		0x40c80800
#define WCD9378_PDE47_ACT_PS			0x40c80480

/* SmartMIC0/1/2 SDCA functions (ADC1/ADC2/ADC3 sequencers) */
#define WCD9378_SMP_MIC_BASE(n)			(0x41000000 + (n) * 0x400000)
#define WCD9378_SMP_MIC_IT11_MICB(n)		(WCD9378_SMP_MIC_BASE(n) + 0x98)
#define WCD9378_SMP_MIC_IT11_USAGE(n)		(WCD9378_SMP_MIC_BASE(n) + 0xa0)
#define WCD9378_SMP_MIC_PDE11_REQ_PS(n)		(WCD9378_SMP_MIC_BASE(n) + 0x108)
#define WCD9378_SMP_MIC_OT10_USAGE(n)		(WCD9378_SMP_MIC_BASE(n) + 0x3a0)
#define WCD9378_SMP_MIC_FUNC_STAT(n)		(WCD9378_SMP_MIC_BASE(n) + 0x80000)
#define WCD9378_SMP_MIC_FUNC_ACT(n)		(WCD9378_SMP_MIC_BASE(n) + 0x80008)
#define WCD9378_SMP_MIC_PDE11_ACT_PS(n)		(WCD9378_SMP_MIC_BASE(n) + 0x80100)

#define WCD9378_MAX_REGISTER			0x41900070

/*
 * Raw (16-bit, non-paged) Qualcomm slave SCP registers. Below the
 * SoundWire paging threshold (SDW_REG_NO_PAGE, 0x8000), so they are
 * reachable through the same 32-bit paged regmap as the SDCA registers
 * above -- the SoundWire core only pages addresses at or above that
 * threshold. SDCA interrupt mask/status/type configuration.
 */
#define WCD9378_SWRS_SCP_SDCA_INTRTYPE_1	0xf4
#define WCD9378_SWRS_SCP_SDCA_INTRTYPE_2	0xf8
#define WCD9378_SWRS_SCP_SDCA_INTRTYPE_3	0xfc
#define WCD9378_SWRS_SCP_SDCA_INTMASK_1		0x5c
#define WCD9378_SWRS_SCP_SDCA_INTMASK_2		0x5d
#define WCD9378_SWRS_SCP_SDCA_INTMASK_3		0x5e
#define WCD9378_SWRS_SCP_SDCA_INTSTAT_1		0x58
#define WCD9378_SWRS_SCP_SDCA_INTSTAT_2		0x59
#define WCD9378_SWRS_SCP_SDCA_INTSTAT_3		0x5a

/* ITxx_USAGE ADC mode values */
#define WCD9378_ADC_USAGE_HIFI			0x01
#define WCD9378_ADC_USAGE_LO_HIF		0x02
#define WCD9378_ADC_USAGE_NORMAL		0x03
#define WCD9378_ADC_USAGE_LP			0x05
#define WCD9378_ADC_USAGE_OFF			0x00

/* ITxx_MICB usage values */
#define WCD9378_MICB_USAGE_OFF			0x00
#define WCD9378_MICB_USAGE_PULL_DOWN		0x01
#define WCD9378_MICB_USAGE_1P2V			0x02
#define WCD9378_MICB_USAGE_1P8V_OR_PULLUP	0x03
#define WCD9378_MICB_USAGE_2P5V			0x04
#define WCD9378_MICB_USAGE_2P75V		0x05
#define WCD9378_MICB_USAGE_2P2V			0xf0
#define WCD9378_MICB_USAGE_2P7V			0xf1
#define WCD9378_MICB_USAGE_2P8V			0xf2
#define WCD9378_MICB_USAGE_REMAP_TABLE_3	0xf3
#define WCD9378_MICB_USAGE_REMAP_TABLE_4	0xf4
#define WCD9378_MICB_USAGE_REMAP_TABLE_5	0xf5

/* PDExx_REQ_PS power states */
#define WCD9378_PDE_PS0_ON			0x00
#define WCD9378_PDE_PS3_OFF			0x03

#define WCD9378_MAX_MICBIAS			3
#define WCD9378_MAX_SWR_CH_IDS			15

enum wcd9378_tx_sdw_ports {
	WCD9378_ADC_1_PORT = 1,
	WCD9378_ADC_2_PORT,
	WCD9378_ADC_3_PORT,
	WCD9378_DMIC_0_1_MBHC_PORT,
	WCD9378_DMIC_2_5_PORT,
	WCD9378_MAX_TX_SWR_PORTS = WCD9378_DMIC_2_5_PORT,
};

enum wcd9378_rx_sdw_ports {
	WCD9378_HPH_PORT = 1,
	WCD9378_CLSH_PORT,
	WCD9378_COMP_PORT,
	WCD9378_LO_PORT,
	WCD9378_DSD_PORT,
	WCD9378_MAX_SWR_PORTS = WCD9378_DSD_PORT,
};

enum wcd9378_tx_sdw_channels {
	WCD9378_ADC1,
	WCD9378_ADC2,
	WCD9378_ADC3,
	WCD9378_DMIC0,
	WCD9378_DMIC1,
	WCD9378_MBHC,
	WCD9378_DMIC2,
	WCD9378_DMIC3,
	WCD9378_DMIC4,
	WCD9378_DMIC5,
};

enum wcd9378_rx_sdw_channels {
	WCD9378_HPH_L,
	WCD9378_HPH_R,
	WCD9378_CLSH,
	WCD9378_COMP_L,
	WCD9378_COMP_R,
	WCD9378_LO,
	WCD9378_DSD_L,
	WCD9378_DSD_R,
};

enum {
	WCD9378_IRQ_MBHC_BUTTON_PRESS_DET = 0,
	WCD9378_IRQ_MBHC_BUTTON_RELEASE_DET,
	WCD9378_IRQ_MBHC_ELECT_INS_REM_DET,
	WCD9378_IRQ_MBHC_ELECT_INS_REM_LEG_DET,
	WCD9378_IRQ_MBHC_SW_DET,
	WCD9378_IRQ_HPHR_OCP_INT,
	WCD9378_IRQ_HPHR_CNP_INT,
	WCD9378_IRQ_HPHL_OCP_INT,
	WCD9378_IRQ_HPHL_CNP_INT,
	WCD9378_IRQ_EAR_CNP_INT,
	WCD9378_IRQ_EAR_SCD_INT,
	WCD9378_IRQ_AUX_CNP_INT,
	WCD9378_IRQ_AUX_SCD_INT,
	WCD9378_IRQ_HPHL_PDM_WD_INT,
	WCD9378_IRQ_HPHR_PDM_WD_INT,
	WCD9378_IRQ_AUX_PDM_WD_INT,
	WCD9378_IRQ_LDORT_SCD_INT,
	WCD9378_IRQ_MBHC_MOISTURE_INT,
	WCD9378_IRQ_HPHL_SURGE_DET_INT,
	WCD9378_IRQ_HPHR_SURGE_DET_INT,
	WCD9378_IRQ_SAPU_PROT_MODE_CHG,
	WCD9378_NUM_IRQS,
};

struct wcd9378_priv;
struct wcd9378_sdw_priv {
	struct sdw_slave *sdev;
	struct sdw_stream_config sconfig;
	struct sdw_stream_runtime *sruntime;
	struct sdw_port_config port_config[WCD9378_MAX_SWR_PORTS];
	const struct wcd_sdw_ch_info *ch_info;
	bool port_enable[WCD9378_MAX_SWR_CH_IDS];
	unsigned int master_channel_map[SDW_MAX_PORTS];
	int active_ports;
	bool is_tx;
	struct wcd9378_priv *wcd9378;
	struct irq_domain *slave_irq;
	struct regmap *regmap;
};

int wcd9378_sdw_hw_params(struct wcd9378_sdw_priv *wcd,
			  struct snd_pcm_substream *substream,
			  struct snd_pcm_hw_params *params,
			  struct snd_soc_dai *dai);

int wcd9378_tx_master_probe(struct device *dev, struct wcd9378_sdw_priv *wcd);
void wcd9378_tx_master_remove(struct device *dev);

#endif /* __WCD9378_H__ */
