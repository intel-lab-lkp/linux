// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek ALSA SoC Audio DAI ETDM (enhanced TDM) control of MT6983,
 * an MT8192 compatible AFE.
 *
 * Based on the MediaTek MT6983 vendor driver.
 */

#include <linux/regmap.h>
#include <sound/pcm_params.h>

#include "mt8192-afe-clk.h"
#include "mt8192-afe-common.h"
#include "mt8192-interconnection.h"

enum {
	ETDM_CLK_SOURCE_H26M = 0,
	ETDM_CLK_SOURCE_APLL = 1,
};

enum {
	ETDM_RELATCH_SEL_H26M = 0,
	ETDM_RELATCH_SEL_APLL = 1,
};

enum {
	ETDM_FMT_I2S = 0,
	ETDM_FMT_LJ = 1,
	ETDM_FMT_RJ = 2,
	ETDM_FMT_EIAJ = 3,
	ETDM_FMT_DSP_A = 4,
	ETDM_FMT_DSP_B = 5,
};

enum {
	ETDM_WLEN_16_BIT = 0xf,
	ETDM_WLEN_32_BIT = 0x1f,
};

#define ETDM_SLAVE_SEL_ETDMIN0_MASTER	0
#define ETDM_SLAVE_SEL_ETDMIN1_MASTER	2

struct mtk_afe_etdm_priv {
	unsigned int rate;	/* read by the DAPM APLL routes, under the DAPM mutex */
	unsigned int fmt;	/* ETDM_FMT_* */
};

static unsigned int etdm_fs_timing(unsigned int rate)
{
	switch (rate) {
	case 8000: return 0;
	case 12000: return 1;
	case 16000: return 2;
	case 24000: return 3;
	case 32000: return 4;
	case 48000: return 5;
	case 96000: return 7;
	case 192000: return 9;
	case 384000: return 11;
	case 11025: return 16;
	case 22050: return 17;
	case 44100: return 18;
	case 88200: return 19;
	case 176400: return 20;
	case 352800: return 21;
	default: return 5;
	}
}

static unsigned int etdm_interconn_rate(unsigned int rate)
{
	switch (rate) {
	case 8000: return 0;
	case 11025: return 1;
	case 12000: return 2;
	case 16000: return 4;
	case 22050: return 5;
	case 24000: return 6;
	case 32000: return 8;
	case 44100: return 9;
	case 48000: return 10;
	case 88200: return 13;
	case 96000: return 14;
	case 176400: return 17;
	case 192000: return 18;
	case 352800: return 21;
	case 384000: return 22;
	default: return 10;
	}
}

static const struct snd_kcontrol_new mtk_etdm_out_ch1_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("DL1_CH1", AFE_CONN62, I_DL1_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL2_CH1", AFE_CONN62, I_DL2_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL12_CH1", AFE_CONN62, I_DL12_CH1, 1, 0),
};

static const struct snd_kcontrol_new mtk_etdm_out_ch2_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("DL1_CH2", AFE_CONN63, I_DL1_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL2_CH2", AFE_CONN63, I_DL2_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL12_CH2", AFE_CONN63, I_DL12_CH2, 1, 0),
};

static const struct snd_kcontrol_new mtk_etdm_out_ch3_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("DL1_CH1", AFE_CONN64, I_DL1_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL2_CH1", AFE_CONN64, I_DL2_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL12_CH1", AFE_CONN64, I_DL12_CH1, 1, 0),
};

static const struct snd_kcontrol_new mtk_etdm_out_ch4_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("DL1_CH2", AFE_CONN65, I_DL1_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL2_CH2", AFE_CONN65, I_DL2_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL12_CH2", AFE_CONN65, I_DL12_CH2, 1, 0),
};

static int mtk_afe_etdm_apll_connect(struct snd_soc_dapm_widget *source,
				     struct snd_soc_dapm_widget *sink)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(sink->dapm);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8192_afe_private *afe_priv = afe->platform_priv;
	struct mtk_afe_etdm_priv *etdm_priv =
		afe_priv->dai_priv[MT8192_DAI_ETDM_OUT];
	int cur_apll = mt8192_get_apll_by_name(afe, source->name);

	return mt8192_get_apll_by_rate(afe, etdm_priv->rate) == cur_apll;
}

static const struct snd_soc_dapm_widget mtk_dai_etdm_widgets[] = {
	SND_SOC_DAPM_MIXER("ETDM_OUT_CH1", SND_SOC_NOPM, 0, 0,
			   mtk_etdm_out_ch1_mix,
			   ARRAY_SIZE(mtk_etdm_out_ch1_mix)),
	SND_SOC_DAPM_MIXER("ETDM_OUT_CH2", SND_SOC_NOPM, 0, 0,
			   mtk_etdm_out_ch2_mix,
			   ARRAY_SIZE(mtk_etdm_out_ch2_mix)),
	SND_SOC_DAPM_MIXER("ETDM_OUT_CH3", SND_SOC_NOPM, 0, 0,
			   mtk_etdm_out_ch3_mix,
			   ARRAY_SIZE(mtk_etdm_out_ch3_mix)),
	SND_SOC_DAPM_MIXER("ETDM_OUT_CH4", SND_SOC_NOPM, 0, 0,
			   mtk_etdm_out_ch4_mix,
			   ARRAY_SIZE(mtk_etdm_out_ch4_mix)),
};

static const struct snd_soc_dapm_route mtk_dai_etdm_routes[] = {
	{"ETDM_OUT_CH1", "DL1_CH1", "DL1"},
	{"ETDM_OUT_CH2", "DL1_CH2", "DL1"},
	{"ETDM_OUT_CH3", "DL1_CH1", "DL1"},
	{"ETDM_OUT_CH4", "DL1_CH2", "DL1"},

	{"ETDM_OUT_CH1", "DL2_CH1", "DL2"},
	{"ETDM_OUT_CH2", "DL2_CH2", "DL2"},
	{"ETDM_OUT_CH3", "DL2_CH1", "DL2"},
	{"ETDM_OUT_CH4", "DL2_CH2", "DL2"},

	{"ETDM_OUT_CH1", "DL12_CH1", "DL12"},
	{"ETDM_OUT_CH2", "DL12_CH2", "DL12"},
	{"ETDM_OUT_CH3", "DL12_CH1", "DL12"},
	{"ETDM_OUT_CH4", "DL12_CH2", "DL12"},

	{"ETDM Playback", NULL, "ETDM_OUT_CH1"},
	{"ETDM Playback", NULL, "ETDM_OUT_CH2"},
	{"ETDM Playback", NULL, "ETDM_OUT_CH3"},
	{"ETDM Playback", NULL, "ETDM_OUT_CH4"},

	{"ETDM Playback", NULL, "aud_tdm_clk"},
	{"ETDM Playback", NULL, APLL1_W_NAME, mtk_afe_etdm_apll_connect},
	{"ETDM Playback", NULL, APLL2_W_NAME, mtk_afe_etdm_apll_connect},
};

static int mtk_dai_etdm_hw_params(struct snd_pcm_substream *substream,
				  struct snd_pcm_hw_params *params,
				  struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8192_afe_private *afe_priv = afe->platform_priv;
	struct mtk_afe_etdm_priv *etdm_priv = afe_priv->dai_priv[dai->id];
	struct snd_soc_dapm_context *dapm = snd_soc_component_to_dapm(dai->component);
	unsigned int rate = params_rate(params);
	unsigned int channels = params_channels(params);
	unsigned int width = params_physical_width(params);
	struct regmap *map = afe->regmap;

	/* The APLL routes are checked when the stream is powered up */
	snd_soc_dapm_mutex_lock(dapm);
	etdm_priv->rate = rate;
	snd_soc_dapm_mutex_unlock(dapm);

	regmap_update_bits(map, ETDM_OUT1_CON1, ETDM_INITIAL_COUNT_MASK_SFT,
			   0x5 << ETDM_INITIAL_COUNT_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON1, ETDM_INITIAL_POINT_MASK_SFT,
			   0x6 << ETDM_INITIAL_POINT_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON1, ETDM_LRCK_RESET_MASK_SFT,
			   0x1 << ETDM_LRCK_RESET_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON4, ETDM_OUT_FS_TIMING_SEL_MASK_SFT,
			   etdm_fs_timing(rate) << ETDM_OUT_FS_TIMING_SEL_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON4,
			   ETDM_OUT_CLOCK_SOURCE_SEL_MASK_SFT,
			   ETDM_CLK_SOURCE_APLL << ETDM_OUT_CLOCK_SOURCE_SEL_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON4,
			   ETDM_OUT_INTERCONN_EN_SEL_MASK_SFT,
			   etdm_interconn_rate(rate) << ETDM_OUT_INTERCONN_EN_SEL_SFT);

	regmap_update_bits(map, ETDM_OUT1_CON0, ETDM_FMT_MASK_SFT,
			   etdm_priv->fmt << ETDM_FMT_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON0, ETDM_CH_NUM_MASK_SFT,
			   (channels - 1) << ETDM_CH_NUM_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON0, ETDM_RELATCH_DOMAIN_MASK_SFT,
			   ETDM_RELATCH_SEL_APLL << ETDM_RELATCH_DOMAIN_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON0, ETDM_BIT_LENGTH_MASK_SFT,
			   (width - 1) << ETDM_BIT_LENGTH_SFT);
	regmap_update_bits(map, ETDM_OUT1_CON0, ETDM_WORD_LENGTH_MASK_SFT,
			   (width <= 16 ? ETDM_WLEN_16_BIT : ETDM_WLEN_32_BIT)
			   << ETDM_WORD_LENGTH_SFT);

	/* the outputs are the clock masters of the ETDM inputs */
	regmap_update_bits(map, ETDM_0_3_COWORK_CON0,
			   ETDM_OUT0_SLAVE_SEL_MASK_SFT,
			   ETDM_SLAVE_SEL_ETDMIN0_MASTER << ETDM_OUT0_SLAVE_SEL_SFT);
	regmap_update_bits(map, ETDM_0_3_COWORK_CON0,
			   ETDM_OUT1_SLAVE_SEL_MASK_SFT,
			   ETDM_SLAVE_SEL_ETDMIN1_MASTER << ETDM_OUT1_SLAVE_SEL_SFT);
	regmap_update_bits(map, ETDM_0_3_COWORK_CON1,
			   ETDM_OUT0_INTERCONN_MUX_SEL_MASK_SFT,
			   0x1 << ETDM_OUT0_INTERCONN_MUX_SEL_SFT);

	return 0;
}

/* Enable the output once it is set up, like the memory interfaces */
static int mtk_dai_etdm_trigger(struct snd_pcm_substream *substream, int cmd,
				struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		return regmap_set_bits(afe->regmap, ETDM_OUT1_CON0, BIT(ETDM_OUT_EN_SFT));
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		return regmap_clear_bits(afe->regmap, ETDM_OUT1_CON0, BIT(ETDM_OUT_EN_SFT));
	default:
		return -EINVAL;
	}
}

static int mtk_dai_etdm_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8192_afe_private *afe_priv = afe->platform_priv;
	struct mtk_afe_etdm_priv *etdm_priv = afe_priv->dai_priv[dai->id];

	/* Only the clock provider mode, without inversion, is supported */
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BP_FP ||
	    (fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF)
		return -EINVAL;

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		etdm_priv->fmt = ETDM_FMT_I2S;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		etdm_priv->fmt = ETDM_FMT_LJ;
		break;
	case SND_SOC_DAIFMT_RIGHT_J:
		etdm_priv->fmt = ETDM_FMT_RJ;
		break;
	case SND_SOC_DAIFMT_DSP_A:
		etdm_priv->fmt = ETDM_FMT_DSP_A;
		break;
	case SND_SOC_DAIFMT_DSP_B:
		etdm_priv->fmt = ETDM_FMT_DSP_B;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct snd_soc_dai_ops mtk_dai_etdm_ops = {
	.hw_params = mtk_dai_etdm_hw_params,
	.trigger = mtk_dai_etdm_trigger,
	.set_fmt = mtk_dai_etdm_set_fmt,
};

/* No 64 kHz: the FS timing and interconnection tables have no entry for it */
#define MTK_ETDM_RATES (SNDRV_PCM_RATE_8000_48000 | \
			SNDRV_PCM_RATE_88200 | \
			SNDRV_PCM_RATE_96000 | \
			SNDRV_PCM_RATE_176400 | \
			SNDRV_PCM_RATE_192000)
#define MTK_ETDM_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | \
			  SNDRV_PCM_FMTBIT_S24_LE | \
			  SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver mtk_dai_etdm_driver[] = {
	{
		.name = "ETDMOUT",
		.id = MT8192_DAI_ETDM_OUT,
		.playback = {
			.stream_name = "ETDM Playback",
			.channels_min = 1,
			.channels_max = 4,
			.rates = MTK_ETDM_RATES,
			.formats = MTK_ETDM_FORMATS,
		},
		.ops = &mtk_dai_etdm_ops,
	},
};

int mt8192_dai_etdm_register(struct mtk_base_afe *afe)
{
	struct mt8192_afe_private *afe_priv = afe->platform_priv;
	struct mtk_afe_etdm_priv *etdm_priv;
	struct mtk_base_afe_dai *dai;

	dai = devm_kzalloc_obj(afe->dev, *dai);
	if (!dai)
		return -ENOMEM;

	etdm_priv = devm_kzalloc_obj(afe->dev, *etdm_priv);
	if (!etdm_priv)
		return -ENOMEM;
	/* DSP A until the machine driver sets a dai-format */
	etdm_priv->fmt = ETDM_FMT_DSP_A;
	afe_priv->dai_priv[MT8192_DAI_ETDM_OUT] = etdm_priv;

	list_add(&dai->list, &afe->sub_dais);

	dai->dai_drivers = mtk_dai_etdm_driver;
	dai->num_dai_drivers = ARRAY_SIZE(mtk_dai_etdm_driver);
	dai->dapm_widgets = mtk_dai_etdm_widgets;
	dai->num_dapm_widgets = ARRAY_SIZE(mtk_dai_etdm_widgets);
	dai->dapm_routes = mtk_dai_etdm_routes;
	dai->num_dapm_routes = ARRAY_SIZE(mtk_dai_etdm_routes);

	return 0;
}
