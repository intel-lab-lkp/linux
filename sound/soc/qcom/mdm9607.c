// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Linaro Limited
 */

#include <dt-bindings/sound/qcom,q6dsp-lpass-ports.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "common.h"
#include "qdsp6/q6afe.h"
#include "../codecs/nau8810.h"

/* Offsets in the "iomux" region */
#define LPAIF_SPKR_CTL			0x04
#define LPAIF_PRI_MODE_MUXSEL		0x08

#define SPKR_CTL_TLMM_SCLK_EN		BIT(2)
#define MODE_MUXSEL_PCM			BIT(0)

#define MDM9607_PCM_RATE		48000

struct mdm9607_data {
	struct snd_soc_card card;
	void __iomem *iomux;
	unsigned int bclk;
	unsigned int stream_count;
};

static unsigned int mdm9607_dai_tdm_num_slots(struct snd_soc_dai *cpu_dai,
					      int stream)
{
	return hweight32(snd_soc_dai_stream_tdm_mask_get(cpu_dai, stream));
}

static int mdm9607_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				      struct snd_pcm_hw_params *params)
{
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int num_channels;

	switch (cpu_dai->id) {
	case PRIMARY_PCM_RX:
		num_channels = mdm9607_dai_tdm_num_slots(cpu_dai, SNDRV_PCM_STREAM_PLAYBACK);
		break;
	case PRIMARY_PCM_TX:
		num_channels = mdm9607_dai_tdm_num_slots(cpu_dai, SNDRV_PCM_STREAM_CAPTURE);
		break;
	default:
		return -EINVAL;
	}

	rate->min = rate->max = MDM9607_PCM_RATE;
	channels->min = channels->max = num_channels;

	snd_mask_none(fmt);
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static int mdm9607_pcm_init(struct snd_soc_pcm_runtime *rtd)
{
	struct mdm9607_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct qcom_snd_tdm_slot_cfg cpu_cfg, codec_cfg;
	struct snd_soc_dai *codec_dai;
	unsigned int bclk;
	int i, ret;

	ret = qcom_snd_get_dai_tdm_slots(rtd, &cpu_cfg, &codec_cfg);
	if (ret)
		return ret;

	if (!cpu_cfg.slots)
		return -EINVAL;

	ret = qcom_snd_apply_dai_tdm_slots_cfg(rtd, &cpu_cfg, &codec_cfg);
	if (ret)
		return ret;

	bclk = MDM9607_PCM_RATE * cpu_cfg.slots * cpu_cfg.slot_width;
	if (!data->bclk) {
		data->bclk = bclk;
		/* Route the primary interface to PCM and the TLMM pins */
		writel(MODE_MUXSEL_PCM, data->iomux + LPAIF_PRI_MODE_MUXSEL);
		writel(SPKR_CTL_TLMM_SCLK_EN, data->iomux + LPAIF_SPKR_CTL);
	} else if (bclk != data->bclk) {
		return dev_err_probe(rtd->dev, -EINVAL, "Inconsistent PCM bit clock rates\n");
	}

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		if (!device_is_compatible(codec_dai->dev, "nuvoton,nau8810"))
			continue;

		/* NAU8810 requires an internal MCLK of 256 times the sample rate */
		ret = snd_soc_dai_set_sysclk(codec_dai, NAU8810_SCLK_MCLK,
					     256 * MDM9607_PCM_RATE, SND_SOC_CLOCK_IN);
		if (ret)
			return ret;
	}

	return 0;
}

static int mdm9607_pcm_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mdm9607_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	/* Playback and capture share the primary PCM bit clock */
	if (!data->stream_count) {
		ret = snd_soc_dai_set_sysclk(cpu_dai, Q6AFE_LPASS_CLK_ID_PRI_PCM_IBIT,
					     data->bclk, SND_SOC_CLOCK_OUT);
		if (ret)
			return ret;
	}

	data->stream_count++;

	return 0;
}

static void mdm9607_pcm_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mdm9607_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (!--data->stream_count)
		snd_soc_dai_set_sysclk(cpu_dai, Q6AFE_LPASS_CLK_ID_PRI_PCM_IBIT,
				       0, SND_SOC_CLOCK_OUT);
}

static const struct snd_soc_ops mdm9607_pcm_ops = {
	.startup = mdm9607_pcm_startup,
	.shutdown = mdm9607_pcm_shutdown,
};

static void mdm9607_setup_dai_link(struct snd_soc_dai_link *link)
{
	switch (link->id) {
	case PRIMARY_PCM_RX:
	case PRIMARY_PCM_TX:
		/* PCM controller provides the bit clock and frame sync */
		link->dai_fmt = SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_NB_NF |
				SND_SOC_DAIFMT_CBC_CFC;

		link->init = mdm9607_pcm_init;
		link->ops = &mdm9607_pcm_ops;
		link->be_hw_params_fixup = mdm9607_be_hw_params_fixup;
		break;
	}
}

static int mdm9607_snd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_soc_dai_link *link;
	struct mdm9607_data *data;
	struct snd_soc_card *card;
	int ret, i;

	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	card = &data->card;
	card->dev = dev;
	card->owner = THIS_MODULE;

	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	data->iomux = devm_platform_ioremap_resource_byname(pdev, "iomux");
	if (IS_ERR(data->iomux))
		return PTR_ERR(data->iomux);

	snd_soc_card_set_drvdata(card, data);

	for_each_card_prelinks(card, i, link)
		mdm9607_setup_dai_link(link);

	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id mdm9607_snd_device_id[] = {
	{ .compatible = "qcom,mdm9607-sndcard" },
	{}
};
MODULE_DEVICE_TABLE(of, mdm9607_snd_device_id);

static struct platform_driver mdm9607_snd_driver = {
	.driver = {
		.name = "qcom-mdm9607",
		.of_match_table = mdm9607_snd_device_id,
	},
	.probe = mdm9607_snd_probe,
};
module_platform_driver(mdm9607_snd_driver);

MODULE_AUTHOR("Stephan Gerhold <stephan.gerhold@linaro.org>");
MODULE_DESCRIPTION("Qualcomm MDM9607 ASoC machine driver");
MODULE_LICENSE("GPL");
