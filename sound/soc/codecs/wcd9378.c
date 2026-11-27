// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, Jorijn van der Graaf
 * Copyright (c) 2026 Qualcomm Technologies, Inc.
 *
 * Qualcomm WCD9378 audio codec driver.
 *
 * The WCD9378 pairs a WCD937x-compatible analog core with SDCA
 * function blocks (SmartMIC0/1/2, SmartJACK, SmartAMP) whose built-in
 * sequencers perform the analog power-up/down autonomously: capture is
 * started by programming the ADC usage mode (ITxx_USAGE), requesting
 * power state 0 on the function's PDE, and letting the sequencer ramp
 * the micbias selected through SMx_MB_SEL. The sequencers are a vendor
 * layer behind the SDCA-shaped controls: a power-state request starts
 * an autonomous multi-step analog program, rather than the plain byte
 * accesses of generic SDCA.
 *
 * TX/capture and HPH (headphone) playback are implemented. EAR, AUX,
 * DSD-bypass playback, MBHC and the SmartAMP function are not implemented.
 */

#include <linux/component.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/soundwire/sdw.h>
#include <linux/soundwire/sdw_registers.h>
#include <linux/soundwire/sdw_type.h>
#include <sound/sdca_function.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/tlv.h>

#include "wcd-clsh-v2.h"
#include "wcd-common.h"
#include "wcd9378.h"

/* SoundWire SCP_COMMIT register value used to latch a bank switch */
#define WCD9378_SDW_COMMIT_VALUE		0x02

enum {
	AIF1_PB = 0,
	AIF1_CAP,
	NUM_CODEC_DAIS,
};

enum {
	MIC_BIAS_1 = 1,
	MIC_BIAS_2,
	MIC_BIAS_3,
};

enum {
	MICB_PULLUP_ENABLE,
	MICB_PULLUP_DISABLE,
	MICB_ENABLE,
	MICB_DISABLE,
};

/*
 * sys-usage capability bits. SYS_USAGE_CTRL is a vendor register in
 * the sequencer block (not an SDCA control) selecting one of 13 canned
 * "active entity set" profiles; these are the capabilities a profile
 * can advertise, and wcd9378_sys_usage_profiles[] below maps each
 * profile to the set it provides.
 */
enum {
	WCD9378_SYS_USAGE_CLASS_AB = 0,
	WCD9378_SYS_USAGE_TX1_FOR_JACK,
	WCD9378_SYS_USAGE_TX2_AMIC4,
	WCD9378_SYS_USAGE_TX2_AMIC1,
	WCD9378_SYS_USAGE_TX1_AMIC3,
	WCD9378_SYS_USAGE_TX1_AMIC2,
	WCD9378_SYS_USAGE_TX0_AMIC2,
	WCD9378_SYS_USAGE_TX0_AMIC1,
	WCD9378_SYS_USAGE_RX2_EAR,
	WCD9378_SYS_USAGE_RX2_AUX,
	WCD9378_SYS_USAGE_RX1_AUX,
	WCD9378_SYS_USAGE_RX0_EAR,
	WCD9378_SYS_USAGE_RX0_RX1_HPH,
};

/* Capability sets of the 13 canned SYS_USAGE_CTRL profiles */
static const unsigned int wcd9378_sys_usage_profiles[] = {
	0x0c95, 0x12a7, 0x0c99, 0x1aab, 0x0894, 0x11a6, 0x0898,
	0x11ab, 0x126a, 0x116b, 0x1ca7, 0x1195, 0x1296,
};

struct wcd9378_priv {
	struct sdw_slave *tx_sdw_dev;
	struct wcd9378_sdw_priv *sdw_priv[NUM_CODEC_DAIS];
	struct device *txdev;
	struct device *rxdev;
	struct device_node *rxnode;
	struct regmap *regmap;
	struct wcd_common common;
	/* micbias refcount lock */
	struct mutex micb_lock;
	u8 micb_usage_val[WCD9378_MAX_MICBIAS];
	int micb_ref[WCD9378_MAX_MICBIAS];
	int pullup_ref[WCD9378_MAX_MICBIAS];
	unsigned long sys_usage_mask;
	/* serializes sys_usage_mask updates across TX and HPH DAPM paths */
	struct mutex sys_usage_lock;
	/* per-ADC profile bit and target function, latched at power-up */
	int tx_sys_bit[3];
	bool tx_is_jack[3];
	u32 tx_mode[3];
	struct gpio_desc *reset_gpio;

	u32 hph_mode;
	unsigned long status_mask;
	/* HPHL/HPHR compander (DRE), set from the HPH{L,R}_COMP switches */
	bool comp1_enable;
	bool comp2_enable;
	/* HPHL/HPHR channel volume, in WCD9378_HPH_VOL_STEP steps */
	u8 hph_vol[2];
	atomic_t rx_clk_cnt;
	int hphl_pdm_wd_int;
	int hphr_pdm_wd_int;
	struct irq_domain *virq;
	const struct regmap_irq_chip *chip_desc;
	struct regmap_irq_chip_data *irq_chip;
};

enum {
	HPH_COMP_DELAY,
	HPH_PA_DELAY,
	HPH_SEQ_TX_PM,
};

static const char * const wcd9378_supplies[] = {
	"vdd-rxtx", "vdd-io", "vdd-buck", "vdd-mic-bias",
};

/* SDCA function block registers driving one ADC */
struct wcd9378_smp_fn {
	u32 usage_reg;
	u32 micb_reg;
	u32 req_reg;
	u32 act_reg;
	u32 hpf_reg;
	u8 hpf_mask;
};

/* ADC1/2/3 through SmartMIC0/1/2 */
static const struct wcd9378_smp_fn wcd9378_smp_mic[] = {
	{
		.usage_reg = WCD9378_SMP_MIC_IT11_USAGE(0),
		.micb_reg = WCD9378_SMP_MIC_IT11_MICB(0),
		.req_reg = WCD9378_SMP_MIC_PDE11_REQ_PS(0),
		.act_reg = WCD9378_SMP_MIC_PDE11_ACT_PS(0),
		.hpf_reg = WCD9378_ANA_TX_CH2,
		.hpf_mask = WCD9378_ANA_TX_CH2_HPF1_INIT,
	}, {
		.usage_reg = WCD9378_SMP_MIC_IT11_USAGE(1),
		.micb_reg = WCD9378_SMP_MIC_IT11_MICB(1),
		.req_reg = WCD9378_SMP_MIC_PDE11_REQ_PS(1),
		.act_reg = WCD9378_SMP_MIC_PDE11_ACT_PS(1),
		.hpf_reg = WCD9378_ANA_TX_CH2,
		.hpf_mask = WCD9378_ANA_TX_CH2_HPF2_INIT,
	}, {
		.usage_reg = WCD9378_SMP_MIC_IT11_USAGE(2),
		.micb_reg = WCD9378_SMP_MIC_IT11_MICB(2),
		.req_reg = WCD9378_SMP_MIC_PDE11_REQ_PS(2),
		.act_reg = WCD9378_SMP_MIC_PDE11_ACT_PS(2),
		.hpf_reg = WCD9378_ANA_TX_CH3_HPF,
		.hpf_mask = WCD9378_ANA_TX_CH3_HPF3_INIT,
	},
};

/* ADC2 fed from AMIC2 runs through the SmartJACK function instead */
static const struct wcd9378_smp_fn wcd9378_smp_jack_adc2 = {
	.usage_reg = WCD9378_SMP_JACK_IT31_USAGE,
	.micb_reg = WCD9378_SMP_JACK_IT31_MICB,
	.req_reg = WCD9378_SMP_JACK_PDE34_REQ_PS,
	.act_reg = WCD9378_SMP_JACK_PDE34_ACT_PS,
};

/*
 * Measured acoustically: the TX gain field steps 1.5 dB per code
 * (+6 dB per 4 codes, +30 dB over the full 0..20 range), as does
 * mainline wcd938x; the wcd937x and wcd939x drivers claim 0.25 dB
 * steps for the same field.
 */
static const DECLARE_TLV_DB_SCALE(analog_gain, 0, 150, 0);
static const DECLARE_TLV_DB_SCALE(hph_gain, -3000, 150, 0);

static void wcd9378_reset(struct wcd9378_priv *wcd9378)
{
	gpiod_set_value(wcd9378->reset_gpio, 1);
	usleep_range(20, 30);
	gpiod_set_value(wcd9378->reset_gpio, 0);
	usleep_range(20, 30);
}

/*
 * The ASoC component and the DAIs live on the TX SoundWire device, whose
 * driver data is the TX wcd9378_sdw_priv; the codec-wide state hangs off
 * that.
 */
static struct wcd9378_priv *wcd9378_dev_priv(struct device *dev)
{
	struct wcd9378_sdw_priv *wcd = dev_get_drvdata(dev);

	return wcd->wcd9378;
}

/*
 * Activate the SDCA function classes. Without FUNC_ACT the sequencer
 * ignores all PDE power-state requests.
 */
static void wcd9378_class_load(struct snd_soc_component *component)
{
	int i;

	/*
	 * Plain writes, not update_bits, so the 0->1 activation edge
	 * always reaches the hardware regardless of regcache state.
	 * The engine boots from this edge only on a freshly reset
	 * codec; once it dies (bus clock-stop) no register write
	 * revives it, see the TX bus PM hold in wcd9378_bind().
	 */
	/* SmartAMP: activation edge, class-load delay, clear the stickies */
	snd_soc_component_write(component, WCD9378_SMP_AMP_FUNC_ACT, 0x00);
	snd_soc_component_write(component, WCD9378_SMP_AMP_FUNC_ACT, 0x01);
	usleep_range(20000, 20010);
	snd_soc_component_write(component, WCD9378_SMP_AMP_FUNC_STAT,
				WCD9378_FUNC_STAT_STICKY_MASK);

	/*
	 * SmartJACK: same steps, plus the commit-group assignment that
	 * class load requires.
	 */
	snd_soc_component_write(component, WCD9378_SMP_JACK_FUNC_ACT, 0x00);
	snd_soc_component_write(component, WCD9378_SMP_JACK_FUNC_ACT, 0x01);
	usleep_range(30000, 30010);
	snd_soc_component_update_bits(component, WCD9378_CMT_GRP_MASK,
				      0xff, 0x02);
	snd_soc_component_write(component, WCD9378_SMP_JACK_FUNC_STAT,
				WCD9378_FUNC_STAT_STICKY_MASK);

	/* SmartMIC0/1/2: same steps per mic function */
	for (i = 0; i < 3; i++) {
		snd_soc_component_write(component,
					WCD9378_SMP_MIC_FUNC_ACT(i), 0x00);
		snd_soc_component_write(component,
					WCD9378_SMP_MIC_FUNC_ACT(i), 0x01);
		usleep_range(5000, 5010);
		snd_soc_component_write(component,
					WCD9378_SMP_MIC_FUNC_STAT(i),
					WCD9378_FUNC_STAT_STICKY_MASK);
	}
}

static void wcd9378_io_init(struct snd_soc_component *component)
{
	u32 efuse;

	/* Bandgap and analog master bias, with precharge pulse */
	efuse = snd_soc_component_read(component, WCD9378_EFUSE_REG_16);
	snd_soc_component_update_bits(component, WCD9378_MBHC_CTL_SPARE_1,
				      0x03, efuse == 0 ? 0x03 : 0x01);

	snd_soc_component_update_bits(component, WCD9378_SLEEP_CTL,
				      WCD9378_SLEEP_CTL_BG_CTL_MASK, 0x0e);
	snd_soc_component_update_bits(component, WCD9378_SLEEP_CTL,
				      WCD9378_SLEEP_CTL_BG_EN,
				      WCD9378_SLEEP_CTL_BG_EN);
	usleep_range(1000, 1010);
	snd_soc_component_update_bits(component, WCD9378_SLEEP_CTL,
				      WCD9378_SLEEP_CTL_LDOL_BG_SEL,
				      WCD9378_SLEEP_CTL_LDOL_BG_SEL);
	usleep_range(1000, 1010);
	snd_soc_component_update_bits(component, WCD9378_BIAS_VBG_FINE_ADJ,
				      0xf0, 0xb0);
	snd_soc_component_update_bits(component, WCD9378_ANA_BIAS,
				      WCD9378_ANA_BIAS_ANALOG_BIAS_EN,
				      WCD9378_ANA_BIAS_ANALOG_BIAS_EN);
	snd_soc_component_update_bits(component, WCD9378_ANA_BIAS,
				      WCD9378_ANA_BIAS_PRECHRG_EN,
				      WCD9378_ANA_BIAS_PRECHRG_EN);
	usleep_range(10000, 10010);
	snd_soc_component_update_bits(component, WCD9378_ANA_BIAS,
				      WCD9378_ANA_BIAS_PRECHRG_EN, 0x00);

	/* TX supporting clocks/dividers */
	snd_soc_component_update_bits(component, WCD9378_CDC_ANA_TX_CLK_CTL,
				      WCD9378_CDC_ANA_TXSCBIAS_CLK_EN,
				      WCD9378_CDC_ANA_TXSCBIAS_CLK_EN);
	snd_soc_component_update_bits(component, WCD9378_TX_COM_TXFE_DIV_CTL,
				      WCD9378_TX_COM_TXFE_DIV_SEQ_BYPASS,
				      WCD9378_TX_COM_TXFE_DIV_SEQ_BYPASS);
	snd_soc_component_update_bits(component, WCD9378_PDM_WD_CTL0,
				      0x18, 0x10);
	snd_soc_component_update_bits(component, WCD9378_PDM_WD_CTL1,
				      0x18, 0x10);

	/* Micbias LDO driver bias */
	snd_soc_component_update_bits(component, WCD9378_MICB1_TEST_CTL_2,
				      0x07, 0x01);
	snd_soc_component_update_bits(component, WCD9378_MICB2_TEST_CTL_2,
				      0x07, 0x01);
	snd_soc_component_update_bits(component, WCD9378_MICB3_TEST_CTL_2,
				      0x07, 0x01);

	/* HPH RDAC/gain defaults and power sequencer timing */
	snd_soc_component_update_bits(component, WCD9378_HPH_RDAC_HD2_CTL_L,
				      0x0f, 0x04);
	snd_soc_component_update_bits(component, WCD9378_HPH_RDAC_HD2_CTL_R,
				      0x0f, 0x04);
	snd_soc_component_update_bits(component, WCD9378_HPH_RDAC_GAIN_CTL,
				      0xf0, 0x50);
	snd_soc_component_update_bits(component, WCD9378_HPH_UP_T0,
				      0x07, 0x05);
	snd_soc_component_update_bits(component, WCD9378_HPH_UP_T9,
				      0x07, 0x05);
	snd_soc_component_update_bits(component, WCD9378_HPH_DN_T0,
				      0x07, 0x06);

	/* SmartMIC function N powers the micbias SMx_MB_SEL points at */
	snd_soc_component_update_bits(component, WCD9378_SM0_MB_SEL,
				      WCD9378_SM_MB_SEL_MASK, 0x01);
	snd_soc_component_update_bits(component, WCD9378_SM1_MB_SEL,
				      WCD9378_SM_MB_SEL_MASK, 0x02);
	snd_soc_component_update_bits(component, WCD9378_SM2_MB_SEL,
				      WCD9378_SM_MB_SEL_MASK, 0x03);
	/*
	 * SYS_USAGE_CTRL is managed dynamically by wcd9378_sys_usage_update().
	 * Do not reset it here -- writing 0x00 disables all sequencers and
	 * resets TX0_STAT to 0x0 (uninitialized), breaking the TX sequencer.
	 */
	wcd9378_class_load(component);
}

/*
 * Derive the sys-usage capability bit for an ADC from its input mux.
 * Only combinations the canned profiles cover are usable.
 */
static int wcd9378_sys_usage_bit_get(struct snd_soc_component *component,
				     int adc, bool *is_jack)
{
	u32 val;

	*is_jack = false;

	switch (adc) {
	case 0:
		val = snd_soc_component_read(component, WCD9378_TX_NEW_CH12_MUX) &
			WCD9378_TX_NEW_CH12_MUX_CH1_SEL_MASK;
		if (val == 0x01)
			return WCD9378_SYS_USAGE_TX0_AMIC1;
		if (val == 0x02)
			return WCD9378_SYS_USAGE_TX0_AMIC2;
		break;
	case 1:
		val = (snd_soc_component_read(component, WCD9378_TX_NEW_CH12_MUX) &
			WCD9378_TX_NEW_CH12_MUX_CH2_SEL_MASK) >> 3;
		if (val == 0x02) {
			*is_jack = true;
			return WCD9378_SYS_USAGE_TX1_AMIC2;
		}
		if (val == 0x03)
			return WCD9378_SYS_USAGE_TX1_AMIC3;
		break;
	case 2:
		val = snd_soc_component_read(component, WCD9378_TX_NEW_CH34_MUX) &
			WCD9378_TX_NEW_CH34_MUX_CH3_SEL_MASK;
		if (val == 0x01)
			return WCD9378_SYS_USAGE_TX2_AMIC1;
		if (val == 0x03)
			return WCD9378_SYS_USAGE_TX2_AMIC4;
		break;
	}

	dev_err(component->dev,
		"ADC%d input mux selection not supported by any sys-usage profile\n",
		adc + 1);
	return -EINVAL;
}

static int wcd9378_sys_usage_update(struct snd_soc_component *component,
				    int bit, bool enable)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int i, ret = 0;

	mutex_lock(&wcd9378->sys_usage_lock);

	if (!enable) {
		clear_bit(bit, &wcd9378->sys_usage_mask);
		goto done;
	}

	set_bit(bit, &wcd9378->sys_usage_mask);

	for (i = 0; i < ARRAY_SIZE(wcd9378_sys_usage_profiles); i++) {
		if ((wcd9378_sys_usage_profiles[i] & wcd9378->sys_usage_mask) ==
		    wcd9378->sys_usage_mask)
			break;
	}

	if (i == ARRAY_SIZE(wcd9378_sys_usage_profiles)) {
		clear_bit(bit, &wcd9378->sys_usage_mask);
		dev_err(component->dev,
			"no sys-usage profile covers active paths (mask %#lx)\n",
			wcd9378->sys_usage_mask);
		ret = -EINVAL;
		goto done;
	}

	snd_soc_component_update_bits(component, WCD9378_SYS_USAGE_CTRL,
				      WCD9378_SYS_USAGE_CTRL_MASK, i);

done:
	mutex_unlock(&wcd9378->sys_usage_lock);
	return ret;
}

static u32 wcd9378_get_mode_val(struct wcd9378_priv *wcd9378, int adc)
{
	switch (wcd9378->tx_mode[adc]) {
	case 1:
		return WCD9378_ADC_USAGE_HIFI;
	case 2:
		return WCD9378_ADC_USAGE_LO_HIF;
	case 4:
		return WCD9378_ADC_USAGE_LP;
	case 0: /* ADC_INVALID (unset) */
	case 3:
	default:
		return WCD9378_ADC_USAGE_NORMAL;
	}
}

/* Actual bus clock is half the SoundWire double-rate frequency */
static unsigned int wcd9378_tx_bus_clk(struct wcd9378_priv *wcd9378)
{
	return wcd9378->tx_sdw_dev->bus->params.curr_dr_freq / 2;
}

static int wcd9378_tx_sequencer_enable(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	const struct wcd9378_smp_fn *fn;
	int adc = w->shift;
	bool is_jack = false;
	int sys_bit, retries;
	u32 val;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		sys_bit = wcd9378_sys_usage_bit_get(component, adc, &is_jack);
		if (sys_bit < 0)
			return sys_bit;

		/*
		 * Latch the profile bit and the target function: the input
		 * mux can be rewritten while the path is powered, and
		 * power-down must tear down what was actually powered up.
		 */
		wcd9378->tx_sys_bit[adc] = sys_bit;
		wcd9378->tx_is_jack[adc] = is_jack;
		if (is_jack)
			fn = &wcd9378_smp_jack_adc2;
		else
			fn = &wcd9378_smp_mic[adc];

		if (wcd9378_sys_usage_update(component, sys_bit, true))
			return -EINVAL;

		/*
		 * NORMAL/HIFI ADC modes need a 9.6 MHz bus clock; on a
		 * 4.8 MHz bus only the LP mode is valid and anything else
		 * makes the sequencer refuse to power up.
		 */
		if (wcd9378_tx_bus_clk(wcd9378) < 9600000)
			val = WCD9378_ADC_USAGE_LP;
		else
			val = wcd9378_get_mode_val(wcd9378, adc);

		snd_soc_component_update_bits(component, fn->usage_reg, 0xff, val);
		if (fn->hpf_reg)
			snd_soc_component_update_bits(component, fn->hpf_reg,
						      fn->hpf_mask, fn->hpf_mask);

		snd_soc_component_update_bits(component, fn->req_reg, 0xff,
					      WCD9378_PDE_PS0_ON);
		usleep_range(800, 810);

		if (fn->hpf_reg)
			snd_soc_component_update_bits(component, fn->hpf_reg,
						      fn->hpf_mask, 0x00);

		/* Wait for the sequencer to reach PS0 */
		retries = 20;
		do {
			val = snd_soc_component_read(component, fn->act_reg);
			if (val == WCD9378_PDE_PS0_ON)
				break;
			usleep_range(500, 510);
		} while (--retries);
		if (val != WCD9378_PDE_PS0_ON)
			dev_warn(component->dev,
				 "TX%d sequencer not in PS0 (act_ps %#x, bus %u Hz)\n",
				 adc, val,
				 wcd9378->tx_sdw_dev->bus->params.curr_dr_freq);
		break;
	case SND_SOC_DAPM_POST_PMD:
		sys_bit = wcd9378->tx_sys_bit[adc];
		if (sys_bit < 0)
			break;
		if (wcd9378->tx_is_jack[adc])
			fn = &wcd9378_smp_jack_adc2;
		else
			fn = &wcd9378_smp_mic[adc];

		snd_soc_component_update_bits(component, fn->usage_reg, 0xff,
					      WCD9378_ADC_USAGE_OFF);
		if (fn->hpf_reg)
			snd_soc_component_update_bits(component, fn->hpf_reg,
						      fn->hpf_mask, 0x00);
		snd_soc_component_update_bits(component, fn->req_reg, 0xff,
					      WCD9378_PDE_PS3_OFF);
		usleep_range(800, 810);
		wcd9378_sys_usage_update(component, sys_bit, false);
		wcd9378->tx_sys_bit[adc] = -1;
		break;
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* HPH (headphone) playback path                                      */
/* ------------------------------------------------------------------ */
static u8 wcd9378_get_hph_pwr_level(int hph_mode)
{
	switch (hph_mode) {
	case CLS_H_LOHIFI:
	case CLS_AB_LOHIFI:
		return 0x00;
	case CLS_H_LP:
	case CLS_AB_LP:
		return 0x01;
	case CLS_H_HIFI:
	case CLS_AB_HIFI:
		return 0x02;
	case CLS_H_ULP:
	case CLS_AB:
	case CLS_H_NORMAL:
	default:
		return 0x03;
	}
}

static int wcd9378_pde_act_ps_check(struct snd_soc_component *component,
				    unsigned int reg, u8 expected_ps)
{
	int retries = 40;
	unsigned int val = 0;

	while (retries--) {
		val = snd_soc_component_read(component, reg) & 0xff;
		if (val == expected_ps)
			return 0;

		usleep_range(1000, 1100);
	}

	return -ETIMEDOUT;
}

static void wcd9378_sdw_commit(struct snd_soc_component *component,
			       struct wcd9378_priv *wcd9378)
{
	struct sdw_slave *rx_sdw = NULL;
	int ret;

	if (wcd9378->rxdev)
		rx_sdw = dev_to_sdw_dev(wcd9378->rxdev);

	if (!wcd9378->tx_sdw_dev && !rx_sdw)
		return;

	if (wcd9378->tx_sdw_dev) {
		ret = sdw_write(wcd9378->tx_sdw_dev, SDW_SCP_COMMIT,
				WCD9378_SDW_COMMIT_VALUE);
		if (ret < 0)
			dev_err_ratelimited(component->dev,
					    "SDW commit (tx) failed: %d\n", ret);
	}

	if (rx_sdw) {
		ret = sdw_write(rx_sdw, SDW_SCP_COMMIT, WCD9378_SDW_COMMIT_VALUE);
		if (ret < 0)
			dev_err_ratelimited(component->dev,
					    "SDW commit (rx) failed: %d\n", ret);
	}
}

static int wcd9378_rx_clk_enable(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);

	if (atomic_read(&wcd9378->rx_clk_cnt))
		return 0;

	snd_soc_component_update_bits(component,
				      WCD9378_ANA_RX_SUPPLIES, BIT(0), BIT(0));
	atomic_inc(&wcd9378->rx_clk_cnt);

	return 0;
}

static int wcd9378_rx_clk_disable(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);

	if (!atomic_read(&wcd9378->rx_clk_cnt)) {
		dev_err(component->dev, "clk already disabled\n");
		return 0;
	}

	atomic_dec(&wcd9378->rx_clk_cnt);
	snd_soc_component_update_bits(component,
				      WCD9378_ANA_RX_SUPPLIES, BIT(0), 0x00);

	return 0;
}

static void wcd9378_hph_write_volume(struct snd_soc_component *component,
				     unsigned int msb_reg, unsigned int lsb_reg,
				     int steps)
{
	u16 gain = (steps - WCD9378_HPH_VOL_STEPS) * WCD9378_HPH_VOL_STEP;

	snd_soc_component_write(component, msb_reg, gain >> 8);
	snd_soc_component_write(component, lsb_reg, gain & 0xff);
}

/*
 * Channel volume only reaches the PA while both companders are off: with a
 * compander on, the PA gain follows the gain codes the RX macro sends over
 * SoundWire instead. Like the mute controls these are shadow writes, so they
 * take effect on the bank switch that commits the unmute below.
 */
static void wcd9378_hph_set_channel_volume(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);

	if (wcd9378->comp1_enable || wcd9378->comp2_enable)
		return;

	wcd9378_hph_write_volume(component, WCD9378_FU42_CH_VOL_CH1_MSB,
				 WCD9378_FU42_CH_VOL_CH1_LSB, wcd9378->hph_vol[0]);
	wcd9378_hph_write_volume(component, WCD9378_FU42_CH_VOL_CH2_MSB,
				 WCD9378_FU42_CH_VOL_CH2_LSB, wcd9378->hph_vol[1]);
}

static int wcd9378_hph_sequencer_enable(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int hph_mode = wcd9378->hph_mode;
	int ret = 0;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		if (wcd9378->txdev) {
			ret = pm_runtime_resume_and_get(wcd9378->txdev);
			if (ret < 0)
				dev_warn(component->dev,
					 "txdev pm_get failed: %d\n", ret);
			else
				set_bit(HPH_SEQ_TX_PM, &wcd9378->status_mask);
		}

		snd_soc_component_write(component, WCD9378_CMT_GRP_MASK, 0x02);
		/*
		 * SYS_USAGE_CTRL must select a profile with the RX0_RX1_HPH
		 * bit set, otherwise the HPH sequencer stays disabled and
		 * PDE47 writes have no effect.
		 */
		wcd9378_sys_usage_update(component, WCD9378_SYS_USAGE_RX0_RX1_HPH, true);

		if (!wcd9378->comp1_enable || !wcd9378->comp2_enable) {
			snd_soc_component_update_bits(component, WCD9378_HPH_UP_T7, 0x07, 0x07);
			snd_soc_component_update_bits(component, WCD9378_HPH_DN_T1, 0x07, 0x07);
		}

		if (hph_mode == CLS_AB || hph_mode == CLS_AB_HIFI ||
		    hph_mode == CLS_AB_LP || hph_mode == CLS_AB_LOHIFI)
			snd_soc_component_update_bits(component, WCD9378_CP_CP_DTOP_CTRL_14,
						      BIT(7), BIT(7));

		snd_soc_component_update_bits(component, WCD9378_IT41_USAGE, 0x03,
					      wcd9378_get_hph_pwr_level(hph_mode));

		snd_soc_component_update_bits(component, WCD9378_PDE47_REQ_PS, 0xff,
					      WCD9378_PDE_PS0_ON);

		wcd9378_hph_set_channel_volume(component);

		if (!wcd9378->comp1_enable || !wcd9378->comp2_enable)
			usleep_range(26000, 26100);
		else
			usleep_range(15000, 15100);

		snd_soc_component_write(component, WCD9378_FU42_MUTE_CH1_CN, 0x00);
		snd_soc_component_write(component, WCD9378_FU42_MUTE_CH2_CN, 0x00);
		wcd9378_sdw_commit(component, wcd9378);

		ret = wcd9378_pde_act_ps_check(component, WCD9378_PDE47_ACT_PS,
					       WCD9378_PDE_PS0_ON);
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component, WCD9378_PDE47_REQ_PS, 0xff,
					      WCD9378_PDE_PS3_OFF);

		if (!wcd9378->comp1_enable || !wcd9378->comp2_enable)
			usleep_range(30000, 30100);
		else
			usleep_range(17000, 17100);

		ret = wcd9378_pde_act_ps_check(component, WCD9378_PDE47_ACT_PS,
					       WCD9378_PDE_PS3_OFF);
		snd_soc_component_write(component, WCD9378_FU42_MUTE_CH1_CN, 0x01);
		snd_soc_component_write(component, WCD9378_FU42_MUTE_CH2_CN, 0x01);
		wcd9378_sdw_commit(component, wcd9378);
		wcd9378_sys_usage_update(component, WCD9378_SYS_USAGE_RX0_RX1_HPH, false);

		if (wcd9378->txdev &&
		    test_bit(HPH_SEQ_TX_PM, &wcd9378->status_mask)) {
			pm_runtime_put_autosuspend(wcd9378->txdev);
			clear_bit(HPH_SEQ_TX_PM, &wcd9378->status_mask);
		}
		break;
	default:
		break;
	}

	return ret;
}

static int wcd9378_codec_hphl_dac_event(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int hph_mode = wcd9378->hph_mode;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		if (wcd9378->txdev)
			pm_runtime_resume_and_get(wcd9378->txdev);
		wcd9378_rx_clk_enable(component);
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_CLK_CTL1,
					      BIT(7), 0x00);
		set_bit(HPH_COMP_DELAY, &wcd9378->status_mask);
		snd_soc_component_update_bits(component,
					      WCD9378_CDC_HPH_GAIN_CTL,
					      WCD9378_CDC_HPH_GAIN_CTL_HPHL_RX_EN,
					      WCD9378_CDC_HPH_GAIN_CTL_HPHL_RX_EN);
		snd_soc_component_update_bits(component, WCD9378_CDC_COMP_CTL_0,
					      WCD9378_CDC_COMP_CTL_0_HPHL_COMP_EN,
					      wcd9378->comp1_enable ?
					      WCD9378_CDC_COMP_CTL_0_HPHL_COMP_EN : 0);
		break;
	case SND_SOC_DAPM_POST_PMU:
		if (hph_mode == CLS_AB_HIFI || hph_mode == CLS_H_HIFI)
			snd_soc_component_update_bits(component,
						      WCD9378_HPH_RDAC_HD2_CTL_L,
						      0x0f, BIT(1));
		else if (hph_mode == CLS_H_LOHIFI)
			snd_soc_component_update_bits(component,
						      WCD9378_HPH_RDAC_HD2_CTL_L,
						      0x0f, 0x06);
		if (wcd9378->comp1_enable) {
			if (test_bit(HPH_COMP_DELAY, &wcd9378->status_mask)) {
				usleep_range(5000, 5110);
				clear_bit(HPH_COMP_DELAY, &wcd9378->status_mask);
			}
		}
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_TIMER1,
					      BIT(1), 0x00);
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_HD2_CTL_L,
					      0x0f, BIT(0));
		snd_soc_component_update_bits(component,
					      WCD9378_CDC_HPH_GAIN_CTL,
					      WCD9378_CDC_HPH_GAIN_CTL_HPHL_RX_EN, 0);
		if (wcd9378->txdev)
			pm_runtime_put_autosuspend(wcd9378->txdev);
		break;
	}

	return 0;
}

static int wcd9378_codec_hphr_dac_event(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int hph_mode = wcd9378->hph_mode;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_rx_clk_enable(component);
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_CLK_CTL1,
					      BIT(7), 0x00);
		set_bit(HPH_COMP_DELAY, &wcd9378->status_mask);
		snd_soc_component_update_bits(component,
					      WCD9378_CDC_HPH_GAIN_CTL,
					      WCD9378_CDC_HPH_GAIN_CTL_HPHR_RX_EN,
					      WCD9378_CDC_HPH_GAIN_CTL_HPHR_RX_EN);
		snd_soc_component_update_bits(component, WCD9378_CDC_COMP_CTL_0,
					      WCD9378_CDC_COMP_CTL_0_HPHR_COMP_EN,
					      wcd9378->comp2_enable ?
					      WCD9378_CDC_COMP_CTL_0_HPHR_COMP_EN : 0);
		break;
	case SND_SOC_DAPM_POST_PMU:
		if (hph_mode == CLS_AB_HIFI || hph_mode == CLS_H_HIFI)
			snd_soc_component_update_bits(component,
						      WCD9378_HPH_RDAC_HD2_CTL_R,
						      0x0f, BIT(1));
		else if (hph_mode == CLS_H_LOHIFI)
			snd_soc_component_update_bits(component,
						      WCD9378_HPH_RDAC_HD2_CTL_R,
						      0x0f, 0x06);
		if (wcd9378->comp2_enable) {
			if (test_bit(HPH_COMP_DELAY, &wcd9378->status_mask)) {
				usleep_range(5000, 5110);
				clear_bit(HPH_COMP_DELAY, &wcd9378->status_mask);
			}
		}
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_TIMER1,
					      BIT(1), 0x00);
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_HD2_CTL_R,
					      0x0f, BIT(0));
		snd_soc_component_update_bits(component,
					      WCD9378_CDC_HPH_GAIN_CTL,
					      WCD9378_CDC_HPH_GAIN_CTL_HPHR_RX_EN, 0);
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_hphl_pa(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int hph_mode = wcd9378->hph_mode;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* Wake the TX slave so its regmap is not in cache-only mode */
		if (wcd9378->txdev)
			pm_runtime_get_sync(wcd9378->txdev);
		snd_soc_component_update_bits(component,
					      WCD9378_ANA_HPH, BIT(5), BIT(5));
		usleep_range(100, 110);
		set_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		break;
	case SND_SOC_DAPM_POST_PMU:
		if (test_bit(HPH_PA_DELAY, &wcd9378->status_mask)) {
			if (!wcd9378->comp1_enable)
				usleep_range(20000, 20100);
			else
				usleep_range(7000, 7100);
			clear_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		}
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_TIMER1,
					      BIT(1), BIT(1));
		if (hph_mode == CLS_AB || hph_mode == CLS_AB_HIFI)
			snd_soc_component_update_bits(component,
						      WCD9378_ANA_RX_SUPPLIES,
						      BIT(1), BIT(1));
		enable_irq(wcd9378->hphl_pdm_wd_int);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		disable_irq_nosync(wcd9378->hphl_pdm_wd_int);
		set_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		/* MBHC notification intentionally omitted; MBHC not implemented yet */
		break;
	case SND_SOC_DAPM_POST_PMD:
		if (test_bit(HPH_PA_DELAY, &wcd9378->status_mask)) {
			if (!wcd9378->comp1_enable)
				usleep_range(20000, 20100);
			else
				usleep_range(7000, 7100);
			clear_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		}
		snd_soc_component_update_bits(component,
					      WCD9378_ANA_HPH, BIT(5), 0x00);
		if (wcd9378->txdev)
			pm_runtime_put_autosuspend(wcd9378->txdev);
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_hphr_pa(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int hph_mode = wcd9378->hph_mode;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* Wake the TX slave so its regmap is not in cache-only mode */
		if (wcd9378->txdev)
			pm_runtime_get_sync(wcd9378->txdev);
		snd_soc_component_update_bits(component,
					      WCD9378_ANA_HPH, BIT(4), BIT(4));
		usleep_range(100, 110);
		set_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		break;
	case SND_SOC_DAPM_POST_PMU:
		if (test_bit(HPH_PA_DELAY, &wcd9378->status_mask)) {
			if (wcd9378->comp2_enable)
				usleep_range(7000, 7100);
			else
				usleep_range(20000, 20100);
			clear_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		}
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_TIMER1,
					      BIT(1), BIT(1));
		if (hph_mode == CLS_AB || hph_mode == CLS_AB_HIFI)
			snd_soc_component_update_bits(component,
						      WCD9378_ANA_RX_SUPPLIES,
						      BIT(1), BIT(1));
		enable_irq(wcd9378->hphr_pdm_wd_int);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		disable_irq_nosync(wcd9378->hphr_pdm_wd_int);
		set_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		/* MBHC notification intentionally omitted; MBHC not implemented yet */
		break;
	case SND_SOC_DAPM_POST_PMD:
		if (test_bit(HPH_PA_DELAY, &wcd9378->status_mask)) {
			if (wcd9378->comp2_enable)
				usleep_range(7000, 7100);
			else
				usleep_range(20000, 20100);
			clear_bit(HPH_PA_DELAY, &wcd9378->status_mask);
		}
		snd_soc_component_update_bits(component,
					      WCD9378_ANA_HPH, BIT(4), 0x00);
		if (wcd9378->txdev)
			pm_runtime_put_autosuspend(wcd9378->txdev);
		break;
	}

	return 0;
}

static int wcd9378_enable_rx1(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);

	if (event == SND_SOC_DAPM_POST_PMD)
		wcd9378_rx_clk_disable(component);

	return 0;
}

static int wcd9378_enable_rx2(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);

	if (event == SND_SOC_DAPM_POST_PMD)
		wcd9378_rx_clk_disable(component);

	return 0;
}

static int wcd9378_micbias_control(struct snd_soc_component *component,
				   int micb_num, int req)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	int mb_index = micb_num - 1;
	u32 usage_reg;
	u8 usage_val;
	u8 pullup_bit;

	if (micb_num < MIC_BIAS_1 || micb_num > MIC_BIAS_3)
		return -EINVAL;

	usage_reg = wcd9378_smp_mic[mb_index].micb_reg;
	usage_val = wcd9378->micb_usage_val[mb_index];
	pullup_bit = BIT(mb_index);

	mutex_lock(&wcd9378->micb_lock);

	switch (req) {
	case MICB_ENABLE:
		wcd9378->micb_ref[mb_index]++;
		if (wcd9378->micb_ref[mb_index] == 1) {
			if (micb_num == MIC_BIAS_2) {
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK,
							      0x0c);
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_EN, 0x00);
			}
			snd_soc_component_update_bits(component, usage_reg,
						      0xff, usage_val);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB,
							      0xff, usage_val);
		}
		break;
	case MICB_DISABLE:
		if (wcd9378->micb_ref[mb_index] > 0)
			wcd9378->micb_ref[mb_index]--;
		if (wcd9378->micb_ref[mb_index] == 0 &&
		    wcd9378->pullup_ref[mb_index] > 0) {
			snd_soc_component_update_bits(component,
						      WCD9378_MB_PULLUP_EN,
						      pullup_bit, pullup_bit);
			snd_soc_component_update_bits(component, usage_reg, 0xff,
						      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB, 0xff,
							      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
		} else if (wcd9378->micb_ref[mb_index] == 0) {
			snd_soc_component_update_bits(component, usage_reg,
						      0xff, WCD9378_MICB_USAGE_OFF);
			if (micb_num == MIC_BIAS_2) {
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB,
							      0xff, WCD9378_MICB_USAGE_OFF);
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK,
							      0x0c);
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_EN,
							      WCD9378_ANA_MICB2_RAMP_EN);
			}
		}
		break;
	case MICB_PULLUP_ENABLE:
		wcd9378->pullup_ref[mb_index]++;
		if (wcd9378->pullup_ref[mb_index] == 1 &&
		    wcd9378->micb_ref[mb_index] == 0) {
			snd_soc_component_update_bits(component,
						      WCD9378_MB_PULLUP_EN,
						      pullup_bit, pullup_bit);
			snd_soc_component_update_bits(component, usage_reg, 0xff,
						      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB, 0xff,
							      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
		}
		break;
	case MICB_PULLUP_DISABLE:
		if (wcd9378->pullup_ref[mb_index] > 0)
			wcd9378->pullup_ref[mb_index]--;
		if (wcd9378->pullup_ref[mb_index] == 0 &&
		    wcd9378->micb_ref[mb_index] == 0) {
			snd_soc_component_update_bits(component,
						      WCD9378_MB_PULLUP_EN, pullup_bit, 0x00);
			snd_soc_component_update_bits(component, usage_reg, 0xff,
						      WCD9378_MICB_USAGE_PULL_DOWN);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB, 0xff,
							      WCD9378_MICB_USAGE_PULL_DOWN);
		}
		break;
	}

	mutex_unlock(&wcd9378->micb_lock);

	return 0;
}

static int wcd9378_codec_enable_micbias(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	int micb_num = w->shift;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_micbias_control(component, micb_num, MICB_ENABLE);
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(1000, 1100);
		break;
	case SND_SOC_DAPM_POST_PMD:
		wcd9378_micbias_control(component, micb_num, MICB_DISABLE);
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_micbias_pullup(struct snd_soc_dapm_widget *w,
					       struct snd_kcontrol *kcontrol,
					       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	int micb_num = w->shift;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_micbias_control(component, micb_num,
					MICB_PULLUP_ENABLE);
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(1000, 1100);
		break;
	case SND_SOC_DAPM_POST_PMD:
		wcd9378_micbias_control(component, micb_num,
					MICB_PULLUP_DISABLE);
		break;
	}

	return 0;
}

static int wcd9378_connect_port(struct wcd9378_sdw_priv *wcd, u8 port_idx,
				u8 ch_id, bool enable)
{
	struct sdw_port_config *port_config = &wcd->port_config[port_idx - 1];
	const struct wcd_sdw_ch_info *ch_info = &wcd->ch_info[ch_id];
	u8 port_num = ch_info->port_num;
	u8 ch_mask = ch_info->ch_mask;
	u8 mstr_port_num, mstr_ch_mask;
	struct sdw_slave *sdev = wcd->sdev;

	port_config->num = port_num;

	mstr_port_num = sdev->m_port_map[port_num];
	mstr_ch_mask = ch_info->master_ch_mask;

	if (enable) {
		port_config->ch_mask |= ch_mask;
		wcd->master_channel_map[mstr_port_num] |= mstr_ch_mask;
	} else {
		port_config->ch_mask &= ~ch_mask;
		wcd->master_channel_map[mstr_port_num] &= ~mstr_ch_mask;
	}

	return 0;
}

static int wcd9378_get_swr_port(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(comp->dev);
	struct wcd9378_sdw_priv *wcd;
	int dai_id = mixer->shift;
	int ch_idx = mixer->reg;
	int portidx;

	wcd = wcd9378->sdw_priv[dai_id];
	portidx = wcd->ch_info[ch_idx].port_num;

	ucontrol->value.integer.value[0] = wcd->port_enable[portidx];

	return 0;
}

static int wcd9378_set_swr_port(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(comp->dev);
	struct wcd9378_sdw_priv *wcd;
	int dai_id = mixer->shift;
	int ch_idx = mixer->reg;
	int portidx;
	bool enable;

	wcd = wcd9378->sdw_priv[dai_id];
	portidx = wcd->ch_info[ch_idx].port_num;

	enable = ucontrol->value.integer.value[0];

	if (enable == wcd->port_enable[portidx]) {
		wcd9378_connect_port(wcd, portidx, ch_idx, enable);
		return 0;
	}

	wcd->port_enable[portidx] = enable;
	wcd9378_connect_port(wcd, portidx, ch_idx, enable);

	return 1;
}

static int wcd9378_get_compander(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(comp->dev);
	bool hphr = mixer->shift;

	ucontrol->value.integer.value[0] = hphr ? wcd9378->comp2_enable :
						  wcd9378->comp1_enable;

	return 0;
}

/*
 * The compander gain codes are generated by the RX macro and carried to the
 * codec over its own SoundWire channels, so enabling a compander means both
 * flagging it here -- the HPH DAC and sequencer events consume the flag -- and
 * connecting the matching COMP channel, as for any other RX channel.
 */
static int wcd9378_set_compander(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(comp->dev);
	bool enable = ucontrol->value.integer.value[0];
	struct wcd9378_sdw_priv *wcd;
	bool hphr = mixer->shift;
	int ch_idx = mixer->reg;
	int portidx;

	if (hphr) {
		if (enable == wcd9378->comp2_enable)
			return 0;

		wcd9378->comp2_enable = enable;
	} else {
		if (enable == wcd9378->comp1_enable)
			return 0;

		wcd9378->comp1_enable = enable;
	}

	wcd = wcd9378->sdw_priv[AIF1_PB];
	portidx = wcd->ch_info[ch_idx].port_num;

	wcd9378_connect_port(wcd, portidx, ch_idx, enable);

	return 1;
}

static int wcd9378_hph_get_gain(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(comp->dev);

	ucontrol->value.integer.value[0] = wcd9378->hph_vol[mixer->shift];

	return 0;
}

/*
 * The gain is programmed by the HPH sequencer when the path powers up, so a
 * change made while the headphone is running takes effect on its next
 * power-up.
 */
static int wcd9378_hph_put_gain(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(comp->dev);
	unsigned int steps = ucontrol->value.integer.value[0];

	if (steps > WCD9378_HPH_VOL_STEPS)
		return -EINVAL;

	if (steps == wcd9378->hph_vol[mixer->shift])
		return 0;

	wcd9378->hph_vol[mixer->shift] = steps;

	return 1;
}

static int wcd9378_tx_mode_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	int adc = e->shift_l;

	ucontrol->value.enumerated.item[0] = wcd9378->tx_mode[adc];

	return 0;
}

static int wcd9378_tx_mode_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	int adc = e->shift_l;
	u32 mode_val = ucontrol->value.enumerated.item[0];

	if (mode_val >= e->items)
		return -EINVAL;

	if (mode_val == wcd9378->tx_mode[adc])
		return 0;

	wcd9378->tx_mode[adc] = mode_val;

	return 1;
}

static int wcd9378_rx_hph_mode_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);

	ucontrol->value.enumerated.item[0] = wcd9378->hph_mode;

	return 0;
}

static int wcd9378_rx_hph_mode_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	u32 mode_val = ucontrol->value.enumerated.item[0];

	if (mode_val == wcd9378->hph_mode)
		return 0;

	wcd9378->hph_mode = mode_val;

	return 1;
}

static const char * const tx_mode_mux_text[] = {
	"ADC_INVALID", "ADC_HIFI", "ADC_LO_HIF", "ADC_NORMAL", "ADC_LP",
};

/* Indices match enum wcd_clsh_mode; index 0 is not a usable HPH mode */
static const char * const rx_hph_mode_mux_text[] = {
	"CLS_H_INVALID", "CLS_H_HIFI", "CLS_H_LP", "CLS_AB", "CLS_H_LOHIFI",
	"CLS_H_ULP", "CLS_AB_HIFI", "CLS_AB_LP", "CLS_AB_LOHIFI",
};

static const struct soc_enum rx_hph_mode_mux_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(rx_hph_mode_mux_text),
			    rx_hph_mode_mux_text);

static const struct soc_enum tx0_mode_enum =
	SOC_ENUM_SINGLE(SND_SOC_NOPM, 0, ARRAY_SIZE(tx_mode_mux_text),
			tx_mode_mux_text);
static const struct soc_enum tx1_mode_enum =
	SOC_ENUM_SINGLE(SND_SOC_NOPM, 1, ARRAY_SIZE(tx_mode_mux_text),
			tx_mode_mux_text);
static const struct soc_enum tx2_mode_enum =
	SOC_ENUM_SINGLE(SND_SOC_NOPM, 2, ARRAY_SIZE(tx_mode_mux_text),
			tx_mode_mux_text);

static const struct snd_kcontrol_new wcd9378_snd_controls[] = {
	SOC_SINGLE_TLV("ADC1 Volume", WCD9378_ANA_TX_CH1, 0, 20, 0,
		       analog_gain),
	SOC_SINGLE_TLV("ADC2 Volume", WCD9378_ANA_TX_CH2, 0, 20, 0,
		       analog_gain),
	SOC_SINGLE_TLV("ADC3 Volume", WCD9378_ANA_TX_CH3, 0, 20, 0,
		       analog_gain),

	SOC_ENUM_EXT("TX0 MODE", tx0_mode_enum,
		     wcd9378_tx_mode_get, wcd9378_tx_mode_put),
	SOC_ENUM_EXT("TX1 MODE", tx1_mode_enum,
		     wcd9378_tx_mode_get, wcd9378_tx_mode_put),
	SOC_ENUM_EXT("TX2 MODE", tx2_mode_enum,
		     wcd9378_tx_mode_get, wcd9378_tx_mode_put),

	SOC_ENUM_EXT("RX HPH Mode", rx_hph_mode_mux_enum,
		     wcd9378_rx_hph_mode_get, wcd9378_rx_hph_mode_put),

	SOC_SINGLE_EXT_TLV("HPHL Volume", SND_SOC_NOPM, 0, WCD9378_HPH_VOL_STEPS, 0,
			   wcd9378_hph_get_gain, wcd9378_hph_put_gain, hph_gain),
	SOC_SINGLE_EXT_TLV("HPHR Volume", SND_SOC_NOPM, 1, WCD9378_HPH_VOL_STEPS, 0,
			   wcd9378_hph_get_gain, wcd9378_hph_put_gain, hph_gain),

	SOC_SINGLE_EXT("ADC1 Switch", WCD9378_ADC1, AIF1_CAP, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("ADC2 Switch", WCD9378_ADC2, AIF1_CAP, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("ADC3 Switch", WCD9378_ADC3, AIF1_CAP, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),

	SOC_SINGLE_EXT("HPHL Switch", WCD9378_HPH_L, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("HPHR Switch", WCD9378_HPH_R, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("CLSH Switch", WCD9378_CLSH, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),

	SOC_SINGLE_EXT("HPHL_COMP Switch", WCD9378_COMP_L, 0, 1, 0,
		       wcd9378_get_compander, wcd9378_set_compander),
	SOC_SINGLE_EXT("HPHR_COMP Switch", WCD9378_COMP_R, 1, 1, 0,
		       wcd9378_get_compander, wcd9378_set_compander),
};

static const char * const adc1_mux_text[] = {
	"CH1_AMIC_DISABLE", "CH1_AMIC1", "CH1_AMIC2", "CH1_AMIC3", "CH1_AMIC4",
};

static const char * const adc2_mux_text[] = {
	"CH2_AMIC_DISABLE", "CH2_AMIC1", "CH2_AMIC2", "CH2_AMIC3", "CH2_AMIC4",
};

static const char * const adc3_mux_text[] = {
	"CH3_AMIC_DISABLE", "CH3_AMIC1", "CH3_AMIC3", "CH3_AMIC4",
};

static const struct soc_enum adc1_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_TX_NEW_CH12_MUX, 0,
			ARRAY_SIZE(adc1_mux_text), adc1_mux_text);
static const struct soc_enum adc2_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_TX_NEW_CH12_MUX, 3,
			ARRAY_SIZE(adc2_mux_text), adc2_mux_text);
static const struct soc_enum adc3_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_TX_NEW_CH34_MUX, 0,
			ARRAY_SIZE(adc3_mux_text), adc3_mux_text);

static const struct snd_kcontrol_new adc1_mux = SOC_DAPM_ENUM("ADC1 MUX", adc1_mux_enum);
static const struct snd_kcontrol_new adc2_mux = SOC_DAPM_ENUM("ADC2 MUX", adc2_mux_enum);
static const struct snd_kcontrol_new adc3_mux = SOC_DAPM_ENUM("ADC3 MUX", adc3_mux_enum);

static const struct snd_kcontrol_new tx0_seq_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);
static const struct snd_kcontrol_new tx1_seq_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);
static const struct snd_kcontrol_new tx2_seq_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);

static const struct snd_kcontrol_new hphl_rdac_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0)
};

static const struct snd_kcontrol_new hphr_rdac_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0)
};

static const struct snd_soc_dapm_widget wcd9378_dapm_widgets[] = {
	/* Analog mic inputs */
	SND_SOC_DAPM_INPUT("AMIC1"),
	SND_SOC_DAPM_INPUT("AMIC2"),
	SND_SOC_DAPM_INPUT("AMIC3"),
	SND_SOC_DAPM_INPUT("AMIC4"),

	/* RX (HPH) input ports */
	SND_SOC_DAPM_INPUT("IN1_HPHL"),
	SND_SOC_DAPM_INPUT("IN2_HPHR"),

	/* RX supply widgets */
	SND_SOC_DAPM_SUPPLY("VDD_BUCK", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY_S("CLS_H_PORT", 1, SND_SOC_NOPM, 0, 0, NULL, 0),

	/* RX mixer widgets */
	SND_SOC_DAPM_MIXER_E("RX1", SND_SOC_NOPM, 0, 0, NULL, 0,
			     wcd9378_enable_rx1,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("RX2", SND_SOC_NOPM, 0, 0, NULL, 0,
			     wcd9378_enable_rx2,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),

	/* HPH DAC widgets */
	SND_SOC_DAPM_DAC_E("RDAC1", NULL, SND_SOC_NOPM, 0, 0,
			   wcd9378_codec_hphl_dac_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			   SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_DAC_E("RDAC2", NULL, SND_SOC_NOPM, 0, 0,
			   wcd9378_codec_hphr_dac_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			   SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("HPH SEQUENCER", SND_SOC_NOPM, 0, 0, NULL, 0,
			     wcd9378_hph_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),

	/* RDAC switch mixers */
	SND_SOC_DAPM_MIXER("HPHL_RDAC", SND_SOC_NOPM, 0, 0,
			   hphl_rdac_switch, ARRAY_SIZE(hphl_rdac_switch)),
	SND_SOC_DAPM_MIXER("HPHR_RDAC", SND_SOC_NOPM, 0, 0,
			   hphr_rdac_switch, ARRAY_SIZE(hphr_rdac_switch)),

	/* HPH PA widgets */
	SND_SOC_DAPM_PGA_E("HPHL PGA", WCD9378_ANA_HPH, 7, 0, NULL, 0,
			   wcd9378_codec_enable_hphl_pa,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			   SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_PGA_E("HPHR PGA", WCD9378_ANA_HPH, 6, 0, NULL, 0,
			   wcd9378_codec_enable_hphr_pa,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			   SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),

	/* RX (HPH) output ports */
	SND_SOC_DAPM_OUTPUT("HPHL"),
	SND_SOC_DAPM_OUTPUT("HPHR"),

	/* ADC input muxes */
	SND_SOC_DAPM_MUX("ADC1 MUX", SND_SOC_NOPM, 0, 0, &adc1_mux),
	SND_SOC_DAPM_MUX("ADC2 MUX", SND_SOC_NOPM, 0, 0, &adc2_mux),
	SND_SOC_DAPM_MUX("ADC3 MUX", SND_SOC_NOPM, 0, 0, &adc3_mux),

	/* SDCA TX sequencers (widget shift = ADC index) */
	SND_SOC_DAPM_MIXER_E("TX0 SEQUENCER", SND_SOC_NOPM, 0, 0,
			     &tx0_seq_switch, 1, wcd9378_tx_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("TX1 SEQUENCER", SND_SOC_NOPM, 1, 0,
			     &tx1_seq_switch, 1, wcd9378_tx_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("TX2 SEQUENCER", SND_SOC_NOPM, 2, 0,
			     &tx2_seq_switch, 1, wcd9378_tx_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),

	/* Micbias supplies (widget shift = micbias number) */
	SND_SOC_DAPM_SUPPLY("MIC BIAS1", SND_SOC_NOPM, MIC_BIAS_1, 0,
			    wcd9378_codec_enable_micbias,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("MIC BIAS2", SND_SOC_NOPM, MIC_BIAS_2, 0,
			    wcd9378_codec_enable_micbias,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("MIC BIAS3", SND_SOC_NOPM, MIC_BIAS_3, 0,
			    wcd9378_codec_enable_micbias,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),

	SND_SOC_DAPM_SUPPLY("VA MIC BIAS1", SND_SOC_NOPM, MIC_BIAS_1, 0,
			    wcd9378_codec_enable_micbias_pullup,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("VA MIC BIAS2", SND_SOC_NOPM, MIC_BIAS_2, 0,
			    wcd9378_codec_enable_micbias_pullup,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("VA MIC BIAS3", SND_SOC_NOPM, MIC_BIAS_3, 0,
			    wcd9378_codec_enable_micbias_pullup,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),

	/* Outputs towards the SoundWire TX bus / LPASS TX macro */
	SND_SOC_DAPM_OUTPUT("ADC1_OUTPUT"),
	SND_SOC_DAPM_OUTPUT("ADC2_OUTPUT"),
	SND_SOC_DAPM_OUTPUT("ADC3_OUTPUT"),
};

static const struct snd_soc_dapm_route wcd9378_audio_map[] = {
	{ "ADC1_OUTPUT", NULL, "TX0 SEQUENCER" },
	{ "TX0 SEQUENCER", "Switch", "ADC1 MUX" },
	{ "ADC1 MUX", "CH1_AMIC1", "AMIC1" },
	{ "ADC1 MUX", "CH1_AMIC2", "AMIC2" },
	{ "ADC1 MUX", "CH1_AMIC3", "AMIC3" },
	{ "ADC1 MUX", "CH1_AMIC4", "AMIC4" },

	{ "ADC2_OUTPUT", NULL, "TX1 SEQUENCER" },
	{ "TX1 SEQUENCER", "Switch", "ADC2 MUX" },
	{ "ADC2 MUX", "CH2_AMIC1", "AMIC1" },
	{ "ADC2 MUX", "CH2_AMIC2", "AMIC2" },
	{ "ADC2 MUX", "CH2_AMIC3", "AMIC3" },
	{ "ADC2 MUX", "CH2_AMIC4", "AMIC4" },

	{ "ADC3_OUTPUT", NULL, "TX2 SEQUENCER" },
	{ "TX2 SEQUENCER", "Switch", "ADC3 MUX" },
	{ "ADC3 MUX", "CH3_AMIC1", "AMIC1" },
	{ "ADC3 MUX", "CH3_AMIC3", "AMIC3" },
	{ "ADC3 MUX", "CH3_AMIC4", "AMIC4" },

	{ "IN1_HPHL", NULL, "VDD_BUCK" },
	{ "IN1_HPHL", NULL, "CLS_H_PORT" },
	{ "RX1", NULL, "IN1_HPHL" },
	{ "HPH SEQUENCER", NULL, "RX1" },
	{ "RDAC1", NULL, "HPH SEQUENCER" },
	{ "HPHL_RDAC", "Switch", "RDAC1" },
	{ "HPHL PGA", NULL, "HPHL_RDAC" },
	{ "HPHL", NULL, "HPHL PGA" },

	{ "IN2_HPHR", NULL, "VDD_BUCK" },
	{ "IN2_HPHR", NULL, "CLS_H_PORT" },
	{ "RX2", NULL, "IN2_HPHR" },
	{ "HPH SEQUENCER", NULL, "RX2" },
	{ "RDAC2", NULL, "HPH SEQUENCER" },
	{ "HPHR_RDAC", "Switch", "RDAC2" },
	{ "HPHR PGA", NULL, "HPHR_RDAC" },
	{ "HPHR", NULL, "HPHR PGA" },
};

/*
 * Map the DT micbias millivolt values onto ITxx_MICB usage codes;
 * non-standard voltages go through the sequencer remap table.
 */
static void wcd9378_set_micb_usage_vals(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	static const u32 remap_regs[] = {
		WCD9378_MICB_REMAP_TABLE_VAL_3,
		WCD9378_MICB_REMAP_TABLE_VAL_4,
		WCD9378_MICB_REMAP_TABLE_VAL_5,
	};
	int i, vout;

	for (i = 0; i < WCD9378_MAX_MICBIAS; i++) {
		switch (wcd9378->common.micb_mv[i]) {
		case 1200:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_1P2V;
			break;
		case 1800:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_1P8V_OR_PULLUP;
			break;
		case 2200:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P2V;
			break;
		case 2500:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P5V;
			break;
		case 2700:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P7V;
			break;
		case 2750:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P75V;
			break;
		case 2800:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P8V;
			break;
		default:
			vout = wcd_get_micb_vout_ctl_val(component->dev,
							 wcd9378->common.micb_mv[i]);
			if (vout < 0) {
				wcd9378->micb_usage_val[i] =
					WCD9378_MICB_USAGE_1P8V_OR_PULLUP;
				break;
			}
			snd_soc_component_update_bits(component, remap_regs[i],
						      0xff, vout);
			wcd9378->micb_usage_val[i] =
				WCD9378_MICB_USAGE_REMAP_TABLE_3 + i;
			break;
		}
	}
}

static const struct regmap_irq wcd9378_irqs[WCD9378_NUM_IRQS] = {
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_BUTTON_PRESS_DET,	0, BIT(0)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_BUTTON_RELEASE_DET,	0, BIT(1)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_ELECT_INS_REM_DET,	0, BIT(2)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_ELECT_INS_REM_LEG_DET,	0, BIT(3)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_SW_DET,		0, BIT(4)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_OCP_INT,		0, BIT(5)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_CNP_INT,		0, BIT(6)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_OCP_INT,		0, BIT(7)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_CNP_INT,		1, BIT(0)),
	REGMAP_IRQ_REG(WCD9378_IRQ_EAR_CNP_INT,		1, BIT(1)),
	REGMAP_IRQ_REG(WCD9378_IRQ_EAR_SCD_INT,		1, BIT(2)),
	REGMAP_IRQ_REG(WCD9378_IRQ_AUX_CNP_INT,		1, BIT(3)),
	REGMAP_IRQ_REG(WCD9378_IRQ_AUX_SCD_INT,		1, BIT(4)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_PDM_WD_INT,		1, BIT(5)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_PDM_WD_INT,		1, BIT(6)),
	REGMAP_IRQ_REG(WCD9378_IRQ_AUX_PDM_WD_INT,		1, BIT(7)),
	REGMAP_IRQ_REG(WCD9378_IRQ_LDORT_SCD_INT,		2, BIT(0)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_MOISTURE_INT,		2, BIT(1)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_SURGE_DET_INT,		2, BIT(2)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_SURGE_DET_INT,		2, BIT(3)),
	REGMAP_IRQ_REG(WCD9378_IRQ_SAPU_PROT_MODE_CHG,		2, BIT(6)),
};

static int wcd9378_handle_post_irq(void *data)
{
	struct wcd9378_priv *wcd9378 = data;

	/* Clear SDCA interrupt status registers (RW1C) */
	regmap_write(wcd9378->regmap, WCD9378_SWRS_SCP_SDCA_INTSTAT_1, 0xff);
	regmap_write(wcd9378->regmap, WCD9378_SWRS_SCP_SDCA_INTSTAT_2, 0xff);
	regmap_write(wcd9378->regmap, WCD9378_SWRS_SCP_SDCA_INTSTAT_3, 0xff);

	return IRQ_HANDLED;
}

static const struct regmap_irq_chip wcd9378_regmap_irq_chip = {
	.name = "wcd9378",
	.irqs = wcd9378_irqs,
	.num_irqs = ARRAY_SIZE(wcd9378_irqs),
	.num_regs = 3,
	.status_base = WCD9378_SWRS_SCP_SDCA_INTSTAT_1,
	/* SDCA_INTMASK is an unmask register: a set bit enables the source */
	.unmask_base = WCD9378_SWRS_SCP_SDCA_INTMASK_1,
	.ack_base = WCD9378_SWRS_SCP_SDCA_INTSTAT_1,
	.use_ack = 1,
	.clear_ack = 1,
	.runtime_pm = true,
	.handle_post_irq = wcd9378_handle_post_irq,
	/* irq_drv_data is set on the per-instance copy made in wcd9378_irq_init() */
};

/*
 * Setup a virtual interrupt domain to hook regmap_irq. The root domain
 * has a single interrupt whose mapping triggers the regmap_irq handler:
 *
 *   soundwire interrupt_callback()
 *   \- handle_nested_irq(0)
 *      \- regmap_irq_thread()
 *          \- handle_nested_irq(i)
 */
static const struct irq_chip wcd9378_irq_chip = {
	.name = "WCD9378",
};

static int wcd9378_irq_chip_map(struct irq_domain *irqd, unsigned int virq,
				irq_hw_number_t hw)
{
	irq_set_chip_and_handler(virq, &wcd9378_irq_chip, handle_simple_irq);
	irq_set_nested_thread(virq, 1);
	irq_set_noprobe(virq);

	return 0;
}

static const struct irq_domain_ops wcd9378_domain_ops = {
	.map = wcd9378_irq_chip_map,
};

static int wcd9378_irq_init(struct wcd9378_priv *wcd9378, struct device *dev)
{
	struct regmap_irq_chip *chip_desc;

	wcd9378->virq = irq_domain_create_linear(NULL, 1, &wcd9378_domain_ops, NULL);
	if (!wcd9378->virq) {
		dev_err(dev, "%s: Failed to add IRQ domain\n", __func__);
		return -EINVAL;
	}

	/*
	 * regmap-irq keeps the descriptor by reference and passes
	 * irq_drv_data to handle_post_irq(), so take a per-instance
	 * copy and point it at this codec.
	 */
	chip_desc = devm_kmemdup(dev, &wcd9378_regmap_irq_chip,
				 sizeof(wcd9378_regmap_irq_chip), GFP_KERNEL);
	if (!chip_desc)
		return -ENOMEM;

	chip_desc->irq_drv_data = wcd9378;
	wcd9378->chip_desc = chip_desc;

	return devm_regmap_add_irq_chip(dev, wcd9378->regmap,
					irq_create_mapping(wcd9378->virq, 0),
					IRQF_ONESHOT, 0,
					wcd9378->chip_desc,
					&wcd9378->irq_chip);
}

/*
 * HPHL/HPHR PDM watchdog interrupt threaded handler. These are enabled
 * while the corresponding PA is powered so the regmap_irq core acks them
 * and keeps PDM in sync; there is nothing else to do here.
 */
static irqreturn_t wcd9378_wd_handle_irq(int irq, void *data)
{
	return IRQ_HANDLED;
}

static int wcd9378_soc_codec_probe(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);
	struct device *dev = component->dev;
	unsigned int part0 = 0, part1 = 0;
	int ret;

	/*
	 * Flow up to this point: the TX probe reset the codec and added the
	 * component master, the RX probe registered its component, and the
	 * master's bind then registered this snd_soc component. io_init()
	 * below programs the analog core and must hit an enumerated codec
	 * with the bus clock indicated, so first wait out both slaves'
	 * post-reset (re-)enumeration; this codec probe is the earliest
	 * point where all of that holds.
	 */
	ret = sdw_slave_wait_for_init(wcd9378->tx_sdw_dev, 5000);
	if (ret)
		return ret;

	ret = sdw_slave_wait_for_init(dev_to_sdw_dev(wcd9378->rxdev), 5000);
	if (ret)
		return ret;

	snd_soc_component_init_regmap(component, wcd9378->regmap);

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;

	regmap_read(wcd9378->regmap, WCD9378_DEV_PART_ID_0, &part0);
	regmap_read(wcd9378->regmap, WCD9378_DEV_PART_ID_1, &part1);
	dev_dbg(dev, "WCD9378 part id %#x\n", (part1 << 8) | part0);

	/*
	 * SDCA interrupt type configuration. Nothing consumes these
	 * interrupts yet (no MBHC support); kept so the bring-up sequence
	 * validated on hardware is unchanged.
	 */
	snd_soc_component_write(component, WCD9378_SWRS_SCP_SDCA_INTRTYPE_1, 0xff);
	snd_soc_component_write(component, WCD9378_SWRS_SCP_SDCA_INTRTYPE_2, 0x0b);
	snd_soc_component_write(component, WCD9378_SWRS_SCP_SDCA_INTRTYPE_3, 0xff);

	wcd9378_io_init(component);
	wcd9378_set_micb_usage_vals(component);

	ret = wcd9378_irq_init(wcd9378, dev);
	if (ret) {
		dev_err(dev, "IRQ init failed: %d\n", ret);
		goto err_pm_put;
	}

	/* let the SoundWire alert handlers dispatch into the regmap_irq domain */
	wcd9378->sdw_priv[AIF1_PB]->slave_irq = wcd9378->virq;
	wcd9378->sdw_priv[AIF1_CAP]->slave_irq = wcd9378->virq;

	wcd9378->hphr_pdm_wd_int = regmap_irq_get_virq(wcd9378->irq_chip,
						       WCD9378_IRQ_HPHR_PDM_WD_INT);
	wcd9378->hphl_pdm_wd_int = regmap_irq_get_virq(wcd9378->irq_chip,
						       WCD9378_IRQ_HPHL_PDM_WD_INT);

	ret = request_threaded_irq(wcd9378->hphr_pdm_wd_int, NULL,
				   wcd9378_wd_handle_irq,
				   IRQF_ONESHOT | IRQF_TRIGGER_RISING,
				   "HPHR PDM WD INT", wcd9378);
	if (ret) {
		dev_err(dev, "Failed to request HPHR WD interrupt (%d)\n", ret);
		goto err_pm_put;
	}

	ret = request_threaded_irq(wcd9378->hphl_pdm_wd_int, NULL,
				   wcd9378_wd_handle_irq,
				   IRQF_ONESHOT | IRQF_TRIGGER_RISING,
				   "HPHL PDM WD INT", wcd9378);
	if (ret) {
		dev_err(dev, "Failed to request HPHL WD interrupt (%d)\n", ret);
		goto err_free_hphr_pdm_wd_int;
	}

	/* Disable watchdog interrupts until the corresponding PA is enabled */
	disable_irq_nosync(wcd9378->hphr_pdm_wd_int);
	disable_irq_nosync(wcd9378->hphl_pdm_wd_int);

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	return 0;

err_free_hphr_pdm_wd_int:
	free_irq(wcd9378->hphr_pdm_wd_int, wcd9378);
err_pm_put:
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	return ret;
}

static void wcd9378_soc_codec_remove(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(component->dev);

	free_irq(wcd9378->hphl_pdm_wd_int, wcd9378);
	free_irq(wcd9378->hphr_pdm_wd_int, wcd9378);
}

static const struct snd_soc_component_driver soc_codec_dev_wcd9378 = {
	.name = "wcd9378_codec",
	.probe = wcd9378_soc_codec_probe,
	.remove = wcd9378_soc_codec_remove,
	.controls = wcd9378_snd_controls,
	.num_controls = ARRAY_SIZE(wcd9378_snd_controls),
	.dapm_widgets = wcd9378_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(wcd9378_dapm_widgets),
	.dapm_routes = wcd9378_audio_map,
	.num_dapm_routes = ARRAY_SIZE(wcd9378_audio_map),
	.endianness = 1,
};

static int wcd9378_codec_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params,
				   struct snd_soc_dai *dai)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];

	return wcd9378_sdw_hw_params(wcd, substream, params, dai);
}

static int wcd9378_codec_free(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];

	return sdw_stream_remove_slave(wcd->sdev, wcd->sruntime);
}

static int wcd9378_codec_set_sdw_stream(struct snd_soc_dai *dai,
					void *stream, int direction)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];

	wcd->sruntime = stream;

	return 0;
}

static int wcd9378_get_channel_map(const struct snd_soc_dai *dai,
				   unsigned int *tx_num, unsigned int *tx_slot,
				   unsigned int *rx_num, unsigned int *rx_slot)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];
	int i;

	switch (dai->id) {
	case AIF1_PB:
		if (!rx_slot || !rx_num) {
			dev_err(dai->dev, "Invalid rx_slot %p or rx_num %p\n",
				rx_slot, rx_num);
			return -EINVAL;
		}

		for (i = 0; i < SDW_MAX_PORTS; i++)
			rx_slot[i] = wcd->master_channel_map[i];

		*rx_num = i;
		break;
	case AIF1_CAP:
		if (!tx_slot || !tx_num) {
			dev_err(dai->dev, "Invalid tx_slot %p or tx_num %p\n",
				tx_slot, tx_num);
			return -EINVAL;
		}

		for (i = 0; i < SDW_MAX_PORTS; i++)
			tx_slot[i] = wcd->master_channel_map[i];

		*tx_num = i;
		break;
	default:
		break;
	}

	return 0;
}

static const struct snd_soc_dai_ops wcd9378_sdw_dai_ops = {
	.hw_params = wcd9378_codec_hw_params,
	.hw_free = wcd9378_codec_free,
	.set_stream = wcd9378_codec_set_sdw_stream,
	.get_channel_map = wcd9378_get_channel_map,
};

#define WCD9378_RATES (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |\
		       SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000 |\
		       SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_192000)
#define WCD9378_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |\
			 SNDRV_PCM_FMTBIT_S24_3LE | SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver wcd9378_dais[] = {
	[0] = {
		.name = "wcd9378-sdw-rx",
		.playback = {
			.stream_name = "WCD AIF Playback",
			.rates = WCD9378_RATES,
			.formats = WCD9378_FORMATS,
			.rate_min = 8000,
			.rate_max = 192000,
			.channels_min = 1,
			.channels_max = 4,
		},
		.ops = &wcd9378_sdw_dai_ops,
	},
	[1] = {
		.name = "wcd9378-sdw-tx",
		.capture = {
			.stream_name = "WCD AIF Capture",
			.rates = WCD9378_RATES,
			.formats = WCD9378_FORMATS,
			.rate_min = 8000,
			.rate_max = 192000,
			.channels_min = 1,
			.channels_max = 4,
		},
		.ops = &wcd9378_sdw_dai_ops,
	},
};

static int wcd9378_bind(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dev);
	int ret;

	ret = component_bind_all(dev, wcd9378);
	if (ret) {
		dev_err(dev, "Slave bind failed, ret = %d\n", ret);
		return ret;
	}

	wcd9378->rxdev = of_sdw_find_device_by_node(wcd9378->rxnode);
	if (!wcd9378->rxdev) {
		dev_err(dev, "could not find rx slave with matching of node\n");
		ret = -EINVAL;
		goto err_component_unbind;
	}

	wcd9378->sdw_priv[AIF1_PB] = dev_get_drvdata(wcd9378->rxdev);
	wcd9378->sdw_priv[AIF1_PB]->wcd9378 = wcd9378;

	/*
	 * As TX is the main CSR reg interface, it should not be suspended
	 * first. Explicitly add the dependency link.
	 */
	if (!device_link_add(wcd9378->rxdev, dev,
			     DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME)) {
		dev_err(dev, "Could not devlink TX and RX\n");
		ret = -EINVAL;
		goto err_put_rxdev;
	}

	/*
	 * The SDCA function engine dies when the TX bus enters clock-stop
	 * and only a codec reset revives it - registers keep their values
	 * so a regcache sync or a FUNC_ACT re-toggle does not help. The
	 * only way to avoid it is to keep the TX bus out of clock-stop, so
	 * keep this device (and thus its bus) runtime-active while the
	 * codec is bound.
	 */
	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0) {
		dev_err(dev, "could not resume TX device\n");
		goto err_remove_link;
	}

	ret = snd_soc_register_component(dev, &soc_codec_dev_wcd9378,
					 wcd9378_dais, ARRAY_SIZE(wcd9378_dais));
	if (ret) {
		dev_err(dev, "Codec registration failed\n");
		pm_runtime_put_sync(dev);
		goto err_remove_link;
	}

	return 0;

err_remove_link:
	device_link_remove(wcd9378->rxdev, dev);
err_put_rxdev:
	put_device(wcd9378->rxdev);
err_component_unbind:
	component_unbind_all(dev, wcd9378);
	return ret;
}

static void wcd9378_unbind(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dev);

	snd_soc_unregister_component(dev);
	pm_runtime_put_sync(dev);
	device_link_remove(wcd9378->rxdev, dev);
	component_unbind_all(dev, wcd9378);
	put_device(wcd9378->rxdev);
}

static const struct component_master_ops wcd9378_comp_ops = {
	.bind = wcd9378_bind,
	.unbind = wcd9378_unbind,
};

/*
 * The codec has no representation of its own on any bus: the TX SoundWire
 * device is the one that reaches the control register space, so it owns the
 * reset line, the supplies and the mic-bias description, and it aggregates
 * the data-only RX device named by its qcom,rx-device phandle.
 */
int wcd9378_tx_master_probe(struct device *dev, struct wcd9378_sdw_priv *wcd)
{
	struct component_match *match = NULL;
	struct wcd9378_priv *wcd9378;
	int ret, i;

	wcd9378 = devm_kzalloc(dev, sizeof(*wcd9378), GFP_KERNEL);
	if (!wcd9378)
		return -ENOMEM;

	mutex_init(&wcd9378->micb_lock);
	mutex_init(&wcd9378->sys_usage_lock);
	for (i = 0; i < ARRAY_SIZE(wcd9378->tx_sys_bit); i++)
		wcd9378->tx_sys_bit[i] = -1;
	for (i = 0; i < ARRAY_SIZE(wcd9378->hph_vol); i++)
		wcd9378->hph_vol[i] = WCD9378_HPH_VOL_STEPS;
	wcd9378->common.dev = dev;
	wcd9378->common.max_bias = WCD9378_MAX_MICBIAS;

	wcd->wcd9378 = wcd9378;
	wcd9378->sdw_priv[AIF1_CAP] = wcd;
	wcd9378->txdev = dev;
	wcd9378->tx_sdw_dev = wcd->sdev;
	wcd9378->regmap = wcd->regmap;

	wcd9378->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(wcd9378->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(wcd9378->reset_gpio),
				     "failed to get reset gpio\n");

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(wcd9378_supplies),
					     wcd9378_supplies);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to get and enable supplies\n");

	ret = wcd_dt_parse_micbias_info(&wcd9378->common);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get micbias\n");

	wcd9378->rxnode = of_parse_phandle(dev->of_node, "qcom,rx-device", 0);
	if (!wcd9378->rxnode)
		return dev_err_probe(dev, -ENODEV,
				     "Couldn't parse phandle to qcom,rx-device\n");

	component_match_add_release(dev, &match, component_release_of,
				    component_compare_of, wcd9378->rxnode);

	wcd9378_reset(wcd9378);

	/*
	 * wcd-common's component bind sets the RX device's runtime PM up;
	 * this device is the component master and never runs that callback,
	 * so do the same for it here.
	 */
	pm_runtime_set_autosuspend_delay(dev, 3000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_mark_last_busy(dev);
	ret = devm_pm_runtime_set_active_enabled(dev);
	if (ret)
		return ret;

	return component_master_add_with_match(dev, &wcd9378_comp_ops, match);
}

void wcd9378_tx_master_remove(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = wcd9378_dev_priv(dev);

	component_master_del(dev, &wcd9378_comp_ops);

	mutex_destroy(&wcd9378->micb_lock);
	mutex_destroy(&wcd9378->sys_usage_lock);
}
