// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>
#include "qdsp6/q6afe.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"
#include "../codecs/madera.h"

#define MI2S_BCLK_RATE		1536000
#define SLIM_MAX_TX_PORTS	16
#define SLIM_MAX_RX_PORTS	16
#define MADERA_MCLK2_RATE	32768
#define MADERA_SLIMCLK_RATE	1536000
#define MADERA_SLIMCLK_GEAR	6
#define MADERA_SYSCLK_RATE	98304000

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	struct snd_soc_component *madera;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
};

/*
 * The codec's FLL runs from the 32 kHz clock on MCLK2, and from the SLIMbus
 * clock while the DSP's SLIMbus port of one of the codec's links is powered.
 */
static int sm8250_madera_mclk_event(struct snd_soc_dapm_widget *w,
				    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_card *card = snd_soc_dapm_to_card(w->dapm);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		return snd_soc_component_set_pll(data->madera,
						 MADERA_FLL1_REFCLK,
						 MADERA_FLL_SRC_SLIMCLK,
						 MADERA_SLIMCLK_RATE,
						 MADERA_SYSCLK_RATE);
	case SND_SOC_DAPM_POST_PMD:
		return snd_soc_component_set_pll(data->madera,
						 MADERA_FLL1_REFCLK,
						 MADERA_FLL_SRC_MCLK2,
						 MADERA_MCLK2_RATE,
						 MADERA_SYSCLK_RATE);
	default:
		return 0;
	}
}

static const struct snd_soc_dapm_widget sm8250_madera_widgets[] = {
	SND_SOC_DAPM_SUPPLY("CS47L35 MCLK", SND_SOC_NOPM, 0, 0,
			    sm8250_madera_mclk_event,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
};

/* The SLIMbus channels of the CS47L35's two SLIMbus DAIs */
static const unsigned int sm8250_madera_slim1_rx[] = { 144, 145 };
static const unsigned int sm8250_madera_slim1_tx[] = { 128, 129, 130, 131 };
static const unsigned int sm8250_madera_slim2_rx[] = { 146, 147 };
static const unsigned int sm8250_madera_slim2_tx[] = { 132, 133 };

static int sm8250_madera_set_channel_map(struct snd_soc_dai *codec_dai)
{
	if (!strcmp(codec_dai->name, "cs47l35-slim2"))
		return snd_soc_dai_set_channel_map(codec_dai,
					ARRAY_SIZE(sm8250_madera_slim2_tx),
					sm8250_madera_slim2_tx,
					ARRAY_SIZE(sm8250_madera_slim2_rx),
					sm8250_madera_slim2_rx);

	return snd_soc_dai_set_channel_map(codec_dai,
					   ARRAY_SIZE(sm8250_madera_slim1_tx),
					   sm8250_madera_slim1_tx,
					   ARRAY_SIZE(sm8250_madera_slim1_rx),
					   sm8250_madera_slim1_rx);
}

/*
 * The codec's FLL takes the SLIMbus clock as its reference while the DSP's
 * SLIMbus port of this link is powered.
 */
static int sm8250_madera_add_route(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(rtd->card);
	struct snd_soc_dapm_route route = { .source = "CS47L35 MCLK" };
	int id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	char sink[sizeof("SLIMBUS_0_RX")];

	if (id < SLIMBUS_0_RX || id > SLIMBUS_6_TX)
		return 0;

	id -= SLIMBUS_0_RX;
	snprintf(sink, sizeof(sink), "SLIMBUS_%d_%s", id / 2,
		 id % 2 ? "TX" : "RX");
	route.sink = sink;

	return snd_soc_dapm_add_routes(dapm, &route, 1);
}

static void sm8250_madera_stop_clocks(struct sm8250_snd_data *data)
{
	if (!data->madera)
		return;

	snd_soc_component_set_sysclk(data->madera, MADERA_CLK_SYSCLK_1,
				     MADERA_CLK_SRC_FLL1, 0, SND_SOC_CLOCK_IN);
	snd_soc_component_set_pll(data->madera, MADERA_FLL1_REFCLK,
				  MADERA_FLL_SRC_NONE, 0, 0);
	data->madera = NULL;
}

static int sm8250_madera_start_clocks(struct snd_soc_card *card,
				      struct snd_soc_component *component)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(card);
	int ret;

	ret = snd_soc_component_write(component, MADERA_SLIMBUS_FRAMER_REF_GEAR,
				      MADERA_SLIMCLK_GEAR);
	if (ret)
		return ret;

	ret = snd_soc_component_set_pll(component, MADERA_FLL1_REFCLK,
					MADERA_FLL_SRC_MCLK2,
					MADERA_MCLK2_RATE, MADERA_SYSCLK_RATE);
	if (ret)
		return ret;

	data->madera = component;

	ret = snd_soc_component_set_sysclk(component, MADERA_CLK_SYSCLK_1,
					   MADERA_CLK_SRC_FLL1,
					   MADERA_SYSCLK_RATE, SND_SOC_CLOCK_IN);
	if (!ret)
		ret = snd_soc_dapm_new_controls(dapm, sm8250_madera_widgets,
						ARRAY_SIZE(sm8250_madera_widgets));
	if (ret)
		sm8250_madera_stop_clocks(data);

	return ret;
}

static struct snd_soc_dai *sm8250_madera_dai(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *codec_dai;
	int i;

	for_each_rtd_codec_dais(rtd, i, codec_dai)
		if (str_has_prefix(codec_dai->name, "cs47l35-slim"))
			return codec_dai;

	return NULL;
}

static int sm8250_madera_init(struct snd_soc_pcm_runtime *rtd,
			      struct snd_soc_dai *codec_dai)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	int ret;

	ret = sm8250_madera_set_channel_map(codec_dai);
	if (ret)
		return ret;

	/* Once for the codec, whichever of its links comes first */
	if (!data->madera) {
		ret = sm8250_madera_start_clocks(rtd->card,
						 codec_dai->component);
		if (ret)
			return ret;
	}

	ret = sm8250_madera_add_route(rtd);
	if (ret)
		sm8250_madera_stop_clocks(data);

	return ret;
}

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *madera_dai = sm8250_madera_dai(rtd);

	if (madera_dai)
		return sm8250_madera_init(rtd, madera_dai);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	case RX_CODEC_DMA_RX_0:
		/*
		 * The RX macro digital gain goes up to +40 dB. Userspace that
		 * maps full volume to the top of the range (PipeWire, PulseAudio)
		 * would clip there, so stop the interpolator gains at 0 dB.
		 */
		snd_soc_limit_volume(rtd->card, "RX_RX0 Digital Volume", 84);
		snd_soc_limit_volume(rtd->card, "RX_RX1 Digital Volume", 84);
		snd_soc_limit_volume(rtd->card, "RX_RX2 Digital Volume", 84);
		fallthrough;
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (sm8250_madera_dai(rtd))
		sm8250_madera_stop_clocks(data);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case QUINARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_QUI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SENARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEN_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_TX_3:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_CAPTURE);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	u32 rx_ch[SLIM_MAX_RX_PORTS], tx_ch[SLIM_MAX_TX_PORTS];
	u32 rx_ch_cnt = 0, tx_ch_cnt = 0;
	struct snd_soc_dai *codec_dai;
	bool mapped = false;
	int ret, i;

	if (cpu_dai->id < SLIMBUS_0_RX || cpu_dai->id > SLIMBUS_6_TX)
		return 0;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		ret = snd_soc_dai_get_channel_map(codec_dai, &tx_ch_cnt, tx_ch,
						  &rx_ch_cnt, rx_ch);
		if (ret == -ENOTSUPP)
			continue;
		if (ret)
			return ret;

		/* The AFE port takes one map */
		if (mapped) {
			dev_err(rtd->dev,
				"More than one codec with a SLIMbus channel map\n");
			return -EINVAL;
		}
		mapped = true;

		/* The AFE port takes its channel count from the map */
		rx_ch_cnt = min(rx_ch_cnt, params_channels(params));
		tx_ch_cnt = min(tx_ch_cnt, params_channels(params));

		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
							  rx_ch_cnt, rx_ch);
		else
			ret = snd_soc_dai_set_channel_map(cpu_dai, tx_ch_cnt,
							  tx_ch, 0, NULL);
		if (ret && ret != -ENOTSUPP)
			return ret;
	}

	return 0;
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.hw_params = sm8250_snd_hw_params,
	.shutdown = qcom_snd_sdw_shutdown,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc_obj(dev, *card);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = of_device_get_match_data(dev);
	sm8250_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "motorola,dubai-sndcard", .data = "sm7325" },
	{ .compatible = "qcom,qrb2210-sndcard", .data = "qcm2290" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sdm660-sndcard", .data = "sdm660" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sm8350-sndcard", .data = "sm8350" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
