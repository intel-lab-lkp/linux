// SPDX-License-Identifier: GPL-2.0
/*
 * AMD MicroBlaze/V BRAM-based Remote Processor driver
 *
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 *
 * This driver supports soft-core processors (MicroBlaze, MicroBlaze-V, or
 * similar) instantiated in AMD programmable logic, using dual-port BRAM
 * for firmware storage and execution.
 *
 * The firmware memory (BRAM) is described in the processor-local address
 * space and translated to the Linux-visible system physical address with
 * standard devicetree address translation.
 *
 * Reset is controlled via GPIO connected to Processor System Reset IP.
 */

#include <linux/bitmap.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/consumer.h>
#include <linux/mailbox/zynqmp-ipi-message.h>
#include <linux/mailbox_client.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/workqueue.h>

#include "remoteproc_internal.h"

/* Driver storage limit for notify IDs, carried as 32-bit mailbox words. */
#define AMD_BRAM_RPROC_NUM_NOTIFY_IDS	256

/**
 * struct amd_bram_rproc - AMD MicroBlaze/V BRAM-based remoteproc private data
 * @dev: device pointer
 * @reset: GPIO descriptor for reset control (active-low)
 * @clk: processor clock
 * @rproc: remote processor instance
 * @client: shared mailbox client for TX and RX
 * @tx_chan: transmit mailbox channel
 * @rx_chan: receive mailbox channel
 * @notify_msgs: persistent mailbox payload storage indexed by notify ID
 * @pending_notify_ids: notifications awaiting process-context dispatch
 * @rx_work: work item that dispatches received virtqueue notifications
 */
struct amd_bram_rproc {
	struct device *dev;
	struct gpio_desc *reset;
	struct clk *clk;
	struct rproc *rproc;
	struct mbox_client client;
	struct mbox_chan *tx_chan;
	struct mbox_chan *rx_chan;
	struct zynqmp_ipi_message *notify_msgs[AMD_BRAM_RPROC_NUM_NOTIFY_IDS];
	DECLARE_BITMAP(pending_notify_ids, AMD_BRAM_RPROC_NUM_NOTIFY_IDS);
	struct work_struct rx_work;
};

/**
 * amd_bram_rproc_dispatch_notifications() - Dispatch queued notify IDs
 * @work: receive work item
 *
 * The bitmap coalesces repeated notifications for the same ID. Dispatch in
 * process context because a virtqueue callback can sleep.
 */
static void amd_bram_rproc_dispatch_notifications(struct work_struct *work)
{
	struct amd_bram_rproc *priv =
		container_of(work, struct amd_bram_rproc, rx_work);
	unsigned long notifyid;

	for_each_set_bit(notifyid, priv->pending_notify_ids,
			 AMD_BRAM_RPROC_NUM_NOTIFY_IDS) {
		clear_bit(notifyid, priv->pending_notify_ids);
		if (rproc_vq_interrupt(priv->rproc, notifyid) == IRQ_NONE)
			dev_dbg(priv->dev, "no virtqueue for notifyid %lu\n",
				notifyid);
	}
}

/**
 * amd_bram_rproc_rx_callback() - Queue notify IDs from a mailbox message
 * @client: shared mailbox client
 * @msg: mailbox payload, valid until this callback returns
 *
 * Each payload word carries one 32-bit notify ID. The callback may run in
 * atomic context, so record the IDs and defer virtqueue dispatch to work.
 */
static void amd_bram_rproc_rx_callback(struct mbox_client *client, void *msg)
{
	struct amd_bram_rproc *priv =
		container_of(client, struct amd_bram_rproc, client);
	struct zynqmp_ipi_message *mb_msg = msg;
	size_t offset;
	u32 notifyid;

	if (!msg) {
		dev_warn_ratelimited(priv->dev,
				     "received mailbox notification without data\n");
		return;
	}

	if (!mb_msg->len || mb_msg->len % sizeof(u32)) {
		dev_warn_ratelimited(priv->dev,
				     "malformed mailbox notification: %zu bytes\n",
				     mb_msg->len);
		return;
	}

	for (offset = 0; offset < mb_msg->len; offset += sizeof(u32)) {
		memcpy(&notifyid, &mb_msg->data[offset], sizeof(notifyid));
		if (notifyid >= AMD_BRAM_RPROC_NUM_NOTIFY_IDS) {
			dev_warn_ratelimited(priv->dev, "invalid notify id %u\n",
					     notifyid);
			continue;
		}

		set_bit(notifyid, priv->pending_notify_ids);
	}

	schedule_work(&priv->rx_work);
}

/**
 * amd_bram_rproc_kick() - Notify the remote of a virtqueue update
 * @rproc: remote processor instance
 * @vqid: remoteproc notify ID for the virtqueue
 *
 * Order vring writes before submitting the persistent mailbox payload,
 * which the mailbox core may send after this callback returns.
 */
static void amd_bram_rproc_kick(struct rproc *rproc, int vqid)
{
	struct amd_bram_rproc *priv = rproc->priv;
	int ret;

	if (!priv->tx_chan) {
		dev_warn_ratelimited(priv->dev,
				     "cannot kick vq%d: no TX mailbox\n", vqid);
		return;
	}

	if (vqid < 0 || vqid >= AMD_BRAM_RPROC_NUM_NOTIFY_IDS) {
		dev_err_ratelimited(priv->dev, "invalid notify id %d\n", vqid);
		return;
	}

	/* Make vring writes visible before the mailbox doorbell. */
	wmb();
	ret = mbox_send_message(priv->tx_chan, priv->notify_msgs[vqid]);
	if (ret < 0)
		dev_err_ratelimited(priv->dev, "failed to kick vq%d: %d\n",
				    vqid, ret);
}

/**
 * amd_bram_rproc_release_mboxes() - Release the virtqueue mailbox channels
 * @data: BRAM remote processor state
 *
 * Shut down RX before draining work so no callback can queue more work.
 * Keep TX available until any running receive work has finished kicking queues.
 */
static void amd_bram_rproc_release_mboxes(void *data)
{
	struct amd_bram_rproc *priv = data;

	mbox_free_channel(priv->rx_chan);
	priv->rx_chan = NULL;
	cancel_work_sync(&priv->rx_work);
	mbox_free_channel(priv->tx_chan);
	priv->tx_chan = NULL;
}

/**
 * amd_bram_rproc_request_mboxes() - Set up optional virtqueue notifications
 * @priv: BRAM remote processor state
 *
 * Initialize the payloads before either channel can be used. The mailbox
 * core queues pointers, so the payload for each notify ID stays valid and
 * immutable for the lifetime of the channels.
 *
 * Return: 0 on success or if no mailboxes are described, or a negative errno.
 */
static int amd_bram_rproc_request_mboxes(struct amd_bram_rproc *priv)
{
	struct zynqmp_ipi_message *msg;
	struct mbox_chan *chan;
	u32 notifyid;
	int ret;

	if (!of_property_present(priv->dev->of_node, "mboxes"))
		return 0;

	INIT_WORK(&priv->rx_work, amd_bram_rproc_dispatch_notifications);
	priv->client.dev = priv->dev;
	priv->client.rx_callback = amd_bram_rproc_rx_callback;
	for (notifyid = 0; notifyid < AMD_BRAM_RPROC_NUM_NOTIFY_IDS; notifyid++) {
		msg = devm_kzalloc(priv->dev, struct_size(msg, data, sizeof(notifyid)),
				   GFP_KERNEL);
		if (!msg)
			return -ENOMEM;

		msg->len = sizeof(notifyid);
		memcpy(msg->data, &notifyid, sizeof(notifyid));
		priv->notify_msgs[notifyid] = msg;
	}

	chan = mbox_request_channel_byname(&priv->client, "tx");
	if (IS_ERR(chan))
		return dev_err_probe(priv->dev, PTR_ERR(chan),
				     "failed to request tx mailbox\n");
	priv->tx_chan = chan;

	chan = mbox_request_channel_byname(&priv->client, "rx");
	if (IS_ERR(chan)) {
		ret = PTR_ERR(chan);
		amd_bram_rproc_release_mboxes(priv);
		return dev_err_probe(priv->dev, ret,
				     "failed to request rx mailbox\n");
	}
	priv->rx_chan = chan;

	/* Register before devm_rproc_add() so remoteproc shuts down first. */
	return devm_add_action_or_reset(priv->dev, amd_bram_rproc_release_mboxes,
					priv);
}

/**
 * amd_bram_rproc_stage_reserved_mem() - Prepare entries for DT memory regions
 * @priv: BRAM remote processor state
 * @carveouts: temporary list that owns the entries until prepare succeeds
 *
 * Return: 0 on success or a negative errno. The caller frees any entries
 * already linked to @carveouts on failure.
 */
static int amd_bram_rproc_stage_reserved_mem(struct amd_bram_rproc *priv,
					     struct list_head *carveouts)
{
	struct device_node *np = priv->dev->of_node;
	struct rproc_mem_entry *mem;
	int count, ret, i;

	if (!of_property_present(np, "memory-region"))
		return 0;

	count = of_reserved_mem_region_count(np);
	if (count < 0)
		return count;

	for (i = 0; i < count; i++) {
		struct resource res;
		const char *name;

		ret = of_property_read_string_index(np, "memory-region-names",
						    i, &name);
		if (ret)
			return dev_err_probe(priv->dev, ret,
					     "failed to read memory-region name %d\n", i);

		ret = of_reserved_mem_region_to_resource(np, i, &res);
		if (ret)
			return dev_err_probe(priv->dev, ret,
					     "failed to parse memory-region %d\n", i);

		/* The remote uses the physical address as device address. */
		if (res.end > U32_MAX)
			return dev_err_probe(priv->dev, -EINVAL,
					     "memory-region %d %pR is above 4 GiB\n",
					     i, &res);

		if (!strcmp(name, "vdev0buffer"))
			mem = rproc_of_resm_mem_entry_init(priv->dev, i,
							   resource_size(&res),
							   res.start, "%s", name);
		else
			mem = rproc_mem_entry_init(priv->dev, NULL,
						   (dma_addr_t)res.start,
						   resource_size(&res), res.start,
						   rproc_mem_entry_ioremap_wc,
						   rproc_mem_entry_iounmap,
						   "%s", name);
		if (!mem)
			return -ENOMEM;

		list_add_tail(&mem->node, carveouts);
		dev_dbg(priv->dev, "reserved memory carveout %pR\n", &res);
	}

	return 0;
}

/**
 * amd_bram_rproc_prepare() - Register BRAM and optional RPMsg memory
 * @rproc: remote processor instance
 *
 * The core skips resource cleanup on prepare failure. Publish the
 * carveouts only after all entries and coredump segments are ready.
 *
 * Return: 0 on success or a negative errno.
 */
static int amd_bram_rproc_prepare(struct rproc *rproc)
{
	LIST_HEAD(carveouts);
	struct amd_bram_rproc *priv = rproc->priv;
	struct rproc_mem_entry *mem, *tmp;
	struct resource res;
	u64 da, size;
	int ret;

	ret = of_property_read_reg(priv->dev->of_node, 0, &da, &size);
	if (ret) {
		dev_err(priv->dev, "failed to parse executable memory reg\n");
		return ret;
	}

	if (!size || size > U32_MAX) {
		dev_err(priv->dev, "invalid executable memory size\n");
		return -EINVAL;
	}

	if (da > U32_MAX) {
		dev_err(priv->dev, "invalid executable memory address\n");
		return -EINVAL;
	}

	ret = of_address_to_resource(priv->dev->of_node, 0, &res);
	if (ret) {
		dev_err(priv->dev, "failed to translate executable memory reg\n");
		return ret;
	}

	mem = rproc_mem_entry_init(priv->dev, NULL, (dma_addr_t)res.start,
				   resource_size(&res), da,
				   rproc_mem_entry_ioremap_wc,
				   rproc_mem_entry_iounmap,
				   dev_name(priv->dev));
	if (!mem)
		return -ENOMEM;

	list_add_tail(&mem->node, &carveouts);

	ret = amd_bram_rproc_stage_reserved_mem(priv, &carveouts);
	if (ret)
		goto free_carveouts;

	list_for_each_entry(mem, &carveouts, node) {
		/* The virtio DMA pool has no remoteproc CPU mapping. */
		if (mem->of_resm_idx != -1)
			continue;

		ret = rproc_coredump_add_segment(rproc, mem->da, mem->len);
		if (ret)
			goto free_segments;
	}

	list_for_each_entry_safe(mem, tmp, &carveouts, node) {
		list_del(&mem->node);
		rproc_add_carveout(rproc, mem);
	}
	return 0;

free_segments:
	rproc_coredump_cleanup(rproc);
free_carveouts:
	list_for_each_entry_safe(mem, tmp, &carveouts, node) {
		list_del(&mem->node);
		kfree(mem);
	}
	return ret;
}

static int amd_bram_rproc_start(struct rproc *rproc)
{
	struct amd_bram_rproc *priv = rproc->priv;
	int ret;

	/* Enable clock before releasing reset */
	ret = clk_prepare_enable(priv->clk);
	if (ret) {
		dev_err(priv->dev, "failed to enable clock: %d\n", ret);
		return ret;
	}

	/* Deassert reset and let the processor run. */
	ret = gpiod_set_value_cansleep(priv->reset, 0);
	if (ret) {
		dev_err(priv->dev, "failed to deassert reset: %d\n", ret);
		clk_disable_unprepare(priv->clk);
		return ret;
	}

	return 0;
}

static int amd_bram_rproc_stop(struct rproc *rproc)
{
	struct amd_bram_rproc *priv = rproc->priv;
	int ret;

	/* Assert reset before disabling the processor clock. */
	ret = gpiod_set_value_cansleep(priv->reset, 1);
	if (ret) {
		dev_err(priv->dev, "failed to assert reset: %d\n", ret);
		return ret;
	}
	if (priv->rx_chan) {
		cancel_work_sync(&priv->rx_work);
		bitmap_zero(priv->pending_notify_ids, AMD_BRAM_RPROC_NUM_NOTIFY_IDS);
	}

	/* Disable clock after asserting reset */
	clk_disable_unprepare(priv->clk);

	return 0;
}

static int amd_bram_rproc_parse_fw(struct rproc *rproc,
				   const struct firmware *fw)
{
	rproc_elf_load_rsc_table_optional(rproc, fw, dev_dbg,
					  "no resource table found\n");
	return 0;
}

static const struct rproc_ops amd_bram_rproc_ops = {
	.prepare	= amd_bram_rproc_prepare,
	.start		= amd_bram_rproc_start,
	.stop		= amd_bram_rproc_stop,
	.load		= rproc_elf_load_segments,
	.sanity_check	= rproc_elf_sanity_check,
	.get_boot_addr	= rproc_elf_get_boot_addr,
	.parse_fw	= amd_bram_rproc_parse_fw,
	.find_loaded_rsc_table = rproc_elf_find_loaded_rsc_table,
	.kick		= amd_bram_rproc_kick,
};

static int amd_bram_rproc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct amd_bram_rproc *priv;
	const char *fw_name = NULL;
	struct rproc *rproc;
	int ret;

	ret = rproc_of_parse_firmware(dev, 0, &fw_name);
	if (ret < 0 && ret != -EINVAL)
		return dev_err_probe(dev, ret,
				     "failed to parse firmware-name property\n");

	rproc = devm_rproc_alloc(dev, dev_name(dev), &amd_bram_rproc_ops,
				 fw_name, sizeof(*priv));
	if (!rproc)
		return -ENOMEM;

	priv = rproc->priv;
	priv->dev = dev;
	priv->rproc = rproc;

	/* Get the processor clock */
	priv->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(priv->clk))
		return dev_err_probe(dev, PTR_ERR(priv->clk),
				     "failed to get clock\n");

	/*
	 * Keep the processor in reset until remoteproc has finished loading
	 * firmware into the executable memory window described by reg and
	 * translated through the parent bus ranges property.
	 */
	priv->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(priv->reset))
		return dev_err_probe(dev, PTR_ERR(priv->reset),
				     "failed to get reset gpio\n");

	ret = amd_bram_rproc_request_mboxes(priv);
	if (ret)
		return ret;

	rproc->auto_boot = false;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return dev_err_probe(dev, ret, "failed to set DMA mask\n");

	platform_set_drvdata(pdev, rproc);

	ret = devm_rproc_add(dev, rproc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register rproc\n");

	return 0;
}

static const struct of_device_id amd_bram_rproc_of_match[] = {
	{ .compatible = "xlnx,zynqmp-bram-rproc" },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, amd_bram_rproc_of_match);

static struct platform_driver amd_bram_rproc_driver = {
	.probe = amd_bram_rproc_probe,
	.driver = {
		.name = "amd-bram-rproc",
		.of_match_table = amd_bram_rproc_of_match,
	},
};
module_platform_driver(amd_bram_rproc_driver);

MODULE_DESCRIPTION("AMD MicroBlaze/V BRAM-based Remote Processor driver");
MODULE_AUTHOR("Ben Levinsky <ben.levinsky@amd.com>");
MODULE_LICENSE("GPL");
