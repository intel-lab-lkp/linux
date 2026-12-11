// SPDX-License-Identifier: GPL-2.0
/*
 *  Copyright (C) 2019 Texas Instruments Incorporated - http://www.ti.com
 *  Author: Peter Ujfalusi <peter.ujfalusi@ti.com>
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sys_soc.h>

#include "k3-psil-priv.h"

static DEFINE_MUTEX(ep_map_mutex);
static const struct psil_ep_map *soc_ep_map;

/*
 * Describes how to pull a mapped_channel_id out of a "dmas" phandle's
 * args for controllers that use psil_get_ep_config_by_id() instead of
 * psil_get_ep_config(). One entry per compatible string, instead of
 * repeating of_device_is_compatible() at every caller.
 */
struct psil_dma_of_data {
	bool is_pktdma;
	u8 chan_id_arg_index;	/* which dma_spec.args[] index is the channel ID */
};

static const struct psil_dma_of_data am62l_pktdma_v2_of_data = {
	.is_pktdma = true,
	.chan_id_arg_index = 0,
};

static const struct psil_dma_of_data am62l_bcdma_v2_of_data = {
	.is_pktdma = false,
	.chan_id_arg_index = 2,
};

static const struct of_device_id psil_dma_of_match[] = {
	{ .compatible = "ti,am62l-dmss-pktdma", .data = &am62l_pktdma_v2_of_data },
	{ .compatible = "ti,am62l-dmss-bcdma",  .data = &am62l_bcdma_v2_of_data },
	{ /* sentinel */ },
};

static const struct soc_device_attribute k3_soc_devices[] = {
	{ .family = "AM65X", .data = &am654_ep_map },
	{ .family = "J721E", .data = &j721e_ep_map },
	{ .family = "J7200", .data = &j7200_ep_map },
	{ .family = "AM64X", .data = &am64_ep_map },
	{ .family = "J721S2", .data = &j721s2_ep_map },
	{ .family = "AM62X", .data = &am62_ep_map },
	{ .family = "AM62AX", .data = &am62a_ep_map },
	{ .family = "J784S4", .data = &j784s4_ep_map },
	{ .family = "AM62PX", .data = &am62p_ep_map },
	{ .family = "J722S", .data = &am62p_ep_map },
	{ .family = "AM62LX", .data = &am62l_ep_map },
	{ /* sentinel */ }
};

struct psil_endpoint_config *psil_get_ep_config(u32 thread_id)
{
	int i;

	mutex_lock(&ep_map_mutex);
	if (!soc_ep_map) {
		const struct soc_device_attribute *soc;

		soc = soc_device_match(k3_soc_devices);
		if (soc) {
			soc_ep_map = soc->data;
		} else {
			pr_err("PSIL: No compatible machine found for map\n");
			mutex_unlock(&ep_map_mutex);
			return ERR_PTR(-ENOTSUPP);
		}
		pr_debug("%s: Using map for %s\n", __func__, soc_ep_map->name);
	}
	mutex_unlock(&ep_map_mutex);

	if (thread_id & K3_PSIL_DST_THREAD_ID_OFFSET && soc_ep_map->dst) {
		/* check in destination thread map */
		for (i = 0; i < soc_ep_map->dst_count; i++) {
			if (soc_ep_map->dst[i].thread_id == thread_id)
				return &soc_ep_map->dst[i].ep_config;
		}
	}

	thread_id &= ~K3_PSIL_DST_THREAD_ID_OFFSET;
	if (soc_ep_map->src) {
		for (i = 0; i < soc_ep_map->src_count; i++) {
			if (soc_ep_map->src[i].thread_id == thread_id)
				return &soc_ep_map->src[i].ep_config;
		}
	}

	return ERR_PTR(-ENOENT);
}
EXPORT_SYMBOL_GPL(psil_get_ep_config);

struct psil_endpoint_config *psil_get_ep_config_by_id(u32 channel_id,
						       bool is_pktdma,
						       u32 *thread_id,
						       bool *dev_to_mem)
{
	int i;

	mutex_lock(&ep_map_mutex);
	if (!soc_ep_map) {
		const struct soc_device_attribute *soc;

		soc = soc_device_match(k3_soc_devices);
		if (soc) {
			soc_ep_map = soc->data;
		} else {
			pr_err("PSIL: No compatible machine found for map\n");
			mutex_unlock(&ep_map_mutex);
			return ERR_PTR(-ENOTSUPP);
		}
	}

	if (soc_ep_map->src) {
		for (i = 0; i < soc_ep_map->src_count; i++) {
			struct psil_ep *ep = &soc_ep_map->src[i];

			if (ep->ep_config.mapped_channel_id != (s16)channel_id)
				continue;
			if ((bool)ep->ep_config.pkt_mode != is_pktdma)
				continue;
			*thread_id = ep->thread_id;
			*dev_to_mem = true;
			mutex_unlock(&ep_map_mutex);
			return &ep->ep_config;
		}
	}

	if (soc_ep_map->dst) {
		for (i = 0; i < soc_ep_map->dst_count; i++) {
			struct psil_ep *ep = &soc_ep_map->dst[i];

			if (ep->ep_config.mapped_channel_id != (s16)channel_id)
				continue;
			if ((bool)ep->ep_config.pkt_mode != is_pktdma)
				continue;
			*thread_id = ep->thread_id;
			*dev_to_mem = false;
			mutex_unlock(&ep_map_mutex);
			return &ep->ep_config;
		}
	}

	mutex_unlock(&ep_map_mutex);
	return ERR_PTR(-ENOENT);
}
EXPORT_SYMBOL_GPL(psil_get_ep_config_by_id);

int psil_set_new_ep_config(struct device *dev, const char *name,
			   struct psil_endpoint_config *ep_config)
{
	struct psil_endpoint_config *dst_ep_config;
	struct of_phandle_args dma_spec = { 0 };
	const struct of_device_id *match;
	u32 thread_id = 0;
	u32 channel_id = 0;
	bool by_channel_id = false;
	int index;

	if (!dev || !dev->of_node)
		return -EINVAL;

	index = of_property_match_string(dev->of_node, "dma-names", name);
	if (index < 0)
		return index;

	if (of_parse_phandle_with_args(dev->of_node, "dmas", "#dma-cells",
				       index, &dma_spec))
		return -ENOENT;

	match = of_match_node(psil_dma_of_match, dma_spec.np);
	if (match) {
		const struct psil_dma_of_data *of_data = match->data;
		bool dev_to_mem;

		if (dma_spec.args_count <= of_data->chan_id_arg_index) {
			of_node_put(dma_spec.np);
			return -EINVAL;
		}

		by_channel_id = true;
		channel_id = dma_spec.args[of_data->chan_id_arg_index];
		thread_id = channel_id;
		dst_ep_config = psil_get_ep_config_by_id(channel_id,
							  of_data->is_pktdma,
							  &thread_id, &dev_to_mem);
	} else {
		thread_id = dma_spec.args[0];
		dst_ep_config = psil_get_ep_config(thread_id);
	}
	if (IS_ERR(dst_ep_config)) {
		if (by_channel_id)
			pr_err("PSIL: channel ID 0x%04x not defined in map\n",
			       channel_id);
		else
			pr_err("PSIL: thread ID 0x%04x not defined in map\n",
			       thread_id);
		of_node_put(dma_spec.np);
		return PTR_ERR(dst_ep_config);
	}

	mutex_lock(&ep_map_mutex);
	memcpy(dst_ep_config, ep_config, sizeof(*dst_ep_config));
	mutex_unlock(&ep_map_mutex);

	of_node_put(dma_spec.np);
	return 0;
}
EXPORT_SYMBOL_GPL(psil_set_new_ep_config);
MODULE_DESCRIPTION("K3 PSI-L endpoint configuration");
MODULE_LICENSE("GPL v2");
