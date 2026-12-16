// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT6983 ALSA SoC machine driver for ETDM speaker amplifiers
 * and MTKAIF microphone capture.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "../common/mtk-soc-card.h"
#include "../common/mtk-soundcard-driver.h"

static int mt6983_etdm_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				       struct snd_pcm_hw_params *params)
{
	/* the amplifiers expect four 32 bit slots at 48 kHz */
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->max = 48000;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = 4;
	hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = 4;
	snd_mask_reset_range(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			     0, (__force unsigned int)SNDRV_PCM_FORMAT_LAST);
	params_set_format(params, SNDRV_PCM_FORMAT_S32_LE);

	return 0;
}

/*
 * The playback memory interfaces feed ETDM_OUT_BE without a sample rate
 * converter, so the front ends have to run at the 48 kHz of the back end.
 */
static int mt6983_playback_startup(struct snd_pcm_substream *substream)
{
	int ret;

	ret = snd_pcm_hw_constraint_single(substream->runtime, SNDRV_PCM_HW_PARAM_RATE, 48000);
	if (ret < 0)
		return ret;

	return 0;
}

static const struct snd_soc_ops mt6983_playback_ops = {
	.startup = mt6983_playback_startup,
};

static int mt6983_capture_startup(struct snd_pcm_substream *substream)
{
	int ret;

	ret = snd_pcm_hw_constraint_single(substream->runtime, SNDRV_PCM_HW_PARAM_RATE, 48000);
	if (ret < 0)
		return ret;

	ret = snd_pcm_hw_constraint_single(substream->runtime, SNDRV_PCM_HW_PARAM_CHANNELS, 1);
	if (ret < 0)
		return ret;

	/* the VUL12 buffer is in audio SRAM */
	ret = snd_pcm_hw_constraint_minmax(substream->runtime, SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
					   0, SZ_32K);
	if (ret < 0)
		return ret;

	return 0;
}

static const struct snd_soc_ops mt6983_capture_ops = {
	.startup = mt6983_capture_startup,
};

/* FE */
SND_SOC_DAILINK_DEFS(playback1,
		     DAILINK_COMP_ARRAY(COMP_CPU("DL1")),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(playback12,
		     DAILINK_COMP_ARRAY(COMP_CPU("DL12")),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(capture1,
		     DAILINK_COMP_ARRAY(COMP_CPU("UL1")),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_EMPTY()));

/* BE */
SND_SOC_DAILINK_DEFS(etdm_out,
		     DAILINK_COMP_ARRAY(COMP_CPU("ETDMOUT")),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(adda_in,
		     DAILINK_COMP_ARRAY(COMP_CPU("ADDA")),
		     DAILINK_COMP_ARRAY(COMP_DUMMY()),
		     DAILINK_COMP_ARRAY(COMP_EMPTY()));

enum {
	MT6983_PLAYBACK1,
	MT6983_PLAYBACK12,
	MT6983_ETDM_OUT,
	MT6983_CAPTURE1,
	MT6983_ADDA_IN,
};

static struct snd_soc_dai_link mt6983_dai_links[] = {
	[MT6983_PLAYBACK1] = {
		.name = "Playback_1",
		.stream_name = "Playback_1",
		.trigger = {SND_SOC_DPCM_TRIGGER_PRE,
			    SND_SOC_DPCM_TRIGGER_PRE},
		.dynamic = 1,
		.playback_only = 1,
		.ops = &mt6983_playback_ops,
		SND_SOC_DAILINK_REG(playback1),
	},
	[MT6983_PLAYBACK12] = {
		.name = "Playback_12",
		.stream_name = "Playback_12",
		.trigger = {SND_SOC_DPCM_TRIGGER_PRE,
			    SND_SOC_DPCM_TRIGGER_PRE},
		.dynamic = 1,
		.playback_only = 1,
		.ops = &mt6983_playback_ops,
		SND_SOC_DAILINK_REG(playback12),
	},
	[MT6983_ETDM_OUT] = {
		.name = "ETDM_OUT_BE",
		.no_pcm = 1,
		.playback_only = 1,
		/* default when the board only sets dai-format */
		.dai_fmt = SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_NB_NF |
			   SND_SOC_DAIFMT_CBC_CFC,
		.be_hw_params_fixup = mt6983_etdm_hw_params_fixup,
		SND_SOC_DAILINK_REG(etdm_out),
	},
	[MT6983_CAPTURE1] = {
		.name = "Capture_1",
		.stream_name = "Capture_1",
		.trigger = {SND_SOC_DPCM_TRIGGER_PRE, SND_SOC_DPCM_TRIGGER_PRE},
		.dynamic = 1,
		.capture_only = 1,
		.ops = &mt6983_capture_ops,
		SND_SOC_DAILINK_REG(capture1),
	},
	[MT6983_ADDA_IN] = {
		.name = "ADDA_IN_BE",
		.no_pcm = 1,
		.capture_only = 1,
		SND_SOC_DAILINK_REG(adda_in),
	},
};

static const struct snd_soc_dapm_widget mt6983_widgets[] = {
	SND_SOC_DAPM_SPK("Speakers", NULL),
	SND_SOC_DAPM_MIC("Internal Mic", NULL),
};

static const struct snd_kcontrol_new mt6983_controls[] = {
	SOC_DAPM_PIN_SWITCH("Speakers"),
	SOC_DAPM_PIN_SWITCH("Internal Mic"),
};

static struct snd_soc_card mt6983_card = {
	.driver_name = "mt6983",
	.owner = THIS_MODULE,
	.dai_link = mt6983_dai_links,
	.num_links = ARRAY_SIZE(mt6983_dai_links),
	.dapm_widgets = mt6983_widgets,
	.num_dapm_widgets = ARRAY_SIZE(mt6983_widgets),
	.controls = mt6983_controls,
	.num_controls = ARRAY_SIZE(mt6983_controls),
};

static struct mtk_platform_card_data mt6983_card_data = {
	.card = &mt6983_card,
};

static const struct mtk_soundcard_pdata mt6983_pdata = {
	.card_name = "mt6983-sound",
	.card_data = &mt6983_card_data,
};

static const struct of_device_id mt6983_sound_dt_match[] = {
	{ .compatible = "mediatek,mt6983-sound", .data = &mt6983_pdata },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6983_sound_dt_match);

static bool mt6983_has_link(struct device_node *np, const char *name)
{
	const char *link;

	for_each_available_child_of_node_scoped(np, child)
		if (!of_property_read_string(child, "link-name", &link) &&
		    !strcmp(link, name))
			return true;

	return false;
}

static int mt6983_sound_probe(struct platform_device *pdev)
{
	bool capture = mt6983_has_link(pdev->dev.of_node, "ADDA_IN_BE");

	mt6983_card.num_links = capture ? ARRAY_SIZE(mt6983_dai_links) : MT6983_CAPTURE1;
	/* The microphone widget and its switch come last */
	mt6983_card.num_dapm_widgets = capture ? ARRAY_SIZE(mt6983_widgets) : 1;
	mt6983_card.num_controls = capture ? ARRAY_SIZE(mt6983_controls) : 1;
	return mtk_soundcard_common_probe(pdev);
}

static struct platform_driver mt6983_sound_driver = {
	.driver = {
		.name = "mt6983-sound",
		.of_match_table = mt6983_sound_dt_match,
		.pm = &snd_soc_pm_ops,
	},
	.probe = mt6983_sound_probe,
};
module_platform_driver(mt6983_sound_driver);

MODULE_DESCRIPTION("MediaTek MT6983 ALSA SoC machine driver");
MODULE_LICENSE("GPL");
