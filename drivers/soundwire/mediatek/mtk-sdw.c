// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SoundWire master driver
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */

#include <linux/bitops.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/soundwire/sdw.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-acpi.h>
#include <sound/soc-dai.h>
#include "mtk-sdw.h"
#include "mtk-sdw-clk.h"
#include "mtk-sdw-mach.h"
#include "mtk-sdw-top.h"
#include "bus.h"

static int mtk_sdw_parse_dp_allocation(struct mtk_sdw *mst, int idx,
				       struct fwnode_handle *node)
{
	struct mtk_sdw_link *link = &mst->links[idx];
	u32 dp[4];
	int ret;

	ret = fwnode_property_read_u32_array(node, "acpi-scd-dp-allocation", dp,
					     ARRAY_SIZE(dp));
	if (ret)
		return dev_err_probe(mst->dev, ret,
				     "link %d: bad acpi-scd-dp-allocation\n",
				     idx);

	/* { source_base, source_num, sink_base, sink_num } */
	link->src_base = dp[0];
	link->src_num = dp[1];
	link->sink_base = dp[2];
	link->sink_num = dp[3];

	dev_dbg(mst->dev, "link %d DP alloc: src %u..%u, sink %u..%u\n", idx,
		link->src_base, link->src_base + link->src_num - 1,
		link->sink_base, link->sink_base + link->sink_num - 1);
	return 0;
}

static int mtk_sdw_parse_dev_list(struct mtk_sdw *mst, int idx,
				  struct fwnode_handle *node)
{
	struct mtk_sdw_link *link = &mst->links[idx];
	int count;

	count = fwnode_property_count_u32(node, "acpi-scd-dev-list");
	if (count <= 0) {
		link->dev_count = 0;
		return 0;
	}

	if (count % 2)
		return dev_err_probe(mst->dev, -EINVAL,
				     "link %d: acpi-scd-dev-list has odd u32 count %d\n",
				     idx, count);

	link->dev_count = count / 2;

	return 0;
}

static int mtk_sdw_parse_link_subprops(struct mtk_sdw *mst, int idx)
{
	struct fwnode_handle *node;
	char key[48];
	int ret;

	snprintf(key, sizeof(key), "acpi-scd-%d-subproperties", idx);
	node = device_get_named_child_node(mst->dev, key);
	if (!node)
		return dev_err_probe(mst->dev, -ENODEV,
				     "link %d: missing %s node\n", idx, key);

	ret = mtk_sdw_parse_dp_allocation(mst, idx, node);
	if (ret)
		goto out;

	ret = mtk_sdw_parse_dev_list(mst, idx, node);
out:
	fwnode_handle_put(node);
	return ret;
}

/* =======================================================================
 * ASoC DAI layer  (ALSA <-> SoundWire stream binding)
 * =======================================================================
 */

static int mtk_sdw_set_sdw_stream(struct snd_soc_dai *dai, void *stream,
				  int direction)
{
	struct mtk_sdw *mst = snd_soc_dai_get_drvdata(dai);

	mst->dais[dai->id].sruntime = stream;
	return 0;
}

static void *mtk_sdw_get_sdw_stream(struct snd_soc_dai *dai, int direction)
{
	struct mtk_sdw *mst = snd_soc_dai_get_drvdata(dai);

	return mst->dais[dai->id].sruntime;
}

static void mtk_sdw_dai_release_params(struct mtk_sdw *mst,
				       struct mtk_sdw_dai *mdai)
{
	int i;

	for (i = 0; i < mdai->pdi_count; i++)
		mtk_sdw_clear_pdi_settings(&mdai->link->core,
					   &mdai->pdi_params[i]);
	mdai->pdi_count = 0;
	mtk_sdw_clear_stream_ctx(&mdai->link->core, mdai->sruntime);

	if (mdai->top_stream.group_sync_id > 0)
		mtk_sdw_top_group_sync_release(&mst->top,
					       mdai->top_stream.group_sync_id);
	memset(&mdai->top_stream, 0, sizeof(mdai->top_stream));
	memset(mdai->top_pdi_params, 0, sizeof(mdai->top_pdi_params));
}

static int mtk_sdw_dai_hw_params(struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *params,
				 struct snd_soc_dai *dai)
{
	struct mtk_sdw *mst = snd_soc_dai_get_drvdata(dai);
	struct mtk_sdw_dai *mdai = &mst->dais[dai->id];
	struct sdw_stream_config sconfig = { 0 };
	struct sdw_port_config pconfig = { 0 };
	struct mtk_sdw_port_params mtk_port_param = { 0 };
	struct mtk_sdw_top_pdi_params *top_params;
	int dir, ret, i, fs;
	unsigned long pdis;
	unsigned int pdi;
	unsigned int channels = params_channels(params);
	struct mtk_sdw_stream_ctx ctx = {
		.stream = mdai->sruntime,
		.pcm_ch = channels,
	};
	unsigned int rate = params_rate(params);
	unsigned int pdi_count;
	unsigned int ch_per_pdi = SDW_DEFAULT_CH_PER_PDI;
	unsigned int tmp = 0;
	unsigned int group_sync_config = 0;
	unsigned int pdi_begin;
	unsigned int last_pdi;

	mdai->suspended = false;
	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		dir = SDW_DATA_DIR_RX;
	else
		dir = SDW_DATA_DIR_TX;

	fs = mtk_sdw_derive_fs_mode(mst, rate);
	if (fs < 0)
		return fs;

	pdis = (mdai->port_num < MTK_SDW_MAX_DP) ?
		mst->dp_pdi_mask[mdai->port_num] : 0;
	for_each_set_bit(pdi, &pdis, MTK_SDW_MAX_DP) {
		if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
			dev_dbg(dai->dev, "DP%u -> PDI%u\n",
				mdai->port_num, pdi);
		else
			dev_dbg(dai->dev, "DP%u <- PDI%u\n",
				mdai->port_num, pdi);
		if (tmp++) {
			if (pdi != last_pdi + 1) {
				dev_dbg(dai->dev,
					"unexpected last PDI %u, PDI%u\n",
					last_pdi, pdi);
				return -EINVAL;
			}
		} else {
			pdi_begin = pdi;
		}
		last_pdi = pdi;
	}

	pdi_count = (channels + ch_per_pdi - 1) / ch_per_pdi;
	if (pdi_count > SDW_PDI_CONFIG_NUM) {
		dev_err(dai->dev, "too many PDIs %u for %u channels\n",
			pdi_count, channels);
		return -EINVAL;
	}

	if (tmp != pdi_count) {
		dev_err(dai->dev, "pdi mask 0x%lx doesn't match channel %u",
			pdis, channels);
		return -EINVAL;
	}

	/*
	 * ALSA allows HW_PARAMS again from SETUP or PREPARED without an
	 * intervening HW_FREE: drop the previous call's group sync
	 * reference and PDI state so nothing leaks or is released twice.
	 */
	mtk_sdw_dai_release_params(mst, mdai);

	if (pdi_count > 1) {
		ret = mtk_sdw_top_group_sync_acquire(&mst->top,
						     dir == SDW_DATA_DIR_TX);
		if (ret <= 0)
			return -EINVAL;
		mdai->top_stream.group_sync_id = ret;

		ret = mtk_sdw_top_group_sync_config_get(&mst->top,
							mdai->top_stream.group_sync_id,
							&group_sync_config);
		if (ret < 0)
			goto err_release;

		mdai->top_stream.use_group_sync = true;
	}

	/* update pdi_params */
	mdai->pdi_count = pdi_count;
	mdai->top_stream.need_enable_delay = true;
	for (i = 0; i < pdi_count; i++) {
		mdai->pdi_params[i].pdi_num = pdi_begin++;
		mdai->pdi_params[i].port_num = mdai->port_num;
		mdai->pdi_params[i].ch_mask = (1 << (i * ch_per_pdi)) |
			(1 << (i * ch_per_pdi + 1));

		top_params = &mdai->top_pdi_params[i];
		top_params->group_sync = group_sync_config;
		top_params->bra_slave = 0;
		top_params->bra_mode = 0;
		top_params->bra_eop = (top_params->bra_mode != 0) ? 1 : 0;
		top_params->dmic_1xen = 0;
		top_params->pdm_one_wire = 0;
		top_params->pdm_mode = 0;
		top_params->clock = IS_48K_RATE_DOMAIN(rate) ? 1 : 0;
		top_params->pdm2pcm = 0;
		top_params->sdw_ip_sel = mdai->link->ip_idx;
		top_params->domain = MTK_SDW_APLL_CLK_DOMAIN;
		top_params->fs = (u32)fs;

		if (top_params->bra_mode != 0 && top_params->bra_slave != 0)
			mdai->top_stream.need_enable_delay = false;
	}

	pconfig.num = mdai->port_num;
	/* the manager only supports an even number of channels: mono uses CHANNELEN 0x3 */
	pconfig.ch_mask = GENMASK(round_up(channels, 2) - 1, 0);

	sconfig.frame_rate = rate;
	/* an even count reserves the right bandwidth, mirror mode is redone in compute_params */
	sconfig.ch_count = round_up(channels, 2);
	sconfig.bps = snd_pcm_format_width(params_format(params));
	sconfig.direction = dir;
	sconfig.type = SDW_STREAM_PCM;

	mtk_port_param.port_num = pconfig.num;
	mtk_port_param.bpt_payload_type = 0;
	mtk_port_param.bpt_en = true;
	mtk_sdw_configure_port_params(&mdai->link->core, &mtk_port_param, dir);

	for (i = 0; i < mdai->pdi_count; i++) {
		top_params = &mdai->top_pdi_params[i];
		mtk_sdw_top_configure_pdi(&mst->top, mdai->pdi_params[i].pdi_num,
					  top_params);
		mtk_sdw_configure_pdi_params(&mdai->link->core,
					     &mdai->pdi_params[i]);
		mtk_sdw_clear_pdi_fifo(&mdai->link->core,
				       &mdai->pdi_params[i]);
	}

	mtk_sdw_set_stream_ctx(&mdai->link->core, &ctx);

	ret = sdw_stream_add_master(&mdai->link->core.bus, &sconfig, &pconfig,
				    1, mdai->sruntime);
	if (ret)
		goto err_release;

	return 0;

err_release:
	mtk_sdw_dai_release_params(mst, mdai);
	return ret;
}

static int mtk_sdw_dai_hw_free(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct mtk_sdw *mst = snd_soc_dai_get_drvdata(dai);
	struct mtk_sdw_dai *mdai = &mst->dais[dai->id];
	int ret;

	ret = sdw_stream_remove_master(&mdai->link->core.bus, mdai->sruntime);
	if (ret < 0)
		dev_err(dai->dev, "remove manager from stream %s failed: %d\n",
			mdai->sruntime->name, ret);

	mdai->suspended = false;
	mtk_sdw_dai_release_params(mst, mdai);
	return ret;
}

static int mtk_sdw_dai_prepare(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct mtk_sdw *mst = snd_soc_dai_get_drvdata(dai);
	struct mtk_sdw_dai *mdai = &mst->dais[dai->id];
	struct mtk_sdw_port_params mtk_port_param = { 0 };
	int i, dir;

	if (mdai->suspended) {
		mdai->suspended = false;

		if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
			dir = SDW_DATA_DIR_RX;
		else
			dir = SDW_DATA_DIR_TX;

		mtk_port_param.port_num = mdai->port_num;
		mtk_port_param.bpt_payload_type = 0;
		mtk_port_param.bpt_en = true;
		mtk_sdw_configure_port_params(&mdai->link->core,
					      &mtk_port_param, dir);

		for (i = 0; i < mdai->pdi_count; i++) {
			mtk_sdw_configure_pdi_params(&mdai->link->core,
						     &mdai->pdi_params[i]);
		}
	}

	for (i = 0; i < mdai->pdi_count; i++) {
		mtk_sdw_clear_pdi_fifo(&mdai->link->core,
				       &mdai->pdi_params[i]);
	}

	return 0;
}

/* configure top stream here, it is called before dai_link ops */
static int mtk_sdw_dai_trigger(struct snd_pcm_substream *substream, int cmd,
			       struct snd_soc_dai *dai)
{
	struct mtk_sdw *mst = snd_soc_dai_get_drvdata(dai);
	struct mtk_sdw_dai *mdai = &mst->dais[dai->id];

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		return mtk_sdw_top_enable_stream(&mst->top, &mdai->top_stream,
						 mdai->top_pdi_params,
						 mdai->pdi_params,
						 mdai->pdi_count);
	case SNDRV_PCM_TRIGGER_SUSPEND:
		mdai->suspended = true;
		fallthrough;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		return mtk_sdw_top_disable_stream(&mst->top, &mdai->top_stream,
						  mdai->pdi_params,
						  mdai->pdi_count);
	default:
		return -EINVAL;
	}
}

static const struct snd_soc_dai_ops mtk_sdw_dai_ops = {
	.hw_params = mtk_sdw_dai_hw_params,
	.hw_free = mtk_sdw_dai_hw_free,
	.prepare = mtk_sdw_dai_prepare,
	.trigger = mtk_sdw_dai_trigger,
	.set_stream = mtk_sdw_set_sdw_stream,
	.get_stream = mtk_sdw_get_sdw_stream,
};

/* =======================================================================
 * Per-IP bring-up
 * =======================================================================
 */

static int mtk_sdw_link_init(struct mtk_sdw *mst, int idx)
{
	struct mtk_sdw_link *link = &mst->links[idx];
	struct mtk_sdw_core *core = &link->core;
	int ret;

	link->ip_idx = idx;

	core->dev = mst->dev;

	core->bus.link_id  = idx;
	core->bus.clk_stop_timeout = 20;
	core->bus.prop.mclk_freq = SDW_DEFAULT_MCLK_CLK_FREQ;

	ret = mtk_sdw_core_init(core);
	if (ret)
		return ret;

	ret = mtk_sdw_enable_top_clock(mst, idx);
	if (ret)
		return ret;

	ret = sdw_bus_master_add(&core->bus, mst->dev, mst->dev->fwnode);
	if (ret) {
		dev_err(mst->dev, "IP%d: bus_master_add failed: %d\n",
			idx, ret);
		goto err_bus;
	}

	mtk_sdw_enable_irq(core, true);

	ret = mtk_sdw_core_hw_init(core);
	if (ret) {
		mtk_sdw_enable_irq(core, false);
		sdw_bus_master_delete(&core->bus);
		goto err_bus;
	}

	dev_info(mst->dev, "IP%d: SoundWire bus ready\n", idx);
	return 0;

err_bus:
	mtk_sdw_disable_top_clock(mst, idx);

	return ret;
}

static void mtk_sdw_link_deinit(struct mtk_sdw *mst, int idx)
{
	struct mtk_sdw_core *core = &mst->links[idx].core;

	mtk_sdw_enable_irq(core, false);
	sdw_bus_master_delete(&core->bus);
	mtk_sdw_disable_top_clock(mst, idx);
}

static void mtk_init_sdw_master(struct mtk_sdw *mst)
{
	int i;

	mst->top.tzd_delay = 3;
	mst->top.tzd_inverse = 0;
	mst->top.phy_delay = 2;
	mst->top.phy_double_delay = 0;
	mst->num_links = MTK_SDW_CONTROLLER_NUM;

	for (i = 0; i < MTK_SDW_CONTROLLER_NUM; i++)
		mst->controller_en_list |= (1UL << i);
}

static int mtk_sdw_register_machine(struct mtk_sdw *mst)
{
	struct snd_soc_acpi_mach *mach;
	int ret;

	mach = mtk_sdw_machine_select(mst);
	if (!mach) {
		dev_info(mst->dev, "no card from this controller\n");
		return 0;   /* no card from this controller; not an error */
	}

	mst->mach_dev = platform_device_register_data(mst->dev, mach->drv_name,
						      PLATFORM_DEVID_NONE,
						      mach, sizeof(*mach));
	if (IS_ERR(mst->mach_dev)) {
		dev_err(mst->dev, "failed to register machine %s\n",
			mach->drv_name);
		ret = PTR_ERR(mst->mach_dev);
		mst->mach_dev = NULL;
		return ret;
	}

	dev_info(mst->dev, "registered SoundWire machine %s\n", mach->drv_name);
	return 0;
}

static int mtk_sdw_parse_acpi_scd_props(struct mtk_sdw *mst)
{
	struct device *dev = mst->dev;
	u32 hw_ver = MTK_SDW_HW_VER_MT8901;
	u32 controller_list;
	u32 controller_en_list;

	device_property_read_u32(dev, "acpi-scd-hw-ver", &hw_ver);
	if (hw_ver >= MTK_SDW_HW_VER_MAX)
		return dev_err_probe(dev, -EINVAL,
				     "unknown acpi-scd-hw-ver %u\n", hw_ver);

	mst->hw_ver = hw_ver;

	/* Timing delays from ACPI _DSD. */
	device_property_read_u32(dev, "acpi-scd-tzd-delay",
				 &mst->top.tzd_delay);
	device_property_read_u32(dev, "acpi-scd-phy-delay",
				 &mst->top.phy_delay);
	device_property_read_u32(dev, "acpi-scd-phy-double-delay",
				 &mst->top.phy_double_delay);

	if (mst->top.tzd_delay <= mst->top.phy_delay) {
		dev_err(dev, "invalid delay, tzd %u - phy %u",
			mst->top.tzd_delay, mst->top.phy_delay);
		return -EINVAL;
	}

	/*
	 * "acpi-scd-controller-list" is a bitmask of
	 * which ones (bit N = controller N) actually have an
	 * "acpi-scd-%d-subproperties" node to parse.
	 */
	mst->controller_list = GENMASK(MTK_SDW_CONTROLLER_NUM - 1, 0);
	if (!device_property_read_u32(dev, "acpi-scd-controller-list",
				      &controller_list)) {
		if (!controller_list ||
		    (controller_list & ~GENMASK(MTK_SDW_CONTROLLER_NUM - 1, 0)))
			return dev_err_probe(dev, -EINVAL,
					     "invalid acpi-scd-controller-list 0x%x\n",
					     controller_list);

		mst->controller_list = controller_list;
	}

	/*
	 * "acpi-scd-controller-enable-list" is a separate bitmask (bit N =
	 * controller N) of which of the described controllers above are
	 * actually enabled for use.
	 */
	if (!device_property_read_u32(dev, "acpi-scd-controller-enable-list",
				      &controller_en_list)) {
		if (controller_en_list & ~GENMASK(MTK_SDW_CONTROLLER_NUM - 1, 0))
			return dev_err_probe(dev, -EINVAL,
					     "invalid acpi-scd-controller-enable-list 0x%x\n",
					     controller_en_list);

		mst->controller_en_list = controller_en_list;
	}

	return 0;
}
