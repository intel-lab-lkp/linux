// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
/*
 * Qualcomm Ethernet MAC address nvmem layout driver
 *
 * Each cell node carries an optional "byte-mask" — a bitmask where bit i
 * means physical byte i in the eFuse span contributes to the output MAC.
 * Valid bytes are compacted in ascending bit-index order into output
 * positions 0..hweight(byte-mask)-1; remaining output bytes are zeroed.
 * Without "byte-mask" the cell is read as a plain contiguous ETH_ALEN block.
 *
 * Example (SA8797P eth1 — physical bytes 0-4,6 are the MAC, byte 5 belongs
 * to eth0 and must be skipped):
 *   reg       = <0x0 0x7>;   // physical span: bytes 0-6
 *   byte-mask = <0x5f>;      // bits 0,1,2,3,4,6 → output[0..5]
 *
 * QFPROM reads are 4-byte word-aligned; raw_len is rounded up accordingly.
 */
#include <linux/bitops.h>
#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>

/* QFPROM register reads are 4-byte word aligned */
#define QCOM_QFPROM_WORD_SIZE    4U

struct qcom_eth_mac_priv {
	u32 byte_mask;
	u32 raw_len;
	struct device *dev;
};

static int qcom_eth_mac_post_process(void *priv, const char *id, int index,
				     unsigned int offset, void *buf, size_t bytes)
{
	struct qcom_eth_mac_priv *p = priv;
	u8 *out = buf;
	u32 out_idx = 0;
	u32 i;

	/* out_idx <= i always holds, so reading out[i] before writing out[out_idx] is safe */
	for (i = 0; i < p->raw_len && out_idx < bytes; i++) {
		if (p->byte_mask & BIT(i))
			out[out_idx++] = out[i];
	}
	memset(out + out_idx, 0, bytes - out_idx);

	dev_dbg(p->dev, "post_process %s: mask=0x%02x out=%pM\n",
		id, p->byte_mask, out);
	return 0;
}

static int qcom_eth_mac_add_cells(struct nvmem_layout *layout)
{
	struct nvmem_device *nvmem = layout->nvmem;
	struct device *dev = &layout->dev;
	struct device_node *layout_node;
	struct device_node *child;
	int ret = 0;

	layout_node = of_nvmem_layout_get_container(nvmem);
	if (!layout_node) {
		dev_err(dev, "add_cells: no nvmem-layout container node\n");
		return -ENOENT;
	}

	for_each_child_of_node(layout_node, child) {
		struct nvmem_cell_info info = {};
		struct qcom_eth_mac_priv *priv;
		u32 reg[2];
		u32 byte_mask = 0;
		u32 raw_len;
		int mask_ret;

		if (of_property_read_u32_array(child, "reg", reg, 2)) {
			dev_err(dev, "missing reg in %pOF\n", child);
			ret = -EINVAL;
			goto out;
		}

		info.name   = child->name;
		info.bytes  = ETH_ALEN;
		info.np     = of_node_get(child);

		if (reg[0] % QCOM_QFPROM_WORD_SIZE) {
			dev_err(dev, "%pOF: offset 0x%x is not %u-byte aligned\n",
				child, reg[0], QCOM_QFPROM_WORD_SIZE);
			of_node_put(info.np);
			ret = -EINVAL;
			goto out;
		}

		info.offset = reg[0];

		mask_ret = of_property_read_u32(child, "qcom,byte-mask", &byte_mask);
		if (!mask_ret && byte_mask == 0) {
			dev_err(dev, "%pOF: byte-mask must not be zero\n", child);
			of_node_put(info.np);
			ret = -EINVAL;
			goto out;
		}

		if (byte_mask) {
			if (hweight32(byte_mask) > ETH_ALEN) {
				dev_err(dev, "%pOF: byte-mask 0x%x has more than %d bits set\n",
					child, byte_mask, ETH_ALEN);
				of_node_put(info.np);
				ret = -EINVAL;
				goto out;
			}
			if ((u32)fls(byte_mask) > reg[1]) {
				dev_err(dev, "%pOF: byte-mask 0x%x references bytes beyond reg size %u\n",
					child, byte_mask, reg[1]);
				of_node_put(info.np);
				ret = -EINVAL;
				goto out;
			}
			raw_len = ALIGN((u32)fls(byte_mask), QCOM_QFPROM_WORD_SIZE);
		} else {
			/* contiguous: use a full consecutive mask */
			byte_mask = (1U << ETH_ALEN) - 1U;
			raw_len = ALIGN(ETH_ALEN, QCOM_QFPROM_WORD_SIZE);
		}

		dev_dbg(dev, "%pOF: byte_mask=0x%x raw_len=%u\n",
			 child, byte_mask, raw_len);

		if ((size_t)info.offset + (size_t)raw_len > nvmem_dev_size(nvmem)) {
			dev_err(dev, "%pOF: offset %u + raw_len %u exceeds device size %zu\n",
				child, info.offset, raw_len, nvmem_dev_size(nvmem));
			of_node_put(info.np);
			ret = -EINVAL;
			goto out;
		}

		/* allocate against nvmem parent so priv outlives layout unbind */
		priv = devm_kzalloc(layout->dev.parent, sizeof(*priv), GFP_KERNEL);
		if (!priv) {
			of_node_put(info.np);
			ret = -ENOMEM;
			goto out;
		}

		priv->byte_mask        = byte_mask;
		priv->raw_len          = raw_len;
		priv->dev              = layout->dev.parent;
		info.raw_len           = raw_len;
		info.read_post_process = qcom_eth_mac_post_process;
		info.priv              = priv;

		ret = nvmem_add_one_cell(nvmem, &info);
		if (ret) {
			of_node_put(info.np);
			dev_err(dev, "failed to add cell %s: %d\n", info.name, ret);
			goto out;
		}

		dev_dbg(dev, "%pOF: added cell '%s' offset=%u bytes=%u raw_len=%zu\n",
			 child, info.name, info.offset, info.bytes, info.raw_len);
	}

	if (!ret) {
		for_each_child_of_node(layout_node, child)
			fw_devlink_purge_absent_suppliers(of_fwnode_handle(child));
	}

out:
	of_node_put(child);
	of_node_put(layout_node);
	return ret;
}

static int qcom_eth_mac_probe(struct nvmem_layout *layout)
{
	layout->add_cells = qcom_eth_mac_add_cells;

	return nvmem_layout_register(layout);
}

static void qcom_eth_mac_remove(struct nvmem_layout *layout)
{
	nvmem_layout_unregister(layout);
}

static const struct of_device_id qcom_eth_mac_of_match[] = {
	{ .compatible = "qcom,efuse-eth-mac" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_eth_mac_of_match);

static struct nvmem_layout_driver qcom_eth_mac_layout = {
	.driver = {
		.name           = "qcom-eth-mac-layout",
		.of_match_table = qcom_eth_mac_of_match,
	},
	.probe  = qcom_eth_mac_probe,
	.remove = qcom_eth_mac_remove,
};
module_nvmem_layout_driver(qcom_eth_mac_layout);

MODULE_DESCRIPTION("Qualcomm Ethernet MAC nvmem layout driver");
MODULE_LICENSE("GPL");
