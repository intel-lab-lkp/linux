// SPDX-License-Identifier: GPL-2.0-only
//
// Cirrus Logic Madera class codecs SLIMbus streams
//
// Copyright (C) 2026 Fabricio Akio <fabricioakio@gmail.com>
//

#include <linux/bits.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slimbus.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include <linux/mfd/madera/core.h>

#include "madera.h"

/* The caller drops the reference with put_device() */
static struct slim_device *madera_slim_get_device(struct madera_priv *priv)
{
	struct device_node *np;
	struct device *dev;

	np = of_parse_phandle(priv->madera->dev->of_node,
			      "cirrus,slimbus-device", 0);
	if (!np)
		return ERR_PTR(-ENODEV);

	dev = bus_find_device_by_of_node(&slimbus_bus, np);
	of_node_put(np);
	if (!dev)
		return ERR_PTR(-ENODEV);

	return to_slim_device(dev);
}

static struct madera_slim_stream *
madera_slim_get_stream(struct snd_pcm_substream *substream,
		       struct snd_soc_dai *dai)
{
	struct madera_priv *priv = snd_soc_component_get_drvdata(dai->component);

	return &priv->dai[dai->id - 1].slim[substream->stream];
}

static int madera_slim_hw_free(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct madera_slim_stream *stream = madera_slim_get_stream(substream, dai);

	if (stream->runtime) {
		slim_stream_free(stream->runtime);
		stream->runtime = NULL;
	}

	if (stream->dev) {
		put_device(&stream->dev->dev);
		stream->dev = NULL;
	}

	return 0;
}

static int madera_slim_hw_params(struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *params,
				 struct snd_soc_dai *dai)
{
	struct madera_priv *priv = snd_soc_component_get_drvdata(dai->component);
	struct madera_slim_stream *stream = madera_slim_get_stream(substream, dai);
	unsigned int channels = params_channels(params);
	struct slim_stream_runtime *runtime;
	struct slim_device *sdev;
	int ret;

	ret = madera_hw_params_rate(substream, params, dai);
	if (ret)
		return ret;

	if (channels > stream->num_chs) {
		madera_aif_err(dai, "No SLIMbus channels for %u channels\n",
			       channels);
		return -EINVAL;
	}

	madera_slim_hw_free(substream, dai);

	sdev = madera_slim_get_device(priv);
	if (IS_ERR(sdev)) {
		madera_aif_err(dai, "No SLIMbus device: %ld\n", PTR_ERR(sdev));
		return PTR_ERR(sdev);
	}

	ret = slim_get_logical_addr(sdev);
	if (ret) {
		madera_aif_err(dai, "No SLIMbus logical address: %d\n", ret);
		goto err_put;
	}

	runtime = slim_stream_allocate(sdev, dai->name);
	if (IS_ERR(runtime)) {
		ret = PTR_ERR(runtime);
		goto err_put;
	}

	stream->cfg.rate = params_rate(params);
	stream->cfg.bps = params_width(params);
	stream->cfg.ch_count = channels;
	stream->cfg.chs = stream->chs;
	stream->cfg.port_mask = GENMASK(stream->port + channels - 1,
					stream->port);
	stream->cfg.direction = substream->stream;
	stream->dev = sdev;
	stream->runtime = runtime;

	return 0;

err_put:
	put_device(&sdev->dev);

	return ret;
}

static int madera_slim_trigger(struct snd_pcm_substream *substream, int cmd,
			       struct snd_soc_dai *dai)
{
	struct madera_slim_stream *stream = madera_slim_get_stream(substream, dai);
	int ret, err;

	if (!stream->runtime)
		return -EINVAL;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		ret = slim_stream_prepare(stream->runtime, &stream->cfg);
		if (ret)
			return ret;

		ret = slim_stream_enable(stream->runtime);
		if (ret) {
			slim_stream_unprepare(stream->runtime);
			return ret;
		}

		stream->enabled = true;

		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		/* A stop follows a pause or a suspend, which already did this */
		if (!stream->enabled)
			return 0;

		stream->enabled = false;
		ret = slim_stream_disable(stream->runtime);
		err = slim_stream_unprepare(stream->runtime);
		if (ret || err)
			madera_aif_err(dai, "Failed to stop SLIMbus stream: %d\n",
				       ret ? ret : err);

		/* An error here would leave a DPCM back end marked as started */
		return 0;
	default:
		return 0;
	}
}

static int madera_slim_set_channel_map(struct snd_soc_dai *dai,
				       unsigned int tx_num,
				       const unsigned int *tx_slot,
				       unsigned int rx_num,
				       const unsigned int *rx_slot)
{
	struct madera_priv *priv = snd_soc_component_get_drvdata(dai->component);
	struct madera_slim_stream *slim = priv->dai[dai->id - 1].slim;
	struct madera_slim_stream *tx = &slim[SNDRV_PCM_STREAM_CAPTURE];
	struct madera_slim_stream *rx = &slim[SNDRV_PCM_STREAM_PLAYBACK];

	if (tx_num > dai->driver->capture.channels_max ||
	    tx_num > ARRAY_SIZE(tx->chs) || (tx_num && !tx_slot) ||
	    rx_num > dai->driver->playback.channels_max ||
	    rx_num > ARRAY_SIZE(rx->chs) || (rx_num && !rx_slot))
		return -EINVAL;

	tx->num_chs = tx_num;
	if (tx_num)
		memcpy(tx->chs, tx_slot, tx_num * sizeof(*tx_slot));

	rx->num_chs = rx_num;
	if (rx_num)
		memcpy(rx->chs, rx_slot, rx_num * sizeof(*rx_slot));

	return 0;
}

static int madera_slim_get_channel_map(const struct snd_soc_dai *dai,
				       unsigned int *tx_num,
				       unsigned int *tx_slot,
				       unsigned int *rx_num,
				       unsigned int *rx_slot)
{
	struct madera_priv *priv = snd_soc_component_get_drvdata(dai->component);
	const struct madera_slim_stream *slim = priv->dai[dai->id - 1].slim;
	const struct madera_slim_stream *tx = &slim[SNDRV_PCM_STREAM_CAPTURE];
	const struct madera_slim_stream *rx = &slim[SNDRV_PCM_STREAM_PLAYBACK];

	if (tx_num && tx_slot) {
		*tx_num = tx->num_chs;
		memcpy(tx_slot, tx->chs, tx->num_chs * sizeof(*tx_slot));
	}

	if (rx_num && rx_slot) {
		*rx_num = rx->num_chs;
		memcpy(rx_slot, rx->chs, rx->num_chs * sizeof(*rx_slot));
	}

	return 0;
}

const struct snd_soc_dai_ops madera_slim_dai_ops = {
	.startup = &madera_startup,
	.hw_params = &madera_slim_hw_params,
	.hw_free = &madera_slim_hw_free,
	.trigger = &madera_slim_trigger,
	.set_sysclk = &madera_dai_set_sysclk,
	.set_channel_map = &madera_slim_set_channel_map,
	.get_channel_map = &madera_slim_get_channel_map,
};
EXPORT_SYMBOL_GPL(madera_slim_dai_ops);

void madera_init_slim_dai(struct madera_priv *priv, int id,
			  unsigned int rx_port, unsigned int tx_port)
{
	struct madera_slim_stream *slim = priv->dai[id].slim;

	slim[SNDRV_PCM_STREAM_PLAYBACK].port = rx_port;
	slim[SNDRV_PCM_STREAM_CAPTURE].port = tx_port;
}
EXPORT_SYMBOL_GPL(madera_init_slim_dai);

MODULE_DESCRIPTION("ASoC Cirrus Logic Madera codec SLIMbus streams");
MODULE_AUTHOR("Fabricio Akio <fabricioakio@gmail.com>");
MODULE_LICENSE("GPL");
