// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Nebula Matrix Limited.
 */
#include <linux/device.h>
#include <linux/pci.h>
#include "nbl_dev.h"

static void nbl_dev_clean_mailbox_schedule(struct nbl_dev_mgt *dev_mgt);

/* ----------  Interrupt config  ---------- */
static irqreturn_t nbl_dev_clean_mailbox(int irq __always_unused, void *data)
{
	struct nbl_dev_mgt *dev_mgt = (struct nbl_dev_mgt *)data;

	nbl_dev_clean_mailbox_schedule(dev_mgt);
	return IRQ_HANDLED;
}

static void nbl_dev_init_msix_cnt(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;

	/*
	 * Reserve one MSI-X vector for the mailbox.  Nothing here
	 * allocates or requests it: the start path, still inside probe,
	 * uses this count to allocate the vectors and attach the handler.
	 */
	msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].num = 1;
}

static int nbl_dev_request_mailbox_irq(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;
	struct nbl_common_info *common = dev_mgt->common;
	u16 lvec;
	int irq_num;
	int err;

	if (!msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].num)
		return 0;

	lvec = msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].base_vector_id;
	irq_num = pci_irq_vector(common->pdev, lvec);
	if (irq_num < 0) {
		dev_err(common->dev, "Failed to get mailbox IRQ vector: %d\n",
			irq_num);
		return irq_num;
	}

	snprintf(dev_common->mailbox_name, sizeof(dev_common->mailbox_name),
		 "nbl_mailbox@pci:%s", pci_name(common->pdev));
	err = request_irq(irq_num, nbl_dev_clean_mailbox, 0,
			  dev_common->mailbox_name, dev_mgt);
	if (err)
		return err;

	return 0;
}

static void nbl_dev_free_mailbox_irq(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;
	struct nbl_common_info *common = dev_mgt->common;
	u16 lvec;
	int irq_num;

	if (!msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].num)
		return;

	lvec = msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].base_vector_id;
	irq_num = pci_irq_vector(common->pdev, lvec);
	if (irq_num >= 0)
		free_irq(irq_num, dev_mgt);
}

static int nbl_dev_enable_mailbox_irq(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;
	u16 lvec;
	int ret;

	if (!msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].num)
		return 0;

	lvec = msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].base_vector_id;
	/*
	 * Enable sequence: perform set_mailbox_irq RPC in polling mode first.
	 * Only set NBL_CHAN_IRQ_RDY after RPC succeeds, mirroring disable path.
	 * This avoids waiting for an interrupt which has not been armed yet.
	 */
	ret = disp_ops->set_mailbox_irq(dev_mgt->disp_ops_tbl->priv,
					lvec, true);
	if (ret)
		return ret;
	nbl_chan_set_queue_state(dev_mgt->chan_mgt, NBL_CHAN_IRQ_RDY,
				 NBL_CHAN_TYPE_MAILBOX, true);
	return 0;
}

static int nbl_dev_disable_mailbox_irq(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;
	u16 lvec;

	if (!msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].num)
		return 0;

	lvec = msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].base_vector_id;
	/*
	 * Clear the software READY flag before masking the hardware
	 * interrupt; the order must not be reversed.
	 *
	 * nbl_chan_set_queue_state() wakes every per-slot wait queue on the
	 * transition, and nbl_chan_send_msg() tests the flag ahead of its
	 * timeout branch, so an interrupt-mode sender returns -EIO right
	 * away instead of waiting out NBL_CHAN_ACK_WAIT_TIME (3s) and
	 * reporting a bogus -ETIMEDOUT / "Channel waiting ack failed".
	 * Masking first would leave that sender asleep on an interrupt that
	 * is already masked.
	 *
	 * An ACK that arrives after the wake-up finds a non-WAITING slot
	 * and is dropped by the receive path, so this yields a bounded,
	 * deterministic failure rather than delivery - which is what
	 * teardown needs.  Only nbl_dev_stop() calls it; nbl_dev_start()'s
	 * unwind leaves IRQ_RDY clear and frees the IRQ without coming
	 * here.
	 */
	nbl_chan_set_queue_state(dev_mgt->chan_mgt, NBL_CHAN_IRQ_RDY,
				 NBL_CHAN_TYPE_MAILBOX, false);

	return disp_ops->set_mailbox_irq(dev_mgt->disp_ops_tbl->priv,
					 lvec, false);
}

static int nbl_dev_cfg_msix_map(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;
	bool mask_en = msix_info->serv_info[NBL_MSIX_NET_TYPE].hw_self_mask_en;
	u16 msix_net_num = msix_info->serv_info[NBL_MSIX_NET_TYPE].num;
	u16 msix_not_net_num = 0;
	int err, i;

	msix_info->serv_info[NBL_MSIX_NET_TYPE].base_vector_id = 0;
	/*
	 * Calculate base_vector_id for each MSIX service type.
	 * This relies on NBL_MSIX_TYPE enum being ordered sequentially,
	 * starting from NBL_MSIX_NET_TYPE.
	 */
	for (i = NBL_MSIX_NET_TYPE + 1; i < NBL_MSIX_TYPE_MAX; i++)
		msix_info->serv_info[i].base_vector_id =
			msix_info->serv_info[i - 1].base_vector_id +
			msix_info->serv_info[i - 1].num;

	for (i = 0; i < NBL_MSIX_TYPE_MAX; i++) {
		if (i == NBL_MSIX_NET_TYPE)
			continue;
		msix_not_net_num += msix_info->serv_info[i].num;
	}

	err = disp_ops->cfg_msix_map(dev_mgt->disp_ops_tbl->priv,
				     msix_net_num, msix_not_net_num,
				     mask_en);

	return err;
}

static int nbl_dev_destroy_msix_map(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;

	return disp_ops->destroy_msix_map(dev_mgt->disp_ops_tbl->priv);
}

static int nbl_dev_init_interrupt_scheme(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dev_common *dev_common = dev_mgt->common_dev;
	struct nbl_msix_info *msix_info = &dev_common->msix_info;
	struct nbl_common_info *common = dev_mgt->common;
	struct irq_affinity affd = { 0 };
	int needed = 0;
	int err;
	int i;

	for (i = 0; i < NBL_MSIX_TYPE_MAX; i++)
		needed += msix_info->serv_info[i].num;

	/*
	 * The mailbox vector is the trailing administrative vector;
	 * reserve it via post_vectors so it is excluded from managed
	 * affinity spreading. A managed vector can be shut down when
	 * its last assigned CPU goes offline, which would stall every
	 * mailbox RPC while NBL_CHAN_IRQ_RDY stays set.
	 */
	affd.post_vectors = msix_info->serv_info[NBL_MSIX_MAILBOX_TYPE].num;

	err = pci_alloc_irq_vectors_affinity(common->pdev, needed, needed,
					     PCI_IRQ_MSIX | PCI_IRQ_AFFINITY,
					     &affd);
	if (err < 0) {
		dev_err(common->dev,
			"pci_alloc_irq_vectors failed, err = %d\n", err);
		return err;
	}
	if (err != needed) {
		dev_err(common->dev, "pci_alloc_irq_vectors got %d vecs, need %d\n",
			err, needed);
		return -ENOSPC;
	}
	return 0;
}

/*
 * Release the kernel-side MSI-X vectors here, before the hardware
 * pcompleter map is destroyed.  pci_free_irq_vectors() ends in
 * pci_msix_shutdown(), which masks every descriptor by writing the
 * vector control word in the MSI-X table and then reads mask_base
 * back to flush that write; those MMIO accesses should reach the
 * function while FUNCTION_MSIX_MAP is still valid.  This mirrors
 * nbl_dev_start(), where cfg_msix_map runs before
 * pci_alloc_irq_vectors_affinity(): the opposite order leaves the
 * core poking the MSI-X table after destroy_msix_map() has cleared
 * the valid bit and invalidated the info entries, and how the device
 * reacts to that is hardware-specific.
 *
 * This is not a double free of the devres action.  probe uses
 * pcim_enable_device(), so pci_alloc_irq_vectors() also registers
 * pcim_msi_release, but that only calls pci_free_irq_vectors()
 * again, and pci_disable_msix() returns early once msix_enabled is
 * clear.
 *
 * No handler is registered when this runs.  nbl_dev_stop() frees the
 * mailbox IRQ before calling it, and on the nbl_dev_start() error path
 * every exit that lands on err_destroy_map happens before request_irq()
 * succeeded - including the failure of the request itself - while the
 * only failure after the handler was installed, enable, goes through
 * err_free_irq, which frees it first.
 */
static void nbl_dev_clear_interrupt_scheme(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_common_info *common = dev_mgt->common;

	pci_free_irq_vectors(common->pdev);
}

/* ----------  Channel config  ---------- */
static int nbl_dev_setup_chan_qinfo(struct nbl_dev_mgt *dev_mgt, u8 chan_type)
{
	struct nbl_channel_mgt *chan_mgt = dev_mgt->chan_mgt;
	struct nbl_common_info *common = dev_mgt->common;
	int ret;

	if (!nbl_chan_check_queue_exist(chan_mgt, chan_type))
		return 0;

	/*
	 * common->hw_bus is the control PF's real bus number, captured in
	 * nbl_res_ctrl_dev_pf_info_init() during nbl_res_init_leonis().
	 * nbl_core_init() runs resource init before nbl_dev_init(), so the
	 * value is always initialized when this control-PF-only path runs;
	 * nbl_res_intr_cfg_msix_map() consumes it for cfg_msix_map() the
	 * same way.
	 *
	 * The pass that reclaims this routing is driven by the driver_status
	 * 1 -> 0 transition, so whether it can still be running here is what
	 * common->fw_words_settled records: a probe that had to re-read the
	 * board words saw a reset, which leaves driver_status clear and the
	 * pass with nothing to reclaim, while a probe that inherited both is
	 * the kexec or rebind case that can still race it.  That case waits
	 * one more bounded window right before the write.
	 */
	if (!common->fw_words_settled)
		nbl_hw_sync_fw_cleanup();

	/*
	 * The op programs one routing entry per unmasked PF and reads each
	 * one back.  A mismatch that survives the op's own retries means the
	 * entry did not stick, which would leave the inter-PF mailbox dead
	 * and surface only as RPC timeouts on the sibling PFs.
	 *
	 * If the pass can still be in flight, ask for a deferred probe: the
	 * retry reruns this function once the pass is over, and the rewrite
	 * then sticks.  With no pass in flight the same mismatch is a
	 * programming failure that a retry cannot fix.
	 */
	ret = nbl_chan_cfg_qinfo_map_table(chan_mgt, common->hw_bus,
					   common->devid);
	if (ret == -EIO && !common->fw_words_settled)
		return -EPROBE_DEFER;

	return ret;
}

static int nbl_dev_setup_chan_queue(struct nbl_dev_mgt *dev_mgt, u8 chan_type)
{
	struct nbl_channel_mgt *chan_mgt = dev_mgt->chan_mgt;
	int ret = 0;

	if (nbl_chan_check_queue_exist(chan_mgt, chan_type))
		ret = nbl_chan_setup_queue(chan_mgt, chan_type);

	return ret;
}

static int nbl_dev_remove_chan_queue(struct nbl_dev_mgt *dev_mgt, u8 chan_type)
{
	struct nbl_channel_mgt *chan_mgt = dev_mgt->chan_mgt;
	int ret = 0;

	if (nbl_chan_check_queue_exist(chan_mgt, chan_type))
		ret = nbl_chan_teardown_queue(chan_mgt, chan_type);

	return ret;
}

static void nbl_dev_register_chan_task(struct nbl_dev_mgt *dev_mgt,
				       u8 chan_type, struct work_struct *task)
{
	struct nbl_channel_mgt *chan_mgt = dev_mgt->chan_mgt;

	if (nbl_chan_check_queue_exist(chan_mgt, chan_type))
		nbl_chan_register_chan_task(chan_mgt, chan_type, task);
}

/* ----------  Tasks config  ---------- */
static void nbl_dev_clean_mailbox_task(struct work_struct *work)
{
	struct nbl_dev_common *common_dev =
		container_of(work, struct nbl_dev_common, clean_mbx_task);
	struct nbl_dev_mgt *dev_mgt = common_dev->dev_mgt;
	struct nbl_channel_mgt *chan_mgt = dev_mgt->chan_mgt;

	nbl_chan_clean_queue_subtask(chan_mgt, NBL_CHAN_TYPE_MAILBOX);
}

static void nbl_dev_clean_mailbox_schedule(struct nbl_dev_mgt *dev_mgt)
{
	struct nbl_dev_common *common_dev = dev_mgt->common_dev;
	struct nbl_common_info *common = dev_mgt->common;

	queue_work(common->wq, &common_dev->clean_mbx_task);
}

/* ----------  Dev init process  ---------- */
static int nbl_dev_setup_common_dev(struct nbl_adapter *adapter)
{
	struct nbl_dev_mgt *dev_mgt = adapter->core.dev_mgt;
	struct nbl_dev_common *common_dev;
	int ret;

	common_dev = devm_kzalloc(&adapter->pdev->dev, sizeof(*common_dev),
				  GFP_KERNEL);
	if (!common_dev)
		return -ENOMEM;
	common_dev->dev_mgt = dev_mgt;

	/*
	 * INIT_WORK must precede nbl_dev_register_chan_task() below:
	 * registration publishes the work item to the channel, and the
	 * channel may queue it from its send and receive paths as soon
	 * as setup_queue() completes.
	 */
	INIT_WORK(&common_dev->clean_mbx_task, nbl_dev_clean_mailbox_task);

	ret = nbl_dev_setup_chan_queue(dev_mgt, NBL_CHAN_TYPE_MAILBOX);
	if (ret) {
		/*
		 * Nothing to unwind: chan_info->active is only set on a
		 * successful setup_queue(), so a failed one left no
		 * sender, no registered work item and no mailbox
		 * traffic.  Calling teardown_queue() here would only
		 * take its "channel not active" early exit and emit a
		 * misleading duplicate-teardown warning.  The partially
		 * allocated DMA rings are intentionally kept until devres
		 * releases them at detach (chan_info->dma_allocated
		 * blocks a re-setup).
		 */
		return ret;
	}

	nbl_dev_register_chan_task(dev_mgt, NBL_CHAN_TYPE_MAILBOX,
				   &common_dev->clean_mbx_task);
	/*
	 * VSI/ETH identity is deliberately not fetched here but in the
	 * start path, which owns the device-level state and unwinds a
	 * failure through the same rollback as the rest of start.  Nothing
	 * consumes these ids yet; they are the input to the MSI-X and queue
	 * setup that later work adds.  Responder availability is not what
	 * defers it: nbl_probe_chip_deps() keeps a sibling in -EPROBE_DEFER
	 * until func 0 is bound, and driver_bound() only runs after func 0's
	 * whole probe, this function included, has returned.
	 */
	dev_mgt->common_dev = common_dev;
	nbl_dev_init_msix_cnt(dev_mgt);

	return 0;
}

static void nbl_dev_remove_common_dev(struct nbl_adapter *adapter)
{
	struct nbl_dev_mgt *dev_mgt = adapter->core.dev_mgt;
	struct nbl_dev_common *common_dev = dev_mgt->common_dev;

	if (!common_dev)
		return;
	cancel_work_sync(&common_dev->clean_mbx_task);
	/*
	 * nbl_chan_teardown_queue() never fails: it returns 0 both on the
	 * early exit for a channel that never became active and on the
	 * normal path, which drains every inflight sender before
	 * returning.  There is therefore no partial-failure state that
	 * could leave mailbox DMA in flight and nothing to report here.
	 *
	 * Unregistering the clean task is the channel layer's job too:
	 * teardown_queue() clears clean_task under state_lock and then
	 * cancel_work_sync()es it, after shutdn has blocked new queues.
	 * No explicit unregistration is needed here precisely because
	 * teardown_queue() does that clearing itself.  Passing NULL from
	 * here would not be a no-op either: shutdn is only set inside
	 * teardown_queue(), so nbl_chan_register_chan_task() would still
	 * accept the write - it would just be clearing the same pointer a
	 * second time.
	 */
	nbl_dev_remove_chan_queue(dev_mgt, NBL_CHAN_TYPE_MAILBOX);
}

static int nbl_dev_setup_ctrl_dev(struct nbl_adapter *adapter)
{
	struct nbl_dev_mgt *dev_mgt = adapter->core.dev_mgt;
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;

	return disp_ops->init_module(dev_mgt->disp_ops_tbl->priv);
}

/*
 * Tear down control device: deinit_module sets driver_status=false
 * to notify firmware to clean all per-PF hardware state (including
 * qinfo registers).  The qinfo map programmed in nbl_dev_init() via
 * nbl_dev_setup_chan_qinfo() is not explicitly cleared; firmware
 * handles it on driver_status change.
 *
 * Teardown ordering guarantee: every non-management PF creates a
 * consumer->control PF device link in its probe path, so the driver
 * core always unbinds all siblings before allowing the control PF to
 * be detached (sysfs unbind, driver unregister and hot-unplug alike).
 * nbl_probe_chip_deps() defers a sibling's probe until the control PF
 * has finished probing (DL_DEV_DRIVER_BOUND) and adds the link while
 * the sibling itself is probing, so it starts in
 * DL_STATE_CONSUMER_PROBE and moves to DL_STATE_ACTIVE once the sibling
 * binds - both of which device_links_busy() reports as busy.  That
 * function is deliberately lock-free, so it is the link state, not a
 * lock, that a supplier cannot slip past: it re-reads the supplier's
 * links.status and the new link's status after device_link_add() and
 * defers if the control PF started unbinding in between, so even a
 * sibling's first probe cannot come out of it holding a
 * SUPPLIER_UNBIND link.  A sibling therefore cannot
 * reach its mailbox setup before the control PF is fully probed, nor
 * race this deinit afterwards - the link forces it to be unbound
 * first.  The link is a persistent managed link with
 * DL_FLAG_AUTOPROBE_CONSUMER, so binding the control PF again makes
 * the core re-probe the siblings; without it they would stay unbound
 * until an admin rebound each one by hand.
 *
 * Direct control-PF FLR (which never runs driver teardown) cannot be
 * guarded here.
 */
static void nbl_dev_remove_ctrl_dev(struct nbl_adapter *adapter)
{
	struct nbl_dev_mgt *dev_mgt = adapter->core.dev_mgt;
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;

	disp_ops->deinit_module(dev_mgt->disp_ops_tbl->priv);
}

static struct nbl_dev_mgt *nbl_dev_setup_dev_mgt(struct nbl_common_info *common)
{
	struct nbl_dev_mgt *dev_mgt;

	dev_mgt = devm_kzalloc(common->dev, sizeof(*dev_mgt), GFP_KERNEL);
	if (!dev_mgt)
		return ERR_PTR(-ENOMEM);

	dev_mgt->common = common;
	return dev_mgt;
}

int nbl_dev_init(struct nbl_adapter *adapter)
{
	struct nbl_common_info *common = &adapter->common;
	struct nbl_dispatch_ops_tbl *disp_ops_tbl =
		adapter->intf.dispatch_ops_tbl;
	struct nbl_dev_mgt *dev_mgt;
	int ret;

	dev_mgt = nbl_dev_setup_dev_mgt(common);
	if (IS_ERR(dev_mgt)) {
		ret = PTR_ERR(dev_mgt);
		return ret;
	}

	dev_mgt->disp_ops_tbl = disp_ops_tbl;
	dev_mgt->chan_mgt = adapter->intf.channel_mgt;
	adapter->core.dev_mgt = dev_mgt;
	if (common->has_ctrl) {
		ret = nbl_dev_setup_chan_qinfo(dev_mgt, NBL_CHAN_TYPE_MAILBOX);
		if (ret)
			return ret;
	}
	/*
	 * Chip hardware initialization is completed by firmware at power-up.
	 * Only driver functional table/register config follows here, safe to
	 * access hardware registers before ctrl dev setup.
	 *
	 * The QINFO routing has to be programmed before the mailbox queue is
	 * enabled: nbl_dev_setup_common_dev() sets QUEUE_EN, and a queue that
	 * is live before its routing is in place would drop or misroute
	 * traffic.
	 */
	ret = nbl_dev_setup_common_dev(adapter);
	if (ret)
		return ret;

	if (common->has_ctrl) {
		ret = nbl_dev_setup_ctrl_dev(adapter);
		if (ret)
			goto out_remove_common_dev;
	}

	return 0;

/*
 * A failure after the QINFO routing was programmed leaves those entries
 * in hardware: driver_status never goes 1 -> 0 on these paths, so
 * firmware does not reclaim them.  This is harmless - firmware only
 * routes once driver_status announces the driver, and no sibling PF can
 * bind until this probe succeeds.  The next successful probe overwrites
 * the entries, and a chip reset clears them.
 *
 * That overwrite is also what makes the deferred probe in
 * nbl_dev_setup_chan_qinfo() cheap: its retry reprograms the routing
 * before anything can route through it.
 */
out_remove_common_dev:
	nbl_dev_remove_common_dev(adapter);
	return ret;
}

/*
 * Teardown order: Stop mailbox channel and drain all inflight DMA first,
 * then invoke deinit_module to notify firmware.
 *
 * This intentionally breaks strict init/teardown mirror symmetry due to
 * a hardware constraint: firmware performs asynchronous *per-PF* cleanup
 * (mailbox QINFO routing, qinfo registers and the like) once
 * driver_status=false is set.  It does not revert the chip-wide
 * datapath registers configured by init_module - those stay valid until
 * chip reset (see nbl_hw_deinit_module()).  We must guarantee no ongoing
 * mailbox DMA before deinit_module so firmware cannot reclaim the
 * routing under a live transfer and leave the device DMAing into
 * released memory.
 *
 * Init order: program mailbox QINFO routing (ctrl PF only) ->
 *            create mailbox queue/common_dev -> ctrl dev init_module
 * Teardown order: destroy mailbox queue/common_dev -> ctrl dev deinit_module
 */
void nbl_dev_remove(struct nbl_adapter *adapter)
{
	struct nbl_common_info *common = &adapter->common;

	nbl_dev_remove_common_dev(adapter);
	if (common->has_ctrl)
		nbl_dev_remove_ctrl_dev(adapter);
}

/* ----------  Dev start process  ---------- */
int nbl_dev_start(struct nbl_adapter *adapter)
{
	struct nbl_dev_mgt *dev_mgt = adapter->core.dev_mgt;
	struct nbl_dispatch_ops *disp_ops = dev_mgt->disp_ops_tbl->ops;
	struct nbl_dispatch_mgt *priv = dev_mgt->disp_ops_tbl->priv;
	struct nbl_dev_common *common_dev = dev_mgt->common_dev;
	struct nbl_common_info *common = dev_mgt->common;
	int cleanup_ret;
	int ret;

	/*
	 * Startup RPCs run in polling mode because they reprogram this
	 * function's own mailbox MSI-X routing.  Errors are propagated as
	 * they are, -ETIMEDOUT included: nbl_probe_chip_deps() already held
	 * this PF in -EPROBE_DEFER until function 0 finished its whole
	 * probe, including its own nbl_core_start(), so a timeout here means
	 * the peer is not answering, not that it is not ready yet.
	 */
	ret = nbl_dev_cfg_msix_map(dev_mgt);
	if (ret)
		goto err_destroy_map;

	/* Fetch VSI/ETH identity after cfg_msix_map */
	ret = disp_ops->get_vsi_id(priv, NBL_VSI_DATA, &common->vsi_id);
	if (ret)
		goto err_destroy_map;
	ret = disp_ops->get_eth_id(priv, common->vsi_id, &common->eth_num,
				   &common->eth_id, &common->logic_eth_id);
	if (ret)
		goto err_destroy_map;

	ret = nbl_dev_init_interrupt_scheme(dev_mgt);
	if (ret)
		goto err_destroy_map;

	ret = nbl_dev_request_mailbox_irq(dev_mgt);
	if (ret)
		goto err_destroy_map;

	ret = nbl_dev_enable_mailbox_irq(dev_mgt);
	if (ret)
		goto err_free_irq;

	return 0;

err_free_irq:
	/*
	 * nbl_dev_enable_mailbox_irq() only fails before it sets
	 * NBL_CHAN_IRQ_RDY, so there is no interrupt-mode sender to release
	 * and no software state to revoke.  Any peer-side routing the failed
	 * RPC did install is disabled by the destroy below, which runs
	 * whatever way the enable failed.
	 */
	nbl_dev_free_mailbox_irq(dev_mgt);
err_destroy_map:
	/*
	 * Ask the peer to drop this function's MSI-X map even when the
	 * configure RPC failed: -ETIMEDOUT only means the ACK never arrived,
	 * while the responder runs to completion before ACKing.  The destroy
	 * is best-effort and never frees the coherent table, so a failed
	 * rollback strands host-side resources of the control PF, not memory
	 * the device still fetches.
	 *
	 * Kernel vectors go first: the PCI core's MSI-X shutdown writes the
	 * MSI-X table and reads it back, and those accesses should land
	 * while this function's pcompleter entry is still valid.
	 * NBL_CHAN_IRQ_RDY is never set on a rollback path, so a
	 * non-control PF does all of this in polling mode;
	 * pci_clear_master() has not run yet and is not needed here, since
	 * nothing is freed.
	 */
	nbl_dev_clear_interrupt_scheme(dev_mgt);
	cleanup_ret = nbl_dev_destroy_msix_map(dev_mgt);
	if (cleanup_ret)
		dev_err(dev_mgt->common->dev,
			"rollback: destroy MSI-X map failed: %d\n",
			cleanup_ret);

	cancel_work_sync(&common_dev->clean_mbx_task);
	return ret;
}

void nbl_dev_stop(struct nbl_adapter *adapter)
{
	struct nbl_dev_mgt *dev_mgt = adapter->core.dev_mgt;
	struct nbl_dev_common *common_dev = dev_mgt->common_dev;
	int ret;

	ret = nbl_dev_disable_mailbox_irq(dev_mgt);
	if (ret)
		dev_err(dev_mgt->common->dev,
			"Failed to disable mailbox IRQ: %d\n", ret);
	nbl_dev_free_mailbox_irq(dev_mgt);

	/*
	 * Release the kernel vectors before destroying the hardware map:
	 * pci_msix_shutdown() writes the MSI-X table and reads it back, and
	 * those accesses should land while the pcompleter entry is still
	 * valid (see nbl_dev_clear_interrupt_scheme).
	 */
	nbl_dev_clear_interrupt_scheme(dev_mgt);

	/*
	 * Destroy the hardware MSI-X map: masks all device vectors and
	 * clears the pcompleter entry.
	 *
	 * Best-effort.  On failure the control PF still owns this function's
	 * resources and collects them on the function's next configuration
	 * or in nbl_intr_mgt_stop() when the control PF is removed.  The
	 * coherent table is not freed here at all: it is kept for the
	 * function's lifetime, which is also why nbl_remove() may clear bus
	 * mastering after this function returns.
	 */
	ret = nbl_dev_destroy_msix_map(dev_mgt);
	if (ret)
		dev_err(dev_mgt->common->dev,
			"Failed to destroy MSI-X map: %d\n", ret);

	/*
	 * destroy_msix_map() sends ack-requested messages which may
	 * requeue clean_mbx_task via polling send path.  Drain work
	 * after the operation.
	 */
	cancel_work_sync(&common_dev->clean_mbx_task);
}
