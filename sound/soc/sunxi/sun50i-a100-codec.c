// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Allwinner A100/A133 audio codec driver
 *
 * Copyright (C) 2026 Alexander Sverdlin <alexander.sverdlin@gmail.com>
 *
 * Based on the Allwinner BSP driver:
 * Copyright (C) 2020 - 2023 Allwinner Technology Co., Ltd.
 * Copyright (C) 2022 Dby <dby@allwinnertech.com>
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>

#include <sound/dmaengine_pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define SUN50I_A100_CODEC_DAC_DPC		0x000
#define SUN50I_A100_CODEC_DAC_DPC_EN_DA			31

#define SUN50I_A100_CODEC_DAC_VOL_CTRL		0x004
#define SUN50I_A100_CODEC_DAC_VOL_CTRL_SEL		BIT(16)
#define SUN50I_A100_CODEC_DAC_VOL_CTRL_L		8
#define SUN50I_A100_CODEC_DAC_VOL_CTRL_R		0

#define SUN50I_A100_CODEC_DAC_FIFOC		0x010
#define SUN50I_A100_CODEC_DAC_FIFOC_FS			GENMASK(31, 29)
#define SUN50I_A100_CODEC_DAC_FIFOC_FIFO_MODE		GENMASK(25, 24)
#define SUN50I_A100_CODEC_DAC_FIFOC_MONO_EN		BIT(6)
#define SUN50I_A100_CODEC_DAC_FIFOC_SAMPLE_BITS		BIT(5)
#define SUN50I_A100_CODEC_DAC_FIFOC_DRQ_EN		BIT(4)
#define SUN50I_A100_CODEC_DAC_FIFOC_FLUSH		BIT(0)

#define SUN50I_A100_CODEC_DAC_FIFOS		0x014
#define SUN50I_A100_CODEC_DAC_FIFOS_INT_MASK		GENMASK(3, 1)

#define SUN50I_A100_CODEC_DAC_TXDATA		0x020
#define SUN50I_A100_CODEC_DAC_CNT		0x024

#define SUN50I_A100_CODEC_ADC_FIFOC		0x030
#define SUN50I_A100_CODEC_ADC_FIFOC_FS			GENMASK(31, 29)
#define SUN50I_A100_CODEC_ADC_FIFOC_EN_AD		28
#define SUN50I_A100_CODEC_ADC_FIFOC_FDT			GENMASK(27, 26)
#define SUN50I_A100_CODEC_ADC_FIFOC_DFEN		BIT(25)
#define SUN50I_A100_CODEC_ADC_FIFOC_FIFO_MODE		BIT(24)
#define SUN50I_A100_CODEC_ADC_FIFOC_VOL_SEL		BIT(17)
#define SUN50I_A100_CODEC_ADC_FIFOC_SAMPLE_BITS		BIT(16)
#define SUN50I_A100_CODEC_ADC_FIFOC_ADCR_EN		BIT(13)
#define SUN50I_A100_CODEC_ADC_FIFOC_ADCL_EN		BIT(12)
#define SUN50I_A100_CODEC_ADC_FIFOC_DRQ_EN		BIT(3)
#define SUN50I_A100_CODEC_ADC_FIFOC_FLUSH		BIT(0)

#define SUN50I_A100_CODEC_ADC_VOL_CTRL		0x034
#define SUN50I_A100_CODEC_ADC_VOL_CTRL_L		8
#define SUN50I_A100_CODEC_ADC_VOL_CTRL_R		0

#define SUN50I_A100_CODEC_ADC_FIFOS		0x038
#define SUN50I_A100_CODEC_ADC_FIFOS_INT_MASK		(BIT(3) | BIT(1))

#define SUN50I_A100_CODEC_ADC_RXDATA		0x040
#define SUN50I_A100_CODEC_ADC_CNT		0x044

#define SUN50I_A100_CODEC_DAC_DAP_CTL		0x0f0
#define SUN50I_A100_CODEC_ADC_DAP_CTL		0x0f8
#define SUN50I_A100_CODEC_DAP_CTL_EN			BIT(31)
#define SUN50I_A100_CODEC_DAP_CTL_HPF_EN		28

#define SUN50I_A100_CODEC_ADCL_REG		0x300
#define SUN50I_A100_CODEC_ADCR_REG		0x304
#define SUN50I_A100_CODEC_ADCX_REG_EN			31
#define SUN50I_A100_CODEC_ADCX_REG_PGA_GAIN		8

#define SUN50I_A100_CODEC_DAC_REG		0x310
#define SUN50I_A100_CODEC_DAC_REG_HP_GAIN		28
#define SUN50I_A100_CODEC_DAC_REG_DACL_EN		15
#define SUN50I_A100_CODEC_DAC_REG_DACR_EN		14
#define SUN50I_A100_CODEC_DAC_REG_LINEOUTL_EN		13
#define SUN50I_A100_CODEC_DAC_REG_LMUTE			12
#define SUN50I_A100_CODEC_DAC_REG_LINEOUTL_DIFF		6
#define SUN50I_A100_CODEC_DAC_REG_LINEOUT_VOL		0

#define SUN50I_A100_CODEC_MICBIAS_REG		0x318
#define SUN50I_A100_CODEC_MICBIAS_REG_HMICBIAS_EN	15
#define SUN50I_A100_CODEC_MICBIAS_REG_MMICBIAS_EN	7

#define SUN50I_A100_CODEC_HP_REG		0x324
#define SUN50I_A100_CODEC_HP_REG_HPPA_EN		15
#define SUN50I_A100_CODEC_HP_REG_HPPA_DEL		GENMASK(9, 8)
#define SUN50I_A100_CODEC_HP_REG_CP_CLKS		GENMASK(7, 6)
#define SUN50I_A100_CODEC_HP_REG_HPCALIFIRST		BIT(3)

#define SUN50I_A100_CODEC_HMIC_STS		0x32c

#define SUN50I_A100_CODEC_DMA_MAX_BURST		8

struct sun50i_a100_codec {
	struct regmap *regmap;
	struct clk *clk_bus;
	struct clk *clk_dac;
	struct clk *clk_adc;
	struct reset_control *rst;
	struct regulator *avcc;
	struct snd_dmaengine_dai_dma_data playback_dma_data;
	struct snd_dmaengine_dai_dma_data capture_dma_data;
	/* Module clock rate per stream direction, 0 when not configured */
	unsigned long clk_rate[2];
	bool lineout_differential;
};

static int sun50i_a100_codec_get_hw_rate(unsigned int rate)
{
	switch (rate) {
	case 48000:
	case 44100:
		return 0;
	case 32000:
		return 1;
	case 24000:
	case 22050:
		return 2;
	case 16000:
		return 3;
	case 12000:
	case 11025:
		return 4;
	case 8000:
		return 5;
	case 192000:
		return 6;
	case 96000:
		return 7;
	default:
		return -EINVAL;
	}
}

static unsigned long sun50i_a100_codec_clk_rate(unsigned int rate)
{
	/* 44.1 kHz family rates are not multiples of 4 kHz */
	return rate % 4000 ? 22579200 : 24576000;
}

static int sun50i_a100_codec_hw_params_playback(struct sun50i_a100_codec *codec,
						struct snd_pcm_hw_params *params,
						unsigned int hw_rate)
{
	u32 val = FIELD_PREP(SUN50I_A100_CODEC_DAC_FIFOC_FS, hw_rate);

	if (params_channels(params) == 1)
		val |= SUN50I_A100_CODEC_DAC_FIFOC_MONO_EN;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		/* Take the sample from TXDATA[15:0] */
		val |= FIELD_PREP(SUN50I_A100_CODEC_DAC_FIFOC_FIFO_MODE, 3);
		codec->playback_dma_data.addr_width = DMA_SLAVE_BUSWIDTH_2_BYTES;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		val |= SUN50I_A100_CODEC_DAC_FIFOC_SAMPLE_BITS;
		codec->playback_dma_data.addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(codec->regmap, SUN50I_A100_CODEC_DAC_FIFOC,
				  SUN50I_A100_CODEC_DAC_FIFOC_FS |
				  SUN50I_A100_CODEC_DAC_FIFOC_FIFO_MODE |
				  SUN50I_A100_CODEC_DAC_FIFOC_MONO_EN |
				  SUN50I_A100_CODEC_DAC_FIFOC_SAMPLE_BITS, val);
}

static int sun50i_a100_codec_hw_params_capture(struct sun50i_a100_codec *codec,
					       struct snd_pcm_hw_params *params,
					       unsigned int hw_rate)
{
	u32 val = FIELD_PREP(SUN50I_A100_CODEC_ADC_FIFOC_FS, hw_rate) |
		  SUN50I_A100_CODEC_ADC_FIFOC_ADCL_EN;

	if (params_channels(params) == 2)
		val |= SUN50I_A100_CODEC_ADC_FIFOC_ADCR_EN;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		/* Put the sign-extended sample into RXDATA[15:0] */
		val |= SUN50I_A100_CODEC_ADC_FIFOC_FIFO_MODE;
		codec->capture_dma_data.addr_width = DMA_SLAVE_BUSWIDTH_2_BYTES;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		val |= SUN50I_A100_CODEC_ADC_FIFOC_SAMPLE_BITS;
		codec->capture_dma_data.addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(codec->regmap, SUN50I_A100_CODEC_ADC_FIFOC,
				  SUN50I_A100_CODEC_ADC_FIFOC_FS |
				  SUN50I_A100_CODEC_ADC_FIFOC_FIFO_MODE |
				  SUN50I_A100_CODEC_ADC_FIFOC_SAMPLE_BITS |
				  SUN50I_A100_CODEC_ADC_FIFOC_ADCR_EN |
				  SUN50I_A100_CODEC_ADC_FIFOC_ADCL_EN, val);
}

static int sun50i_a100_codec_hw_params(struct snd_pcm_substream *substream,
				       struct snd_pcm_hw_params *params,
				       struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);
	int stream = substream->stream;
	unsigned int rate = params_rate(params);
	unsigned long clk_rate, other_rate;
	int hw_rate, ret;

	hw_rate = sun50i_a100_codec_get_hw_rate(rate);
	if (hw_rate < 0)
		return hw_rate;

	clk_rate = sun50i_a100_codec_clk_rate(rate);
	other_rate = READ_ONCE(codec->clk_rate[!stream]);
	if (other_rate && other_rate != clk_rate)
		return -EBUSY;

	if (stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = clk_set_rate(codec->clk_dac, clk_rate);
		if (ret)
			return ret;

		ret = sun50i_a100_codec_hw_params_playback(codec, params, hw_rate);
	} else {
		ret = clk_set_rate(codec->clk_adc, clk_rate);
		if (ret)
			return ret;

		ret = sun50i_a100_codec_hw_params_capture(codec, params, hw_rate);
	}
	if (ret)
		return ret;

	WRITE_ONCE(codec->clk_rate[stream], clk_rate);

	return 0;
}

static int sun50i_a100_codec_hw_free(struct snd_pcm_substream *substream,
				     struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);

	WRITE_ONCE(codec->clk_rate[substream->stream], 0);

	return 0;
}

static const unsigned int sun50i_a100_codec_rates_48k[] = {
	8000, 12000, 16000, 24000, 32000, 48000, 96000, 192000,
};

static const unsigned int sun50i_a100_codec_rates_44k1[] = {
	11025, 22050, 44100,
};

/* DAC and ADC module clocks share the audio PLL, keep both on one rate family */
static int sun50i_a100_codec_rate_rule(struct snd_pcm_hw_params *params,
				       struct snd_pcm_hw_rule *rule)
{
	unsigned long other_rate = READ_ONCE(*(unsigned long *)rule->private);
	struct snd_interval *rate = hw_param_interval(params,
						      SNDRV_PCM_HW_PARAM_RATE);

	if (!other_rate)
		return 0;

	if (other_rate == sun50i_a100_codec_clk_rate(48000))
		return snd_interval_list(rate, ARRAY_SIZE(sun50i_a100_codec_rates_48k),
					 sun50i_a100_codec_rates_48k, 0);

	return snd_interval_list(rate, ARRAY_SIZE(sun50i_a100_codec_rates_44k1),
				 sun50i_a100_codec_rates_44k1, 0);
}

static int sun50i_a100_codec_startup(struct snd_pcm_substream *substream,
				     struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);
	int stream = substream->stream;
	int ret;

	ret = snd_pcm_hw_rule_add(substream->runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
				  sun50i_a100_codec_rate_rule,
				  &codec->clk_rate[!stream],
				  SNDRV_PCM_HW_PARAM_RATE, -1);
	if (ret)
		return ret;

	if (stream == SNDRV_PCM_STREAM_PLAYBACK)
		return clk_prepare_enable(codec->clk_dac);

	return clk_prepare_enable(codec->clk_adc);
}

static void sun50i_a100_codec_shutdown(struct snd_pcm_substream *substream,
				       struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		clk_disable_unprepare(codec->clk_dac);
	else
		clk_disable_unprepare(codec->clk_adc);
}

static int sun50i_a100_codec_prepare(struct snd_pcm_substream *substream,
				     struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);
	struct regmap *regmap = codec->regmap;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		regmap_set_bits(regmap, SUN50I_A100_CODEC_DAC_FIFOC,
				SUN50I_A100_CODEC_DAC_FIFOC_FLUSH);
		/* FLUSH self-clears, drop it from the cache so it is not written again */
		regmap_clear_bits(regmap, SUN50I_A100_CODEC_DAC_FIFOC,
				  SUN50I_A100_CODEC_DAC_FIFOC_FLUSH);
		regmap_write(regmap, SUN50I_A100_CODEC_DAC_FIFOS,
			     SUN50I_A100_CODEC_DAC_FIFOS_INT_MASK);
		regmap_write(regmap, SUN50I_A100_CODEC_DAC_CNT, 0);
	} else {
		regmap_set_bits(regmap, SUN50I_A100_CODEC_ADC_FIFOC,
				SUN50I_A100_CODEC_ADC_FIFOC_FLUSH);
		regmap_clear_bits(regmap, SUN50I_A100_CODEC_ADC_FIFOC,
				  SUN50I_A100_CODEC_ADC_FIFOC_FLUSH);
		regmap_write(regmap, SUN50I_A100_CODEC_ADC_FIFOS,
			     SUN50I_A100_CODEC_ADC_FIFOS_INT_MASK);
		regmap_write(regmap, SUN50I_A100_CODEC_ADC_CNT, 0);
	}

	return 0;
}

static int sun50i_a100_codec_trigger(struct snd_pcm_substream *substream,
				     int cmd, struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);
	unsigned int reg, drq;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		reg = SUN50I_A100_CODEC_DAC_FIFOC;
		drq = SUN50I_A100_CODEC_DAC_FIFOC_DRQ_EN;
	} else {
		reg = SUN50I_A100_CODEC_ADC_FIFOC;
		drq = SUN50I_A100_CODEC_ADC_FIFOC_DRQ_EN;
	}

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		return regmap_set_bits(codec->regmap, reg, drq);
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		return regmap_clear_bits(codec->regmap, reg, drq);
	default:
		return -EINVAL;
	}
}

static int sun50i_a100_codec_dai_probe(struct snd_soc_dai *dai)
{
	struct sun50i_a100_codec *codec = snd_soc_dai_get_drvdata(dai);

	snd_soc_dai_init_dma_data(dai, &codec->playback_dma_data,
				  &codec->capture_dma_data);

	return 0;
}

static const struct snd_soc_dai_ops sun50i_a100_codec_fifo_dai_ops = {
	.probe		= sun50i_a100_codec_dai_probe,
	.startup	= sun50i_a100_codec_startup,
	.shutdown	= sun50i_a100_codec_shutdown,
	.hw_params	= sun50i_a100_codec_hw_params,
	.hw_free	= sun50i_a100_codec_hw_free,
	.prepare	= sun50i_a100_codec_prepare,
	.trigger	= sun50i_a100_codec_trigger,
};

#define SUN50I_A100_CODEC_PLAYBACK_RATES	(SNDRV_PCM_RATE_8000_48000 | \
						 SNDRV_PCM_RATE_12000 | \
						 SNDRV_PCM_RATE_24000 | \
						 SNDRV_PCM_RATE_96000 | \
						 SNDRV_PCM_RATE_192000)

#define SUN50I_A100_CODEC_CAPTURE_RATES		(SNDRV_PCM_RATE_8000_48000 | \
						 SNDRV_PCM_RATE_12000 | \
						 SNDRV_PCM_RATE_24000)

#define SUN50I_A100_CODEC_FORMATS		(SNDRV_PCM_FMTBIT_S16_LE | \
						 SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver sun50i_a100_codec_dais[] = {
	{
		.name	= "sun50i-a100-codec-fifo",
		.ops	= &sun50i_a100_codec_fifo_dai_ops,
		.playback = {
			.stream_name	= "FIFO Playback",
			.channels_min	= 1,
			.channels_max	= 2,
			.rates		= SUN50I_A100_CODEC_PLAYBACK_RATES,
			.formats	= SUN50I_A100_CODEC_FORMATS,
		},
		.capture = {
			.stream_name	= "FIFO Capture",
			.channels_min	= 1,
			.channels_max	= 2,
			.rates		= SUN50I_A100_CODEC_CAPTURE_RATES,
			.formats	= SUN50I_A100_CODEC_FORMATS,
		},
	},
	{
		.name	= "sun50i-a100-codec",
		.playback = {
			.stream_name	= "Codec Playback",
			.channels_min	= 1,
			.channels_max	= 2,
			.rates		= SUN50I_A100_CODEC_PLAYBACK_RATES,
			.formats	= SUN50I_A100_CODEC_FORMATS,
		},
		.capture = {
			.stream_name	= "Codec Capture",
			.channels_min	= 1,
			.channels_max	= 2,
			.rates		= SUN50I_A100_CODEC_CAPTURE_RATES,
			.formats	= SUN50I_A100_CODEC_FORMATS,
		},
	},
};

static const DECLARE_TLV_DB_SCALE(sun50i_a100_codec_vol_scale, -12000, 75, 1);
static const DECLARE_TLV_DB_SCALE(sun50i_a100_codec_hp_vol_scale, -4200, 600, 0);

static const DECLARE_TLV_DB_RANGE(sun50i_a100_codec_lineout_vol_scale,
	0, 1, TLV_DB_SCALE_ITEM(TLV_DB_GAIN_MUTE, 0, 1),
	2, 31, TLV_DB_SCALE_ITEM(-4350, 150, 0),
);

static const DECLARE_TLV_DB_RANGE(sun50i_a100_codec_mic_gain_scale,
	0, 0, TLV_DB_SCALE_ITEM(0, 0, 0),
	1, 3, TLV_DB_SCALE_ITEM(600, 0, 0),
	4, 31, TLV_DB_SCALE_ITEM(900, 100, 0),
);

static const struct snd_kcontrol_new sun50i_a100_codec_controls[] = {
	/* Limit to 0xa0 (0 dB), digital gain above it only clips */
	SOC_DOUBLE_TLV("DAC Playback Volume", SUN50I_A100_CODEC_DAC_VOL_CTRL,
		       SUN50I_A100_CODEC_DAC_VOL_CTRL_L,
		       SUN50I_A100_CODEC_DAC_VOL_CTRL_R, 0xa0, 0,
		       sun50i_a100_codec_vol_scale),
	SOC_DOUBLE_TLV("ADC Capture Volume", SUN50I_A100_CODEC_ADC_VOL_CTRL,
		       SUN50I_A100_CODEC_ADC_VOL_CTRL_L,
		       SUN50I_A100_CODEC_ADC_VOL_CTRL_R, 0xff, 0,
		       sun50i_a100_codec_vol_scale),
	SOC_SINGLE_TLV("Headphone Playback Volume", SUN50I_A100_CODEC_DAC_REG,
		       SUN50I_A100_CODEC_DAC_REG_HP_GAIN, 0x7, 1,
		       sun50i_a100_codec_hp_vol_scale),
	SOC_SINGLE_TLV("Line Out Playback Volume", SUN50I_A100_CODEC_DAC_REG,
		       SUN50I_A100_CODEC_DAC_REG_LINEOUT_VOL, 0x1f, 0,
		       sun50i_a100_codec_lineout_vol_scale),
	SOC_SINGLE("Line Out Playback Switch", SUN50I_A100_CODEC_DAC_REG,
		   SUN50I_A100_CODEC_DAC_REG_LMUTE, 1, 0),
	SOC_SINGLE("DAC High Pass Filter Playback Switch", SUN50I_A100_CODEC_DAC_DAP_CTL,
		   SUN50I_A100_CODEC_DAP_CTL_HPF_EN, 1, 0),
	SOC_SINGLE("ADC High Pass Filter Capture Switch", SUN50I_A100_CODEC_ADC_DAP_CTL,
		   SUN50I_A100_CODEC_DAP_CTL_HPF_EN, 1, 0),
	SOC_SINGLE_TLV("Mic1 Boost Capture Volume", SUN50I_A100_CODEC_ADCL_REG,
		       SUN50I_A100_CODEC_ADCX_REG_PGA_GAIN, 0x1f, 0,
		       sun50i_a100_codec_mic_gain_scale),
	SOC_SINGLE_TLV("Mic2 Boost Capture Volume", SUN50I_A100_CODEC_ADCR_REG,
		       SUN50I_A100_CODEC_ADCX_REG_PGA_GAIN, 0x1f, 0,
		       sun50i_a100_codec_mic_gain_scale),
};

static int sun50i_a100_codec_dac_event(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol, int event)
{
	/* Let the digital part settle before the analog DACs are enabled */
	fsleep(10 * USEC_PER_MSEC);

	return 0;
}

static const struct snd_soc_dapm_widget sun50i_a100_codec_widgets[] = {
	SND_SOC_DAPM_REGULATOR_SUPPLY("cpvin", 0, 0),

	/* Playback */
	SND_SOC_DAPM_SUPPLY("DAC Enable", SUN50I_A100_CODEC_DAC_DPC,
			    SUN50I_A100_CODEC_DAC_DPC_EN_DA, 0,
			    sun50i_a100_codec_dac_event, SND_SOC_DAPM_POST_PMU),
	SND_SOC_DAPM_DAC("Left DAC", "Codec Playback", SUN50I_A100_CODEC_DAC_REG,
			 SUN50I_A100_CODEC_DAC_REG_DACL_EN, 0),
	SND_SOC_DAPM_DAC("Right DAC", "Codec Playback", SUN50I_A100_CODEC_DAC_REG,
			 SUN50I_A100_CODEC_DAC_REG_DACR_EN, 0),

	SND_SOC_DAPM_OUT_DRV("Headphone Amp", SUN50I_A100_CODEC_HP_REG,
			     SUN50I_A100_CODEC_HP_REG_HPPA_EN, 0, NULL, 0),
	SND_SOC_DAPM_OUTPUT("HPOUTL"),
	SND_SOC_DAPM_OUTPUT("HPOUTR"),

	SND_SOC_DAPM_OUT_DRV("Line Out Amp", SUN50I_A100_CODEC_DAC_REG,
			     SUN50I_A100_CODEC_DAC_REG_LINEOUTL_EN, 0, NULL, 0),
	SND_SOC_DAPM_OUTPUT("LINEOUT"),

	/* Capture */
	SND_SOC_DAPM_SUPPLY("MBIAS", SUN50I_A100_CODEC_MICBIAS_REG,
			    SUN50I_A100_CODEC_MICBIAS_REG_MMICBIAS_EN, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("HBIAS", SUN50I_A100_CODEC_MICBIAS_REG,
			    SUN50I_A100_CODEC_MICBIAS_REG_HMICBIAS_EN, 0, NULL, 0),
	SND_SOC_DAPM_INPUT("MIC1"),
	SND_SOC_DAPM_INPUT("MIC2"),

	SND_SOC_DAPM_SUPPLY("ADC Enable", SUN50I_A100_CODEC_ADC_FIFOC,
			    SUN50I_A100_CODEC_ADC_FIFOC_EN_AD, 0, NULL, 0),
	/* Each enable bit also powers the corresponding microphone amplifier */
	SND_SOC_DAPM_ADC("Left ADC", "Codec Capture", SUN50I_A100_CODEC_ADCL_REG,
			 SUN50I_A100_CODEC_ADCX_REG_EN, 0),
	SND_SOC_DAPM_ADC("Right ADC", "Codec Capture", SUN50I_A100_CODEC_ADCR_REG,
			 SUN50I_A100_CODEC_ADCX_REG_EN, 0),
};

static const struct snd_soc_dapm_route sun50i_a100_codec_routes[] = {
	{ "Left DAC", NULL, "DAC Enable" },
	{ "Right DAC", NULL, "DAC Enable" },

	{ "Headphone Amp", NULL, "Left DAC" },
	{ "Headphone Amp", NULL, "Right DAC" },
	{ "Headphone Amp", NULL, "cpvin" },
	{ "HPOUTL", NULL, "Headphone Amp" },
	{ "HPOUTR", NULL, "Headphone Amp" },

	{ "Line Out Amp", NULL, "Left DAC" },
	{ "LINEOUT", NULL, "Line Out Amp" },

	{ "Left ADC", NULL, "ADC Enable" },
	{ "Right ADC", NULL, "ADC Enable" },
	{ "Left ADC", NULL, "MIC1" },
	{ "Right ADC", NULL, "MIC2" },
};

static const struct snd_soc_component_driver sun50i_a100_codec_component = {
	.name			= "sun50i-a100-codec",
	.controls		= sun50i_a100_codec_controls,
	.num_controls		= ARRAY_SIZE(sun50i_a100_codec_controls),
	.dapm_widgets		= sun50i_a100_codec_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(sun50i_a100_codec_widgets),
	.dapm_routes		= sun50i_a100_codec_routes,
	.num_dapm_routes	= ARRAY_SIZE(sun50i_a100_codec_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static bool sun50i_a100_codec_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case SUN50I_A100_CODEC_DAC_FIFOS:
	case SUN50I_A100_CODEC_DAC_TXDATA:
	case SUN50I_A100_CODEC_DAC_CNT:
	case SUN50I_A100_CODEC_ADC_FIFOS:
	case SUN50I_A100_CODEC_ADC_RXDATA:
	case SUN50I_A100_CODEC_ADC_CNT:
	case SUN50I_A100_CODEC_HMIC_STS:
		return true;
	default:
		return false;
	}
}

static const struct reg_default sun50i_a100_codec_reg_defaults[] = {
	{ SUN50I_A100_CODEC_DAC_DPC,		0x00000000 },
	{ SUN50I_A100_CODEC_DAC_VOL_CTRL,	0x0000a0a0 },
	{ SUN50I_A100_CODEC_DAC_FIFOC,		0x00004000 },
	{ SUN50I_A100_CODEC_ADC_FIFOC,		0x00000400 },
	{ SUN50I_A100_CODEC_ADC_VOL_CTRL,	0x0000a0a0 },
	{ SUN50I_A100_CODEC_DAC_DAP_CTL,	0x00000000 },
	{ SUN50I_A100_CODEC_ADC_DAP_CTL,	0x00000000 },
	{ SUN50I_A100_CODEC_ADCL_REG,		0x000c0055 },
	{ SUN50I_A100_CODEC_ADCR_REG,		0x000c0055 },
	{ SUN50I_A100_CODEC_DAC_REG,		0x00150000 },
	{ SUN50I_A100_CODEC_MICBIAS_REG,	0x40003030 },
	{ SUN50I_A100_CODEC_HP_REG,		0x80800c44 },
};

static const struct regmap_config sun50i_a100_codec_regmap_config = {
	.reg_bits		= 32,
	.reg_stride		= 4,
	.val_bits		= 32,
	.max_register		= SUN50I_A100_CODEC_HMIC_STS,
	.volatile_reg		= sun50i_a100_codec_volatile_reg,
	.reg_defaults		= sun50i_a100_codec_reg_defaults,
	.num_reg_defaults	= ARRAY_SIZE(sun50i_a100_codec_reg_defaults),
	.cache_type		= REGCACHE_MAPLE,
};

static void sun50i_a100_codec_init(struct sun50i_a100_codec *codec)
{
	struct regmap *regmap = codec->regmap;

	regmap_assign_bits(regmap, SUN50I_A100_CODEC_DAC_REG,
			   BIT(SUN50I_A100_CODEC_DAC_REG_LINEOUTL_DIFF),
			   codec->lineout_differential);

	/* Use the per-channel volume registers */
	regmap_set_bits(regmap, SUN50I_A100_CODEC_DAC_VOL_CTRL,
			SUN50I_A100_CODEC_DAC_VOL_CTRL_SEL);
	regmap_set_bits(regmap, SUN50I_A100_CODEC_ADC_FIFOC,
			SUN50I_A100_CODEC_ADC_FIFOC_VOL_SEL);

	/* The DAP passes audio through unless one of its filters is enabled */
	regmap_set_bits(regmap, SUN50I_A100_CODEC_DAC_DAP_CTL,
			SUN50I_A100_CODEC_DAP_CTL_EN);
	regmap_set_bits(regmap, SUN50I_A100_CODEC_ADC_DAP_CTL,
			SUN50I_A100_CODEC_DAP_CTL_EN);

	/* Hold off ADC FIFO writes for 20 ms after enabling the ADC to avoid pops */
	regmap_update_bits(regmap, SUN50I_A100_CODEC_ADC_FIFOC,
			   SUN50I_A100_CODEC_ADC_FIFOC_FDT |
			   SUN50I_A100_CODEC_ADC_FIFOC_DFEN,
			   FIELD_PREP(SUN50I_A100_CODEC_ADC_FIFOC_FDT, 2) |
			   SUN50I_A100_CODEC_ADC_FIFOC_DFEN);

	/* Headphone amplifier pop reduction and charge pump clock from the BSP */
	regmap_update_bits(regmap, SUN50I_A100_CODEC_HP_REG,
			   SUN50I_A100_CODEC_HP_REG_HPPA_DEL |
			   SUN50I_A100_CODEC_HP_REG_CP_CLKS |
			   SUN50I_A100_CODEC_HP_REG_HPCALIFIRST,
			   FIELD_PREP(SUN50I_A100_CODEC_HP_REG_HPPA_DEL, 3) |
			   FIELD_PREP(SUN50I_A100_CODEC_HP_REG_CP_CLKS, 2) |
			   SUN50I_A100_CODEC_HP_REG_HPCALIFIRST);
}

static int sun50i_a100_codec_runtime_suspend(struct device *dev)
{
	struct sun50i_a100_codec *codec = dev_get_drvdata(dev);

	regcache_cache_only(codec->regmap, true);
	reset_control_assert(codec->rst);
	clk_disable_unprepare(codec->clk_bus);
	regulator_disable(codec->avcc);

	return 0;
}

static int sun50i_a100_codec_runtime_resume(struct device *dev)
{
	struct sun50i_a100_codec *codec = dev_get_drvdata(dev);
	int ret;

	ret = regulator_enable(codec->avcc);
	if (ret)
		return ret;

	ret = clk_prepare_enable(codec->clk_bus);
	if (ret)
		goto err_disable_avcc;

	ret = reset_control_deassert(codec->rst);
	if (ret)
		goto err_disable_clk;

	regcache_cache_only(codec->regmap, false);
	regcache_mark_dirty(codec->regmap);
	ret = regcache_sync(codec->regmap);
	if (ret)
		goto err_assert_reset;

	return 0;

err_assert_reset:
	regcache_cache_only(codec->regmap, true);
	reset_control_assert(codec->rst);
err_disable_clk:
	clk_disable_unprepare(codec->clk_bus);
err_disable_avcc:
	regulator_disable(codec->avcc);

	return ret;
}

static void sun50i_a100_codec_pm_disable(void *data)
{
	struct device *dev = data;

	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		sun50i_a100_codec_runtime_suspend(dev);
}

static int sun50i_a100_codec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun50i_a100_codec *codec;
	struct resource *res;
	void __iomem *base;
	int ret;

	codec = devm_kzalloc_obj(dev, *codec);
	if (!codec)
		return -ENOMEM;

	platform_set_drvdata(pdev, codec);

	codec->lineout_differential =
		device_property_read_bool(dev, "allwinner,lineout-differential");

	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	codec->regmap = devm_regmap_init_mmio(dev, base,
					      &sun50i_a100_codec_regmap_config);
	if (IS_ERR(codec->regmap))
		return dev_err_probe(dev, PTR_ERR(codec->regmap),
				     "failed to create regmap\n");

	codec->clk_bus = devm_clk_get(dev, "bus");
	if (IS_ERR(codec->clk_bus))
		return dev_err_probe(dev, PTR_ERR(codec->clk_bus),
				     "failed to get bus clock\n");

	codec->clk_dac = devm_clk_get(dev, "dac");
	if (IS_ERR(codec->clk_dac))
		return dev_err_probe(dev, PTR_ERR(codec->clk_dac),
				     "failed to get DAC clock\n");

	codec->clk_adc = devm_clk_get(dev, "adc");
	if (IS_ERR(codec->clk_adc))
		return dev_err_probe(dev, PTR_ERR(codec->clk_adc),
				     "failed to get ADC clock\n");

	codec->rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(codec->rst))
		return dev_err_probe(dev, PTR_ERR(codec->rst),
				     "failed to get reset control\n");

	codec->avcc = devm_regulator_get(dev, "avcc");
	if (IS_ERR(codec->avcc))
		return dev_err_probe(dev, PTR_ERR(codec->avcc),
				     "failed to get avcc supply\n");

	/* The hardware is off until the first runtime resume syncs the cache */
	regcache_cache_only(codec->regmap, true);
	sun50i_a100_codec_init(codec);

	pm_runtime_enable(dev);
	if (!pm_runtime_enabled(dev)) {
		ret = sun50i_a100_codec_runtime_resume(dev);
		if (ret)
			return ret;
	}

	ret = devm_add_action_or_reset(dev, sun50i_a100_codec_pm_disable, dev);
	if (ret)
		return ret;

	codec->playback_dma_data.addr = res->start + SUN50I_A100_CODEC_DAC_TXDATA;
	codec->playback_dma_data.maxburst = SUN50I_A100_CODEC_DMA_MAX_BURST;
	codec->capture_dma_data.addr = res->start + SUN50I_A100_CODEC_ADC_RXDATA;
	codec->capture_dma_data.maxburst = SUN50I_A100_CODEC_DMA_MAX_BURST;

	ret = devm_snd_soc_register_component(dev, &sun50i_a100_codec_component,
					      sun50i_a100_codec_dais,
					      ARRAY_SIZE(sun50i_a100_codec_dais));
	if (ret)
		return dev_err_probe(dev, ret, "failed to register component\n");

	ret = devm_snd_dmaengine_pcm_register(dev, NULL, 0);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register PCM\n");

	return 0;
}

static const struct of_device_id sun50i_a100_codec_of_match[] = {
	{ .compatible = "allwinner,sun50i-a100-codec" },
	{ }
};
MODULE_DEVICE_TABLE(of, sun50i_a100_codec_of_match);

static DEFINE_RUNTIME_DEV_PM_OPS(sun50i_a100_codec_pm_ops,
				 sun50i_a100_codec_runtime_suspend,
				 sun50i_a100_codec_runtime_resume, NULL);

static struct platform_driver sun50i_a100_codec_driver = {
	.driver = {
		.name		= "sun50i-a100-codec",
		.of_match_table	= sun50i_a100_codec_of_match,
		.pm		= pm_ptr(&sun50i_a100_codec_pm_ops),
	},
	.probe = sun50i_a100_codec_probe,
};
module_platform_driver(sun50i_a100_codec_driver);

MODULE_DESCRIPTION("Allwinner A100 audio codec driver");
MODULE_AUTHOR("Alexander Sverdlin <alexander.sverdlin@gmail.com>");
MODULE_LICENSE("GPL");
