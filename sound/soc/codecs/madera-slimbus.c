// SPDX-License-Identifier: GPL-2.0-only
//
// Cirrus Logic Madera class codecs SLIMbus streams
//
// Copyright (C) 2026 Fabricio Akio <fabricioakio@gmail.com>
//

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slimbus.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>

#include "madera.h"

/* The SLIMbus clock as the FLL's reference, and the gear it is in */
#define MADERA_SLIM_CLK_RATE	1536000
#define MADERA_SLIM_CLK_GEAR	6

static struct slim_driver madera_slim_driver;

/*
 * The streams allocated on a SLIMbus device, and the lock for them. The
 * SLIMbus device goes away with its controller, whatever the codec is doing,
 * and madera_slim_remove() then releases the streams on it.
 */
static DEFINE_MUTEX(madera_slim_lock);
static LIST_HEAD(madera_slim_streams);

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

/*
 * The SLIMbus clock runs while a stream is enabled on the bus. The FLL has it
 * as its reference for as long as it runs with a stream enabled, and the
 * machine driver's reference otherwise.
 */
static int madera_slim_apply_fll(struct madera_priv *priv)
{
	struct madera_slim_clk *clk = &priv->slim_clk;
	int ret;

	lockdep_assert_held(&madera_slim_lock);

	if (!clk->users || !clk->fout)
		return madera_set_fll_refclk(clk->fll, clk->ref_src,
					     clk->ref_freq, clk->fout);

	ret = regmap_write(priv->madera->regmap, MADERA_SLIMBUS_FRAMER_REF_GEAR,
			   MADERA_SLIM_CLK_GEAR);
	if (ret)
		return ret;

	return madera_set_fll_refclk(clk->fll, MADERA_FLL_SRC_SLIMCLK,
				     MADERA_SLIM_CLK_RATE, clk->fout);
}

int madera_slim_set_fll_refclk(struct madera_priv *priv, struct madera_fll *fll,
			       int source, unsigned int fref, unsigned int fout)
{
	struct madera_slim_clk *clk = &priv->slim_clk;
	struct madera_slim_clk old;
	int ret;

	guard(mutex)(&madera_slim_lock);

	old = *clk;
	clk->fll = fll;
	clk->ref_src = source;
	clk->ref_freq = fref;
	clk->fout = fout;

	ret = madera_slim_apply_fll(priv);
	if (ret)
		*clk = old;

	return ret;
}
EXPORT_SYMBOL_GPL(madera_slim_set_fll_refclk);

int madera_slim_set_fll_syncclk(struct madera_fll *fll, int source,
				unsigned int fref, unsigned int fout)
{
	guard(mutex)(&madera_slim_lock);

	return madera_set_fll_syncclk(fll, source, fref, fout);
}
EXPORT_SYMBOL_GPL(madera_slim_set_fll_syncclk);

static void madera_slim_clock_get(struct madera_priv *priv, struct device *dev)
{
	struct madera_slim_clk *clk = &priv->slim_clk;
	int ret;

	lockdep_assert_held(&madera_slim_lock);

	if (clk->users++ || !clk->fll)
		return;

	ret = madera_slim_apply_fll(priv);
	if (ret)
		dev_err(dev, "Failed to move the FLL to the SLIMbus clock: %d\n",
			ret);
}

static void madera_slim_clock_put(struct madera_priv *priv, struct device *dev)
{
	struct madera_slim_clk *clk = &priv->slim_clk;
	int ret;

	lockdep_assert_held(&madera_slim_lock);

	if (--clk->users || !clk->fll)
		return;

	ret = madera_slim_apply_fll(priv);
	if (ret)
		dev_err(dev, "Failed to move the FLL off the SLIMbus clock: %d\n",
			ret);
}

static void madera_slim_stop(struct madera_slim_stream *stream,
			     struct device *dev)
{
	int ret, err;

	lockdep_assert_held(&madera_slim_lock);

	if (!stream->enabled)
		return;

	stream->enabled = false;
	madera_slim_clock_put(stream->priv, dev);
	ret = slim_stream_disable(stream->runtime);
	err = slim_stream_unprepare(stream->runtime);
	if (ret || err)
		dev_err(dev, "Failed to stop SLIMbus stream: %d\n",
			ret ? ret : err);
}

static void madera_slim_release(struct madera_slim_stream *stream,
				struct device *dev)
{
	lockdep_assert_held(&madera_slim_lock);

	if (!stream->runtime)
		return;

	/* In case no stop came before the free */
	madera_slim_stop(stream, dev);

	list_del(&stream->node);
	slim_stream_free(stream->runtime);
	stream->runtime = NULL;
	put_device(&stream->dev->dev);
	stream->dev = NULL;
}

static int madera_slim_hw_free(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct madera_slim_stream *stream = madera_slim_get_stream(substream, dai);

	guard(mutex)(&madera_slim_lock);
	madera_slim_release(stream, dai->dev);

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

	struct device *ref __free(put_device) = &sdev->dev;

	/*
	 * Held to the end: madera_slim_remove() runs under it, so the stream
	 * is on the list before the device's driver can be unbound.
	 */
	guard(device)(&sdev->dev);

	if (sdev->dev.driver != &madera_slim_driver.driver) {
		madera_aif_err(dai, "SLIMbus device not bound\n");
		return -ENODEV;
	}

	ret = slim_get_logical_addr(sdev);
	if (ret) {
		madera_aif_err(dai, "No SLIMbus logical address: %d\n", ret);
		return ret;
	}

	runtime = slim_stream_allocate(sdev, dai->name);
	if (IS_ERR(runtime))
		return PTR_ERR(runtime);

	stream->cfg.rate = params_rate(params);
	stream->cfg.bps = params_width(params);
	stream->cfg.ch_count = channels;
	stream->cfg.chs = stream->chs;
	stream->cfg.port_mask = GENMASK(stream->port + channels - 1,
					stream->port);
	stream->cfg.direction = substream->stream;

	guard(mutex)(&madera_slim_lock);

	/* The stream keeps the reference */
	stream->dev = to_slim_device(no_free_ptr(ref));
	stream->runtime = runtime;
	list_add(&stream->node, &madera_slim_streams);

	return 0;
}

static int madera_slim_trigger(struct snd_pcm_substream *substream, int cmd,
			       struct snd_soc_dai *dai)
{
	struct madera_slim_stream *stream = madera_slim_get_stream(substream, dai);
	int ret;

	guard(mutex)(&madera_slim_lock);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		/* The SLIMbus device went away under the stream */
		if (!stream->runtime)
			return -ENODEV;

		ret = slim_stream_prepare(stream->runtime, &stream->cfg);
		if (ret)
			return ret;

		ret = slim_stream_enable(stream->runtime);
		if (ret) {
			slim_stream_unprepare(stream->runtime);
			return ret;
		}

		stream->enabled = true;
		madera_slim_clock_get(stream->priv, dai->dev);

		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		/*
		 * A stop follows a pause or a suspend, which already did this.
		 * An error here would leave a DPCM back end marked as started.
		 */
		madera_slim_stop(stream, dai->dev);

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

	slim[SNDRV_PCM_STREAM_PLAYBACK].priv = priv;
	slim[SNDRV_PCM_STREAM_PLAYBACK].port = rx_port;
	slim[SNDRV_PCM_STREAM_CAPTURE].priv = priv;
	slim[SNDRV_PCM_STREAM_CAPTURE].port = tx_port;
}
EXPORT_SYMBOL_GPL(madera_init_slim_dai);

static int madera_slim_probe(struct slim_device *sdev)
{
	return 0;
}

static void madera_slim_remove(struct slim_device *sdev)
{
	struct madera_slim_stream *stream, *tmp;

	guard(mutex)(&madera_slim_lock);

	list_for_each_entry_safe(stream, tmp, &madera_slim_streams, node)
		if (stream->dev == sdev)
			madera_slim_release(stream, &sdev->dev);
}

static const struct slim_device_id madera_slim_id[] = {
	{ 0x01fa, 0x6360, 0, 0 }, /* CS47L35 */
	{ }
};
MODULE_DEVICE_TABLE(slim, madera_slim_id);

static struct slim_driver madera_slim_driver = {
	.driver = {
		.name = "madera-slimbus",
	},
	.probe = madera_slim_probe,
	.remove = madera_slim_remove,
	.id_table = madera_slim_id,
};
module_slim_driver(madera_slim_driver);

MODULE_DESCRIPTION("ASoC Cirrus Logic Madera codec SLIMbus streams");
MODULE_AUTHOR("Fabricio Akio <fabricioakio@gmail.com>");
MODULE_LICENSE("GPL");
