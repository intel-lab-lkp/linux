// SPDX-License-Identifier: GPL-2.0+
/*
 * Axiado AX3000/AX3005 USB Device Controller driver.
 *
 * Copyright (c) 2019 Corigine Inc.
 * Copyright (c) 2021-2026 Axiado Corporation.
 */
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/reset.h>
#include <linux/slab.h>

#include "crg-udc.h"
#include "crg-udc-trace.h"

enum crg_reset_poll {
	CRG_POLL_SLEEPABLE,
	CRG_POLL_ATOMIC,
};

static int crg_gadget_irq_init(struct platform_device *pdev,
			       struct crg_gadget_dev *crg_udc);
static void crg_udc_phy_exit(void *data);
static void crg_udc_recovery_work(struct work_struct *work);
static int crg_udc_reset(struct crg_gadget_dev *crg_udc, unsigned long *flags,
			 enum crg_reset_poll poll);
static int crg_udc_recover_ctx(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags, enum crg_reset_poll poll);
static int crg_udc_recover_endpoints_ctx(struct crg_gadget_dev *crg_udc,
					 unsigned long *flags,
					 enum crg_reset_poll poll);
static int crg_udc_finish_gadget_stop(struct crg_gadget_dev *crg_udc);
static void crg_udc_reset_queues(struct crg_gadget_dev *crg_udc);
static int crg_udc_reset_data_struct(struct crg_gadget_dev *crg_udc);

static int crg_udc_alloc_ep_rings(struct crg_gadget_dev *crg_udc)
{
	int i;

	/*
	 * Preallocate two disjoint rings per endpoint. Endpoint enable and
	 * controller recovery can run in atomic context.
	 */
	for (i = 0; i < CRG_NUM_EP_CX; i++) {
		struct crg_buffer_info *ring = &crg_udc->udc_ep[i].tran_ring_alloc;
		size_t len = (i ? CRG_UDC_BULK_EP_TD_RING_SIZE :
			      CRG_UDC_CONTROL_EP_TD_RING_SIZE) *
			     sizeof(struct crg_transfer_trb);

		if (i == 1)
			continue;

		ring->cpu_addr = dma_alloc_coherent(crg_udc->dev, 2 * len,
						    &ring->dma_addr, GFP_KERNEL);
		if (!ring->cpu_addr)
			return -ENOMEM;
		ring->len = 2 * len;
	}

	return 0;
}

static void crg_udc_select_transfer_rings(struct crg_gadget_dev *crg_udc)
{
	int i;

	/*
	 * Transfer events identify TRBs by DMA address. After confirmed
	 * quiescence, use the other bank for the next session so a completion
	 * for the previous bank cannot match a new request. Keep the selected
	 * bank if a rebuild failed before RUN was set. Reusing a bank from
	 * older sessions relies on the halt/reset and event-ring clear.
	 */
	if (crg_udc->transfer_rings_live) {
		crg_udc->transfer_ring_bank = !crg_udc->transfer_ring_bank;
		crg_udc->transfer_rings_live = false;
	}

	for (i = 0; i < CRG_NUM_EP_CX; i++) {
		struct crg_udc_ep *ep = &crg_udc->udc_ep[i];
		struct crg_buffer_info *alloc = &ep->tran_ring_alloc;
		u32 len = alloc->len / 2;
		u32 offset = crg_udc->transfer_ring_bank ? len : 0;
		void *addr;

		if (!alloc->cpu_addr)
			continue;

		addr = (u8 *)alloc->cpu_addr + offset;
		if (ep->tran_ring_info.cpu_addr == addr)
			continue;

		ep->tran_ring_info.cpu_addr = addr;
		ep->tran_ring_info.dma_addr = alloc->dma_addr + offset;
		ep->tran_ring_info.len = len;
		ep->first_trb = NULL;
		ep->last_trb = NULL;
		ep->enq_pt = NULL;
		ep->deq_pt = NULL;
	}
}

static void crg_udc_gadget_release(struct device *dev)
{
	struct crg_gadget_dev *crg_udc;

	crg_udc = container_of(dev, struct crg_gadget_dev, gadget.dev);
	kfree(crg_udc);
}

static int crg_udc_wait_command(struct crg_gadget_dev *crg_udc,
				unsigned int timeout_us)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 status, ctrl;

	if (readl_poll_timeout_atomic(&uccr->cmd_control, ctrl,
				      !(ctrl & CRG_U3DC_CMD_CTRL_ACTIVE),
				      1, timeout_us)) {
		dev_dbg(crg_udc->dev, "command timed out\n");
		return -ETIMEDOUT;
	}

	status = FIELD_GET(CRG_U3DC_CMD_CTRL_STATUS_MASK, ctrl);
	if (status) {
		dev_dbg(crg_udc->dev, "command failed with status %u\n", status);
		return -EIO;
	}

	return 0;
}

/* Called with udc_lock held after asserting RUN for a staged INIT_EP0. */
int crg_udc_finish_staged_ep0(struct crg_gadget_dev *crg_udc)
{
	int ret;

	ret = crg_udc_wait_command(crg_udc, 10000);
	if (!ret)
		crg_udc->init_ep0_pending = false;
	return ret;
}

int crg_udc_issue_command(struct crg_gadget_dev *crg_udc,
			  enum crg_cmd_type type, u32 param0, u32 param1)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 tmp;
	bool running;

	running = !!(readl(&uccr->control) & CRG_U3DC_CTRL_RUN);
	/* Only INIT_EP0 may be staged while the controller is stopped. */
	if (!running && type != CRG_CMD_INIT_EP0)
		return -ESHUTDOWN;
	if (crg_udc->init_ep0_pending)
		return -EBUSY;

	/*
	 * A previous command may still be active after a timeout. Wait for it
	 * before reusing the command registers while RUN is set.
	 */
	tmp = readl(&uccr->cmd_control);
	if (tmp & CRG_U3DC_CMD_CTRL_ACTIVE) {
		if (!running)
			return -EBUSY;
		if (readl_poll_timeout_atomic(&uccr->cmd_control, tmp,
					      !(tmp & CRG_U3DC_CMD_CTRL_ACTIVE),
					      1, 10000))
			return -ETIMEDOUT;
	}
	/* Ensure that everything is written before issuing new command */
	dma_wmb();

	writel(param0, &uccr->cmd_param0);
	writel(param1, &uccr->cmd_param1);

	tmp = CRG_U3DC_CMD_CTRL_ACTIVE |
	      FIELD_PREP(CRG_U3DC_CMD_CTRL_TYPE_MASK, type);
	writel(tmp, &uccr->cmd_control);

	if (!running) {
		crg_udc->init_ep0_pending = true;
		return 0;
	}

	return crg_udc_wait_command(crg_udc, 1000);
}

static void crg_udc_clk_disable(void *data)
{
	clk_disable_unprepare(data);
}

/*
 * Stop the controller and wait for pending event writes before resetting it.
 * Corigine USB 3.1 DRD v1.5, sections 8.3.3 and 8.3.4: Controller Halted
 * requires Controller Idle, at which point queued events have reached the
 * event ring. Discard those events when rebuilding the ring after reset.
 */
static int crg_udc_soft_reset(struct crg_gadget_dev *crg_udc, enum crg_reset_poll poll)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 ctrl, val;
	int ret;

	ctrl = readl(&uccr->control);
	ctrl &= ~(CRG_U3DC_CTRL_RUN | CRG_U3DC_CTRL_INT_EN |
		  CRG_U3DC_CTRL_SYSERR_EN | CRG_U3DC_CTRL_SWRST);
	writel(ctrl, &uccr->control);

	if (poll == CRG_POLL_ATOMIC)
		ret = readl_poll_timeout_atomic(&uccr->status, val,
					       val & CRG_U3DC_STATUS_DEV_CTRL_HALT,
					       10, 10000);
	else
		ret = readl_poll_timeout(&uccr->status, val,
					val & CRG_U3DC_STATUS_DEV_CTRL_HALT,
					10, 10000);
	if (ret) {
		dev_err(crg_udc->dev, "controller halt timed out before reset\n");
		return ret;
	}

	writel(ctrl | CRG_U3DC_CTRL_SWRST, &uccr->control);
	if (poll == CRG_POLL_ATOMIC)
		ret = readl_poll_timeout_atomic(&uccr->control, val,
					       !(val & CRG_U3DC_CTRL_SWRST), 10, 10000);
	else
		ret = readl_poll_timeout(&uccr->control, val,
					!(val & CRG_U3DC_CTRL_SWRST), 10, 10000);
	if (ret)
		dev_err(crg_udc->dev, "software reset timed out\n");
	else
		crg_udc->init_ep0_pending = false;

	return ret;
}

/*
 * Stop bus-master DMA with new submissions blocked. This can sleep.
 * An asserted SoC reset is a fallback when halting or SWRST times out.
 */
static int crg_udc_quiesce_hw(struct crg_gadget_dev *crg_udc)
{
	int ret;

	if (crg_udc->hw_reset_asserted || !crg_udc->hw_dma_armed)
		return 0;
	if (!crg_udc->uccr)
		return -ENODEV;

	ret = crg_udc_soft_reset(crg_udc, CRG_POLL_SLEEPABLE);
	if (!ret) {
		WRITE_ONCE(crg_udc->hw_dma_armed, false);
		return 0;
	}

	if (!crg_udc->rst)
		return ret;

	ret = reset_control_assert(crg_udc->rst);
	if (!ret) {
		crg_udc->hw_reset_asserted = true;
		WRITE_ONCE(crg_udc->hw_dma_armed, false);
		crg_udc->init_ep0_pending = false;
	}

	return ret;
}

/* Called with irq_lock held; preserve non-IRQ CONTROL bits. */
static void crg_udc_write_irq_mask(struct crg_gadget_dev *crg_udc, u32 mask)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 ctrl;

	ctrl = readl(&uccr->control);
	ctrl = (ctrl & ~CRG_U3DC_CTRL_IRQ_MASK) | mask;
	writel(ctrl, &uccr->control);
	readl(&uccr->control);
}

/*
 * The caller holds udc_lock. The hard IRQ only reads registers while an
 * interrupt source is enabled. Mask both sources and flush the write before
 * allowing software reset or a sleeping reset-control operation.
 */
u32 crg_udc_set_irq_mask(struct crg_gadget_dev *crg_udc, u32 mask)
{
	unsigned long flags;
	u32 old_mask;

	/* A recovery path can try to restore IRQs while unbind is starting. */
	if (!crg_udc->async_callbacks)
		mask = 0;

	raw_spin_lock_irqsave(&crg_udc->irq_lock, flags);
	old_mask = crg_udc->irq_mask;
	if (old_mask != mask) {
		/* The thread owns the temporary hardware mask. */
		if (!crg_udc->irq_thread_active)
			crg_udc_write_irq_mask(crg_udc, mask);
		crg_udc->irq_mask = mask;
	}
	raw_spin_unlock_irqrestore(&crg_udc->irq_lock, flags);

	return old_mask;
}

/* Stop the IRQ and other scheduling paths before draining these workers. */
static void crg_udc_cancel_work(struct crg_gadget_dev *crg_udc)
{
	cancel_delayed_work_sync(&crg_udc->port_retry_work);
	cancel_work_sync(&crg_udc->recovery_work);
	cancel_work_sync(&crg_udc->udc_reset_work);
}

static void crg_udc_free_resources(struct crg_gadget_dev *crg_udc)
{
	unsigned long flags;
	int i, ret;

	/* Prevent new IRQ work before synchronizing and disabling workers. */
	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc->shutting_down = true;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	if (crg_udc->irq >= 0)
		synchronize_irq(crg_udc->irq);
	disable_delayed_work_sync(&crg_udc->port_retry_work);
	disable_work_sync(&crg_udc->recovery_work);
	disable_work_sync(&crg_udc->udc_reset_work);
	if (crg_udc->irq >= 0) {
		devm_free_irq(crg_udc->dev, crg_udc->irq, crg_udc);
		crg_udc->irq = -1;
		crg_udc->gadget.irq = 0;
	}

	if (crg_udc->status_req) {
		kfree(crg_udc->status_req->usb_req.buf);
		crg_udc_free_request(&crg_udc->udc_ep[0].usb_ep,
				     &crg_udc->status_req->usb_req);
		crg_udc->status_req = NULL;
	}

	ret = crg_udc_quiesce_hw(crg_udc);
	if (ret) {
		crg_udc->dma_quiesce_failed = true;
		/*
		 * Retain potentially live DMA mappings and coherent allocations.
		 * A platform with detachable DMA translations must isolate the
		 * master independently before tearing down its DMA domain.
		 */
		dev_crit(crg_udc->dev,
			 "DMA stop failed (%d); retaining allocations, platform isolation required\n",
			 ret);
		return;
	}
	crg_udc->dma_quiesce_failed = false;
	crg_udc_release_quarantine(crg_udc);

	for (i = 0; i < CRG_RING_NUM; i++) {
		struct crg_udc_event *udc_event = &crg_udc->udc_event[i];

		if (udc_event->event_ring.cpu_addr) {
			crg_udc_put_buffer(crg_udc->dev, &udc_event->event_ring);
			udc_event->evt_dq_pt = NULL;
		}
		if (udc_event->erst.cpu_addr)
			crg_udc_put_buffer(crg_udc->dev, &udc_event->erst);
	}

	if (crg_udc->ep_cx.cpu_addr)
		crg_udc_put_buffer(crg_udc->dev, &crg_udc->ep_cx);

	for (i = 0; i < CRG_NUM_EP_CX; i++) {
		struct crg_udc_ep *udc_ep = &crg_udc->udc_ep[i];
		struct crg_buffer_info *alloc = &udc_ep->tran_ring_alloc;

		if (alloc->cpu_addr) {
			dma_free_coherent(crg_udc->dev, alloc->len,
					  alloc->cpu_addr, alloc->dma_addr);
			*alloc = (struct crg_buffer_info){};
			udc_ep->tran_ring_info.cpu_addr = NULL;
			udc_ep->tran_ring_info.dma_addr = DMA_MAPPING_ERROR;
			udc_ep->tran_ring_info.len = 0;
			udc_ep->first_trb = NULL;
			udc_ep->last_trb = NULL;
			udc_ep->enq_pt = NULL;
			udc_ep->deq_pt = NULL;
		}
	}
}

static int crg_udc_init_hw(struct crg_gadget_dev *crg_udc)
{
	struct device *dev = crg_udc->dev;
	struct reset_control *rst;
	int ret;

	crg_udc->clk = devm_clk_get_optional(dev, NULL);
	if (IS_ERR(crg_udc->clk))
		return dev_err_probe(dev, PTR_ERR(crg_udc->clk),
				     "failed to get clock\n");

	ret = clk_prepare_enable(crg_udc->clk);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable clock\n");

	ret = devm_add_action_or_reset(dev, crg_udc_clk_disable, crg_udc->clk);
	if (ret)
		return ret;

	rst = devm_reset_control_get_optional_exclusive_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "failed to get reset\n");
	crg_udc->rst = rst;

	crg_udc->phy = devm_phy_optional_get(dev, NULL);
	if (IS_ERR(crg_udc->phy))
		return dev_err_probe(dev, PTR_ERR(crg_udc->phy),
				     "failed to get phy\n");

	ret = phy_init(crg_udc->phy);
	if (ret)
		return dev_err_probe(dev, ret, "failed to init phy\n");

	ret = phy_power_on(crg_udc->phy);
	if (ret) {
		phy_exit(crg_udc->phy);
		return dev_err_probe(dev, ret, "failed to power on phy\n");
	}

	return devm_add_action_or_reset(dev, crg_udc_phy_exit, crg_udc->phy);
}

static void crg_udc_phy_exit(void *data)
{
	struct phy *phy = data;

	phy_power_off(phy);
	phy_exit(phy);
}

static int crg_udc_probe(struct platform_device *pdev)
{
	unsigned long flags = 0;
	int ret;
	int i;
	struct crg_gadget_dev *crg_udc;
	const struct crg_udc_priv *priv;

	priv = device_get_match_data(&pdev->dev);
	if (!priv)
		return -ENODEV;

	crg_udc = kzalloc_obj(*crg_udc, GFP_KERNEL);
	if (!crg_udc)
		return -ENOMEM;
	usb_initialize_gadget(&pdev->dev, &crg_udc->gadget,
			      crg_udc_gadget_release);

	crg_udc->dev = &pdev->dev;
	crg_udc->irq = -1;
	/* Probe errors can call free_resources() before hardware init. */
	spin_lock_init(&crg_udc->udc_lock);
	raw_spin_lock_init(&crg_udc->irq_lock);
	init_waitqueue_head(&crg_udc->teardown_wait);
	INIT_LIST_HEAD(&crg_udc->dma_quarantine);
	INIT_WORK(&crg_udc->udc_reset_work, crg_udc_reset_work);
	INIT_WORK(&crg_udc->recovery_work, crg_udc_recovery_work);
	INIT_DELAYED_WORK(&crg_udc->port_retry_work, crg_udc_port_retry_work);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(&pdev->dev, "no usable DMA mask\n");
			goto err_free_resources;
		}
	}

	ret = crg_udc_init_hw(crg_udc);
	if (ret)
		goto err_free_resources;

	crg_udc->ep0_desc.bLength = USB_DT_ENDPOINT_SIZE;
	crg_udc->ep0_desc.bDescriptorType = USB_DT_ENDPOINT;
	crg_udc->ep0_desc.bEndpointAddress = 0;
	crg_udc->ep0_desc.bmAttributes = USB_ENDPOINT_XFER_CONTROL;
	crg_udc->ep0_desc.wMaxPacketSize = cpu_to_le16(64);

	crg_udc->u12_forbidden = priv->quirks & CRG_QUIRK_DIS_U1U2_ENTRY;
	crg_udc->u12_initiate_forbidden = priv->quirks &
					  CRG_QUIRK_DIS_U1U2_INITIATION;
	crg_udc->reinit_ep0_on_bus_reset = priv->quirks &
					   CRG_QUIRK_REINIT_EP0_ON_RESET;

	platform_set_drvdata(pdev, crg_udc);

	crg_udc->gadget.ops = &crg_gadget_ops;
	crg_udc->gadget.ep0 = &crg_udc->udc_ep[0].usb_ep;
	INIT_LIST_HEAD(&crg_udc->gadget.ep_list);
	/*
	 * The controller supports up to SuperSpeed. Honour the standard
	 * "maximum-speed" property to cap it; default to the hardware
	 * maximum when the property is absent.
	 */
	crg_udc->gadget.max_speed = usb_get_maximum_speed(&pdev->dev);
	/* Hardware only supports Full-, High-, and SuperSpeed. */
	switch (crg_udc->gadget.max_speed) {
	case USB_SPEED_FULL:
	case USB_SPEED_HIGH:
	case USB_SPEED_SUPER:
		break;
	case USB_SPEED_LOW:
		crg_udc->gadget.max_speed = USB_SPEED_FULL;
		break;
	default:
		crg_udc->gadget.max_speed = USB_SPEED_SUPER;
		break;
	}
	crg_udc->max_speed = crg_udc->gadget.max_speed;
	crg_udc->gadget.speed = USB_SPEED_UNKNOWN;
	crg_udc->gadget.name = KBUILD_MODNAME;
	/*
	 * The gadget API does not distinguish ordinary SG from pre-mapped
	 * DMA-BUF SG. Do not advertise SG while requests need CPU copies
	 * into private DMA buffers.
	 */
	crg_udc->gadget.sg_supported = false;
	crg_udc->gadget.wakeup_capable = true;
	crg_udc->connected = 0;
	crg_udc->dev_addr = 0;

	crg_udc->mmio_virt_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(crg_udc->mmio_virt_base)) {
		ret = dev_err_probe(&pdev->dev,
				    PTR_ERR(crg_udc->mmio_virt_base),
				    "failed to map registers\n");
		goto err_put_gadget;
	}

	/* set controller device role */
	writel((readl(crg_udc->mmio_virt_base + CRG_UDC_MODE_REG) |
		CRG_UDC_ROLE_DEVICE),
	       crg_udc->mmio_virt_base + CRG_UDC_MODE_REG);
	for (i = 0; i < CRG_RING_NUM; i++) {
		crg_udc->uicr[i] = crg_udc->mmio_virt_base + CRG_UICR_OFFSET +
				   i * CRG_UICR_STRIDE;
	}
	crg_udc->uccr = crg_udc->mmio_virt_base + CRG_UCCR_OFFSET;

	/* Initialize endpoint objects before reset, DMA setup or any IRQ. */
	crg_udc_init_ep_info(crg_udc);

	ret = crg_udc_alloc_ep_rings(crg_udc);
	if (ret)
		goto err_free_resources;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	ret = crg_udc_reset(crg_udc, &flags, CRG_POLL_SLEEPABLE);
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	if (ret)
		goto err_free_resources;

	crg_udc_clear_portpm(crg_udc);

	ret = crg_udc_reset_data_struct(crg_udc);
	if (ret) {
		dev_err(crg_udc->dev, "crg_udc_reset_data_struct error\n");
		goto err_free_resources;
	}

	ret = crg_udc_init_ep0(crg_udc);
	if (ret)
		goto err_free_resources;

	crg_udc->udc_ep[0].desc = &crg_udc->ep0_desc;
	/* Release the reset gate only after EP0 and all event rings exist. */
	crg_udc->resetting = false;

	ret = crg_gadget_irq_init(pdev, crg_udc);
	if (ret)
		goto err_free_resources;

	ret = usb_add_gadget(&crg_udc->gadget);
	if (ret)
		goto err_free_resources;

	return 0;

err_free_resources:
	crg_udc_free_resources(crg_udc);
err_put_gadget:
	platform_set_drvdata(pdev, NULL);
	usb_put_gadget(&crg_udc->gadget);
	return ret;
}

static void crg_udc_remove(struct platform_device *pdev)
{
	struct crg_gadget_dev *crg_udc = platform_get_drvdata(pdev);
	unsigned long flags;
	u32 tmp;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc->shutting_down = true;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	/* The gadget core calls pullup(0) before the disconnect callback. */
	usb_del_gadget(&crg_udc->gadget);
	crg_udc_free_resources(crg_udc);

	/* Do not access registers while the external reset is asserted. */
	if (!crg_udc->hw_reset_asserted && !crg_udc->dma_quiesce_failed) {
		tmp = readl(crg_udc->mmio_virt_base + CRG_UDC_MODE_REG) & ~0x1;
		writel(tmp, crg_udc->mmio_virt_base + CRG_UDC_MODE_REG);
	}

	platform_set_drvdata(pdev, NULL);
	usb_put_gadget(&crg_udc->gadget);
}

static void crg_udc_shutdown(struct platform_device *pdev)
{
	struct crg_gadget_dev *crg_udc = platform_get_drvdata(pdev);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc->pullup_on = false;
	crg_udc->shutting_down = true;
	crg_udc->resetting = true;
	crg_udc->device_state = USB_STATE_ATTACHED;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	if (crg_udc->irq >= 0)
		synchronize_irq(crg_udc->irq);
	crg_udc_cancel_work(crg_udc);

	/* Reset and gadget stop may own the registers across a lock drop. */
	spin_lock_irq(&crg_udc->udc_lock);
	wait_event_lock_irq(crg_udc->teardown_wait,
			    !crg_udc->controller_recovering &&
			    !crg_udc->gadget_stop_active &&
			    !crg_udc->gadget_callbacks_active && !crg_udc->queueing,
			    crg_udc->udc_lock);
	crg_udc_recovery_begin(crg_udc);
	if (!crg_udc->hw_reset_asserted)
		crg_udc_set_vbus_detect(crg_udc, false);
	spin_unlock_irq(&crg_udc->udc_lock);

	ret = crg_udc_quiesce_hw(crg_udc);
	if (ret)
		dev_crit(crg_udc->dev, "cannot stop DMA during shutdown: %d\n", ret);

	spin_lock_irq(&crg_udc->udc_lock);
	crg_udc->dma_quiesce_failed = !!ret;
	if (!ret)
		crg_udc_release_quarantine(crg_udc);
	/* Return queued requests even if DMA buffers must be quarantined. */
	crg_udc_reset_queues(crg_udc);
	wait_event_lock_irq(crg_udc->teardown_wait,
			    !crg_udc->gadget_callbacks_active, crg_udc->udc_lock);
	crg_udc_recovery_end(crg_udc);
	spin_unlock_irq(&crg_udc->udc_lock);
}

static int crg_udc_suspend(struct device *dev)
{
	struct crg_gadget_dev *crg_udc = dev_get_drvdata(dev);
	unsigned long flags;
	bool notify_disconnect;
	int ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (crg_udc->gadget_stop_active ||
	    crg_udc->controller_recovering || crg_udc->shutting_down ||
	    crg_udc->external_reset_pending ||
	    crg_udc->endpoint_recovery_pending ||
	    (crg_udc->hw_reset_asserted && !crg_udc->gadget_stopping)) {
		ret = -EBUSY;
		goto unlock;
	}
	if (crg_udc->gadget_stopping) {
		ret = (crg_udc->hw_dma_armed ||
		       crg_udc->dma_quiesce_failed ||
		       crg_udc->gadget_callbacks_active ||
		       crg_udc->queueing) ? -EBUSY : 0;
		if (!ret)
			crg_udc->suspended = true;
		goto unlock;
	}

	crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc->suspend_recovery_result = -EINPROGRESS;
	crg_udc->suspended = true;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	if (crg_udc->irq >= 0)
		synchronize_irq(crg_udc->irq);
	crg_udc_cancel_work(crg_udc);

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	wait_event_lock_irq(crg_udc->teardown_wait,
			    !crg_udc->controller_recovering &&
			    !crg_udc->gadget_callbacks_active && !crg_udc->queueing,
			    crg_udc->udc_lock);
	if (crg_udc->gadget_stopping || crg_udc->shutting_down) {
		ret = -EBUSY;
		goto failed;
	}

	/*
	 * Return requests before disconnect callbacks can free them. Keep
	 * usb_ep.enabled visible until the function drivers disable their
	 * endpoints. A failed halt leaves DMA mappings in quarantine.
	 */
	notify_disconnect = crg_udc->connected || crg_udc->bus_reset_pending ||
			    crg_udc->disconnect_pending;
	crg_udc->connected = false;
	crg_udc->bus_reset_pending = false;
	crg_udc->disconnect_pending = false;
	/* Use completed recovery or leave a pending reset to the worker. */
	ret = crg_udc->suspend_recovery_result;
	if (ret == -EINPROGRESS || (ret && !crg_udc->external_reset_pending))
		ret = crg_udc_recover_ctx(crg_udc, &flags, CRG_POLL_SLEEPABLE);
	/* Endpoint disable can start a giveback while reset drops udc_lock. */
	wait_event_lock_irq(crg_udc->teardown_wait,
			    !crg_udc->gadget_callbacks_active, crg_udc->udc_lock);
	/* Recovery may have invalidated a session while we waited. */
	notify_disconnect |= crg_udc->disconnect_pending;
	crg_udc->disconnect_pending = false;
	if (notify_disconnect && !crg_udc->gadget_stopping &&
	    !crg_udc->shutting_down)
		crg_udc_notify_disconnect(crg_udc, &flags);

	/* Disconnect drops udc_lock and may race with gadget teardown. */
	if (crg_udc->gadget_stopping || crg_udc->shutting_down) {
		ret = ret ?: -EBUSY;
		goto failed;
	}
	crg_udc->gadget.speed = USB_SPEED_UNKNOWN;
	if (ret) {
		dev_err(crg_udc->dev, "suspend controller reset failed: %d\n", ret);
		goto failed;
	}
	goto unlock;

failed:
	crg_udc->suspended = false;
	crg_udc_kick_reset_work(crg_udc);
unlock:
	if (!ret)
		crg_udc->suspend_complete = true;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

static int crg_udc_resume(struct device *dev)
{
	struct crg_gadget_dev *crg_udc = dev_get_drvdata(dev);
	void __iomem *mode = crg_udc->mmio_virt_base + CRG_UDC_MODE_REG;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!crg_udc->suspend_complete)
		goto unlock;

	/* A concurrent stop must wait for recovery, not skip it. */
	crg_udc->suspend_complete = false;
	if (crg_udc->shutting_down || crg_udc->controller_recovering) {
		ret = -ESHUTDOWN;
		goto out;
	}

	/* A gadget stopped while suspended deferred its hardware cleanup. */
	if (crg_udc->gadget_stopping) {
		if (crg_udc->hw_dma_armed) {
			if (!crg_udc->hw_reset_asserted)
				writel(readl(mode) | CRG_UDC_ROLE_DEVICE, mode);
			ret = crg_udc_finish_gadget_stop(crg_udc);
		}
		goto out;
	}

	/*
	 * System sleep (including hibernation) may have lost the event
	 * ring, device context and staged INIT_EP0 registers. Restore
	 * device mode and rebuild before allowing RUN or new submissions.
	 * Keep suspended set across the sleepable reset and its lock drop.
	 */
	if (crg_udc->hw_reset_asserted) {
		ret = -ESHUTDOWN;
		goto out;
	}
	writel(readl(mode) | CRG_UDC_ROLE_DEVICE, mode);
	ret = crg_udc_recover_ctx(crg_udc, &flags, CRG_POLL_SLEEPABLE);
	if (ret)
		goto out;

	crg_udc_set_vbus_detect(crg_udc, !!crg_udc->gadget_driver);
out:
	crg_udc->suspended = false;
	if (!ret && !crg_udc->gadget_stopping && !crg_udc->shutting_down &&
	    crg_udc->gadget_driver && crg_udc->pullup_on)
		ret = crg_udc_set_pullup(crg_udc, true);
	crg_udc_kick_reset_work(crg_udc);
unlock:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

/* Program the speed limit while the controller is stopped. */
int crg_udc_program_speed(struct crg_gadget_dev *crg_udc)
{
	u32 cfg, speed;

	switch (crg_udc->max_speed) {
	case USB_SPEED_FULL:
		speed = CRG_U3DC_CFG0_MAXSPEED_FS;
		break;
	case USB_SPEED_HIGH:
		speed = CRG_U3DC_CFG0_MAXSPEED_HS;
		break;
	case USB_SPEED_SUPER:
		speed = CRG_U3DC_CFG0_MAXSPEED_SS;
		break;
	default:
		return -EINVAL;
	}

	cfg = readl(&crg_udc->uccr->config0);
	cfg &= ~CRG_U3DC_CFG0_MAXSPEED_MASK;
	cfg |= FIELD_PREP(CRG_U3DC_CFG0_MAXSPEED_MASK, speed);
	writel(cfg, &crg_udc->uccr->config0);

	return 0;
}

static int crg_udc_reset_data_struct(struct crg_gadget_dev *crg_udc)
{
	int i;
	int ret;
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 val;

	crg_udc->ep0_state = EP0_STATE_IDLE;

	val = readl(&uccr->control);
	val &= (~(CRG_U3DC_CTRL_INT_EN | CRG_U3DC_CTRL_RUN));
	writel(val, &uccr->control);

	ret = crg_udc_program_speed(crg_udc);
	if (ret)
		return ret;

	crg_udc_select_transfer_rings(crg_udc);

	for (i = 0; i < CRG_RING_NUM; i++) {
		ret = crg_udc_init_event_ring(crg_udc, i);
		if (ret)
			return ret;
	}

	ret = crg_udc_init_device_context(crg_udc);
	if (ret)
		return ret;

	if (!crg_udc->status_req) {
		struct usb_request *req;

		req = crg_udc_alloc_request(&crg_udc->udc_ep[0].usb_ep,
					    GFP_ATOMIC);
		if (!req)
			return -ENOMEM;

		crg_udc->status_req =
			container_of(req, struct crg_udc_request, usb_req);
	}

	/* other hw ops */
	return 0;
}

/*
 * An interrupter with IMAN.IP and IMAN.IE set can hold the interrupt line
 * while STATUS.EINT reads back clear. Called with irq_lock held from the
 * hard IRQ and with udc_lock held from the IRQ thread. The caller supplies
 * the effective enable mask: hardware in the primary handler, desired
 * sources in the thread while the hardware sources are masked.
 */
static bool crg_udc_iman_pending(struct crg_gadget_dev *crg_udc, u32 enabled)
{
	const u32 mask = CRG_U3DC_IMAN_INT_PEND | CRG_U3DC_IMAN_INT_EN;
	int i;

	if (!(enabled & CRG_U3DC_CTRL_INT_EN))
		return false;

	for (i = 0; i < CRG_RING_NUM; i++) {
		if (crg_udc->uicr[i] &&
		    (readl(&crg_udc->uicr[i]->iman) & mask) == mask)
			return true;
	}

	return false;
}

static void crg_gadget_handle_interrupt(struct crg_gadget_dev *crg_udc)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	unsigned long flags;
	u32 tmp_status;
	int ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);

	/*
	 * A reset started on another CPU owns the controller registers and
	 * the event rings until it has rebuilt them. It drops udc_lock while
	 * polling SWRST and during givebacks, so this handler can get in.
	 */
	if (crg_udc->resetting || crg_udc->suspended ||
	    crg_udc->shutting_down || crg_udc->gadget_stopping ||
	    crg_udc->controller_recovering || !crg_udc->irq_mask)
		goto unlock;

	tmp_status = readl(&uccr->status);

	if ((crg_udc->irq_mask & CRG_U3DC_CTRL_SYSERR_EN) &&
	    (tmp_status & CRG_U3DC_STATUS_SYS_ERR)) {
		writel(CRG_U3DC_STATUS_SYS_ERR, &uccr->status);
		crg_udc_handle_system_error(crg_udc, &flags);
		goto unlock;
	}

	if ((crg_udc->irq_mask & CRG_U3DC_CTRL_INT_EN) &&
	    ((tmp_status & CRG_U3DC_STATUS_EINT) ||
	     crg_udc_iman_pending(crg_udc, crg_udc->irq_mask))) {
		int i;

		if (!(tmp_status & CRG_U3DC_STATUS_EINT))
			trace_crg_udc_iman_pending(tmp_status);

		/* EINT must be acknowledged before any IMAN.IP, set or not. */
		writel(CRG_U3DC_STATUS_EINT, &uccr->status);

		for (i = 0; i < CRG_RING_NUM; i++) {
			u32 generation = crg_udc->udc_event[i].generation;

			crg_udc->draining_events = true;
			ret = crg_udc_process_event_ring(crg_udc, i, &flags);
			crg_udc->draining_events = false;
			if (crg_udc->reset_work_deferred) {
				crg_udc->reset_work_deferred = false;
				if (!crg_udc->shutting_down && !crg_udc->gadget_stopping &&
				    !crg_udc->suspended)
					schedule_work(&crg_udc->udc_reset_work);
			}
			/*
			 * The event handlers drop udc_lock, so a reset may have
			 * started (resetting) or already completed and rebuilt
			 * the rings (generation) while they ran. Either way
			 * tmp_status and the checks below are stale.
			 */
			if (unlikely(crg_udc->resetting || crg_udc->suspended ||
				     crg_udc->shutting_down || crg_udc->gadget_stopping ||
				     crg_udc->controller_recovering ||
				     generation != crg_udc->udc_event[i].generation))
				goto unlock;
			if (ret)
				dev_err(crg_udc->dev,
					"process event ring error: %d\n", ret);
		}
	}

	crg_udc_finish_reconnect(crg_udc, &flags);
	crg_udc_retry_deferred_trbs(crg_udc);
unlock:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
}

/*
 * Claim only enabled CRG sources and mask them at the device before waking
 * the thread. Other devices sharing the IRQ remain serviceable.
 */
static irqreturn_t crg_udc_common_irq(int irq, void *dev)
{
	struct crg_gadget_dev *crg_udc = dev;
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	irqreturn_t ret = IRQ_NONE;
	u32 enabled, pending = 0;

	raw_spin_lock(&crg_udc->irq_lock);
	if (!crg_udc->irq_mask || crg_udc->irq_thread_active)
		goto unlock;

	enabled = crg_udc->irq_mask & readl(&uccr->control);
	if (enabled & CRG_U3DC_CTRL_INT_EN)
		pending |= CRG_U3DC_STATUS_EINT;
	if (enabled & CRG_U3DC_CTRL_SYSERR_EN)
		pending |= CRG_U3DC_STATUS_SYS_ERR;
	if ((pending && (readl(&uccr->status) & pending)) ||
	    crg_udc_iman_pending(crg_udc, enabled)) {
		crg_udc->irq_thread_active = true;
		crg_udc_write_irq_mask(crg_udc, 0);
		ret = IRQ_WAKE_THREAD;
	}
unlock:
	raw_spin_unlock(&crg_udc->irq_lock);

	return ret;
}

static irqreturn_t crg_udc_irq_thread(int irq, void *dev)
{
	struct crg_gadget_dev *crg_udc = dev;
	unsigned long flags;

	crg_gadget_handle_interrupt(crg_udc);

	/* Restore the current policy, not the mask saved by the hard IRQ. */
	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	raw_spin_lock(&crg_udc->irq_lock);
	crg_udc->irq_thread_active = false;
	if (crg_udc->irq_mask)
		crg_udc_write_irq_mask(crg_udc, crg_udc->irq_mask);
	raw_spin_unlock(&crg_udc->irq_lock);
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	return IRQ_HANDLED;
}

static int crg_gadget_irq_init(struct platform_device *pdev,
			       struct crg_gadget_dev *crg_udc)
{
	int irq;
	int ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/* Mask CRG sources at the device rather than the shared IRQ line. */
	ret = devm_request_threaded_irq(&pdev->dev, irq, crg_udc_common_irq,
					crg_udc_irq_thread,
					IRQF_SHARED, "crg_udc",
					crg_udc);
	if (ret) {
		dev_err(crg_udc->dev, "request of irq%d failed\n", irq);
	} else {
		crg_udc->irq = irq;
		crg_udc->gadget.irq = irq;
	}

	return ret;
}

/* Invalidate the old software session before dropping udc_lock. */
static void crg_udc_reset_session(struct crg_gadget_dev *crg_udc)
{
	crg_udc->resetting = true;
	crg_udc->bus_reset_generation++;
	crg_udc->bus_reset_pending = false;
	crg_udc->external_reset_pending = false;
	crg_udc->endpoint_recovery_pending = false;
	crg_udc->restart_after_reset = false;
	crg_udc->deferred_port_events = 0;
	crg_udc->deferred_trb_retries = 0;
	crg_udc->deferred_system_error = false;
	crg_udc->portsc_on_reconnecting = false;
	crg_udc->setup_fn_call_back = NULL;
	crg_udc->set_tm = 0;
	crg_udc->udc_ep[0].generation++;
	crg_udc->pending_setup_valid = false;
}

static void crg_udc_reset_queues(struct crg_gadget_dev *crg_udc)
{
	int i;

	crg_udc->setup_status = WAIT_FOR_SETUP;
	crg_udc->device_state = USB_STATE_ATTACHED;
	crg_udc->dev_addr = 0;
	crg_udc->port_reset_pending = false;

	crg_udc->udc_ep[0].desc = NULL;
	crg_udc->udc_ep[0].ep_state = EP_STATE_DISABLED;

	/*
	 * Invalidate only CRG state. The gadget core owns usb_ep.enabled;
	 * leave it intact so function drivers can perform their teardown.
	 * Data endpoint contexts start at DCI 2. DCI 1 has no queue.
	 */
	for (i = 2; i < CRG_NUM_EP_CX; i++) {
		struct crg_udc_ep *ep = &crg_udc->udc_ep[i];

		/* A failed reset invalidates software, not the old DMA state. */
		ep->disable_failed = crg_udc->dma_quiesce_failed &&
			(ep->disable_failed || ep->ep_state != EP_STATE_DISABLED);
		crg_udc_invalidate_ep(ep);
		ep->desc = NULL;
		ep->comp_desc = NULL;
	}

	for (i = 2; i < CRG_NUM_EP_CX; i++)
		crg_udc_ep_nuke(&crg_udc->udc_ep[i], -ESHUTDOWN);
	crg_udc_ep_nuke(&crg_udc->udc_ep[0], -ESHUTDOWN);
}

/* The old hardware session is fenced, even if reconstruction later fails. */
static void crg_udc_clear_disable_failures(struct crg_gadget_dev *crg_udc)
{
	int i;

	for (i = 2; i < CRG_NUM_EP_CX; i++)
		crg_udc->udc_ep[i].disable_failed = false;
}

static int crg_udc_reset(struct crg_gadget_dev *crg_udc, unsigned long *flags,
			 enum crg_reset_poll poll)
{
	int ret;

	crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc_reset_session(crg_udc);
	spin_unlock_irqrestore(&crg_udc->udc_lock, *flags);
	ret = crg_udc_soft_reset(crg_udc, poll);
	spin_lock_irqsave(&crg_udc->udc_lock, *flags);
	if (ret)
		return ret;

	crg_udc->dma_reset_generation++;
	crg_udc->hw_dma_armed = false;
	crg_udc->dma_quiesce_failed = false;
	crg_udc_release_quarantine(crg_udc);
	crg_udc_clear_portpm(crg_udc);
	crg_udc_reset_queues(crg_udc);
	return 0;
}

/* Called in process context with udc_lock held and submissions blocked. */
static int crg_udc_finish_gadget_stop(struct crg_gadget_dev *crg_udc)
{
	int ret;

	crg_udc_recovery_begin(crg_udc);
	spin_unlock_irq(&crg_udc->udc_lock);
	ret = crg_udc_quiesce_hw(crg_udc);
	if (ret)
		dev_err(crg_udc->dev,
			"cannot stop DMA during gadget teardown: %d\n", ret);

	spin_lock_irq(&crg_udc->udc_lock);
	crg_udc->dma_quiesce_failed = !!ret;
	crg_udc->controller_faulted = !!ret;
	if (!ret) {
		if (!crg_udc->hw_reset_asserted)
			crg_udc_set_vbus_detect(crg_udc, false);
		crg_udc_release_quarantine(crg_udc);
	}
	/* Function drivers can inspect usb_ep.enabled during disconnect. */
	crg_udc_reset_queues(crg_udc);
	crg_udc_recovery_end(crg_udc);
	return ret;
}

/*
 * The UDC core serializes pullup, async-callback and stop operations.
 * Return requests before disconnect or unbind can free their storage.
 */
int crg_udc_stop_gadget(struct crg_gadget_dev *crg_udc)
{
	int ret;

	spin_lock_irq(&crg_udc->udc_lock);
	crg_udc->gadget_stop_active = true;
	/* The gadget core owns disconnect notification during teardown. */
	crg_udc->disconnect_pending = false;
	crg_udc->link_restart_retried = false;
	if (crg_udc->suspend_complete)
		goto stopped_suspended;
	if (crg_udc->gadget_stopping) {
		/* A previous stop or a failed restart can leave DMA armed. */
		wait_event_lock_irq(crg_udc->teardown_wait,
				    !crg_udc->controller_recovering &&
				    !crg_udc->gadget_callbacks_active,
				    crg_udc->udc_lock);
		if (!crg_udc->hw_dma_armed) {
			crg_udc->gadget_stop_active = false;
			wake_up(&crg_udc->teardown_wait);
			spin_unlock_irq(&crg_udc->udc_lock);
			return 0;
		}
		goto quiesce;
	}
	if (!crg_udc->controller_recovering && crg_udc->hw_dma_armed)
		crg_udc_set_pullup(crg_udc, false);
	else
		crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc->gadget_stopping = true;
	crg_udc->pullup_on = false;
	crg_udc_reset_session(crg_udc);
	spin_unlock_irq(&crg_udc->udc_lock);

	if (crg_udc->irq >= 0)
		synchronize_irq(crg_udc->irq);
	crg_udc_cancel_work(crg_udc);

	spin_lock_irq(&crg_udc->udc_lock);
	wait_event_lock_irq(crg_udc->teardown_wait,
			    !crg_udc->controller_recovering &&
			    !crg_udc->gadget_callbacks_active && !crg_udc->queueing,
			    crg_udc->udc_lock);
quiesce:
	if (crg_udc->suspend_complete)
		goto stopped_suspended;
	ret = crg_udc_finish_gadget_stop(crg_udc);
	goto out;

stopped_suspended:
	/* Suspend already stopped transfers and drained the endpoint queues. */
	if (!crg_udc->gadget_stopping) {
		crg_udc->gadget_stopping = true;
		crg_udc->pullup_on = false;
		crg_udc_reset_session(crg_udc);
	}
	ret = 0;
out:
	/* Drain givebacks that started during hardware quiesce. */
	wait_event_lock_irq(crg_udc->teardown_wait,
			    !crg_udc->gadget_callbacks_active, crg_udc->udc_lock);
	crg_udc->connected = false;
	crg_udc->gadget.speed = USB_SPEED_UNKNOWN;
	crg_udc->gadget_stop_active = false;
	wake_up(&crg_udc->teardown_wait);
	spin_unlock_irq(&crg_udc->udc_lock);

	usb_gadget_set_state(&crg_udc->gadget, USB_STATE_NOTATTACHED);
	return ret;
}

/* Called with udc_lock held and IRQ and queue entry blocked. */
static int crg_udc_deassert_reset(struct crg_gadget_dev *crg_udc,
				  unsigned long *flags)
{
	int ret;

	spin_unlock_irqrestore(&crg_udc->udc_lock, *flags);
	ret = reset_control_deassert(crg_udc->rst);
	spin_lock_irqsave(&crg_udc->udc_lock, *flags);
	if (!ret)
		crg_udc->hw_reset_asserted = false;
	return ret;
}

static int crg_udc_rebuild_after_stop(struct crg_gadget_dev *crg_udc)
{
	void __iomem *mode = crg_udc->mmio_virt_base + CRG_UDC_MODE_REG;
	int ret;

	writel(readl(mode) | CRG_UDC_ROLE_DEVICE, mode);
	crg_udc_clear_portpm(crg_udc);
	ret = crg_udc_reset_data_struct(crg_udc);
	if (!ret)
		ret = crg_udc_init_ep0(crg_udc);
	if (!ret) {
		crg_udc_set_vbus_detect(crg_udc, true);
		crg_udc->stopped_needs_reset = false;
		crg_udc->resetting = false;
	}
	return ret;
}

/*
 * The gadget core serializes start and pullup with stop. Keep the IRQ and
 * queue paths gated by gadget_stopping while the external reset may sleep.
 */
int crg_udc_restart_gadget(struct crg_gadget_dev *crg_udc,
			   unsigned long *flags)
{
	int ret;

	if (crg_udc->suspended)
		return -EBUSY;

	crg_udc_recovery_begin(crg_udc);
	/*
	 * A previous teardown or failed reconstruction may have left DMA
	 * armed. Retry quiescing it before releasing any retained mappings.
	 */
	spin_unlock_irqrestore(&crg_udc->udc_lock, *flags);
	ret = crg_udc_quiesce_hw(crg_udc);
	spin_lock_irqsave(&crg_udc->udc_lock, *flags);
	crg_udc->dma_quiesce_failed = !!ret;
	if (ret)
		goto out;

	crg_udc_clear_disable_failures(crg_udc);
	crg_udc_release_quarantine(crg_udc);
	if (crg_udc->shutting_down) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (crg_udc->hw_reset_asserted) {
		ret = crg_udc_deassert_reset(crg_udc, flags);
		if (ret)
			goto out;
	}
	if (crg_udc->shutting_down) {
		ret = -ESHUTDOWN;
		goto out;
	}
	ret = crg_udc_rebuild_after_stop(crg_udc);
	if (ret)
		goto out;

	crg_udc->gadget_stopping = false;
out:
	/* A failed restart can leave DMA idle but VBUS detection enabled. */
	if (ret && !crg_udc->hw_dma_armed && !crg_udc->dma_quiesce_failed &&
	    !crg_udc->hw_reset_asserted && !crg_udc->shutting_down)
		crg_udc_set_vbus_detect(crg_udc, false);
	crg_udc->controller_faulted = !!ret;
	crg_udc_recovery_end(crg_udc);
	return ret;
}

/*
 * Run the optional reset in process context after the atomic SWRST path
 * has returned the requests and quarantined any DMA-visible mappings.
 */
static int crg_udc_recover_external(struct crg_gadget_dev *crg_udc,
				     unsigned long *flags)
{
	int ret;

	crg_udc->external_reset_pending = false;
	crg_udc_recovery_begin(crg_udc);
	spin_unlock_irqrestore(&crg_udc->udc_lock, *flags);
	if (crg_udc->irq >= 0)
		synchronize_irq(crg_udc->irq);
	ret = reset_control_assert(crg_udc->rst);
	spin_lock_irqsave(&crg_udc->udc_lock, *flags);
	if (ret)
		goto out;

	crg_udc->hw_reset_asserted = true;
	crg_udc->hw_dma_armed = false;
	crg_udc->init_ep0_pending = false;
	crg_udc->dma_quiesce_failed = false;
	crg_udc_clear_disable_failures(crg_udc);
	crg_udc_release_quarantine(crg_udc);

	if (crg_udc->shutting_down || crg_udc->gadget_stopping) {
		ret = -ESHUTDOWN;
		goto out;
	}
	ret = crg_udc_deassert_reset(crg_udc, flags);
	if (ret)
		goto out;
	if (crg_udc->shutting_down || crg_udc->gadget_stopping) {
		ret = -ESHUTDOWN;
		goto out;
	}
	ret = crg_udc_rebuild_after_stop(crg_udc);
out:
	if (ret) {
		/* No link can be restarted; deliver the outstanding disconnect. */
		if (!crg_udc->shutting_down && !crg_udc->gadget_stopping)
			crg_udc->disconnect_pending |= crg_udc->bus_reset_pending;
		crg_udc->bus_reset_pending = false;
	}
	crg_udc->controller_faulted = !!ret;
	crg_udc_recovery_end(crg_udc);
	return ret;
}

static int crg_udc_restart_link(struct crg_gadget_dev *crg_udc,
				bool notify_reset)
{
	if (!crg_udc->async_callbacks || !crg_udc->gadget_driver)
		return 0;

	crg_udc->restart_after_reset = true;
	if (notify_reset) {
		crg_udc->bus_reset_pending = true;
		crg_udc_kick_reset_work(crg_udc);
	}
	return crg_udc_restart_if_pending(crg_udc);
}

int crg_udc_restart_if_pending(struct crg_gadget_dev *crg_udc)
{
	int ret;

	/* Wait for the old session's callbacks and buffer preparation. */
	if (!crg_udc->restart_after_reset || !crg_udc_gadget_ready(crg_udc) ||
	    crg_udc->bus_reset_pending || crg_udc->reset_callback_active ||
	    crg_udc->disconnect_callback_active || crg_udc->gadget_callbacks_active ||
	    crg_udc->queueing)
		return 0;

	crg_udc->restart_after_reset = false;
	ret = crg_udc_set_pullup(crg_udc, true);
	/* Another reset cannot acknowledge a gadget's failed disable. */
	if (ret && !crg_udc_disable_error_pending(crg_udc) &&
	    !crg_udc->link_restart_retried) {
		/* Rebuild and retry once if the staged INIT_EP0 failed. */
		crg_udc->link_restart_retried = true;
		crg_udc_schedule_endpoint_recovery(crg_udc);
	}
	return ret;
}

static void crg_udc_recovery_work(struct work_struct *work)
{
	struct crg_gadget_dev *crg_udc =
		container_of(work, struct crg_gadget_dev, recovery_work);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (crg_udc_work_blocked(crg_udc))
		goto unlock;

	if (crg_udc->endpoint_recovery_pending) {
		/* A deferred SYS_ERR owns the disconnect notification and reset. */
		if (crg_udc->deferred_system_error && !crg_udc->resetting)
			crg_udc_handle_system_error(crg_udc, &flags);
		else
			crg_udc_recover_endpoints_ctx(crg_udc, &flags, CRG_POLL_SLEEPABLE);
	} else if (crg_udc->external_reset_pending) {
		ret = crg_udc_recover_external(crg_udc, &flags);
		if (!ret)
			crg_udc_restart_link(crg_udc, crg_udc->bus_reset_pending);
		else if (ret != -ESHUTDOWN)
			dev_err(crg_udc->dev, "external reset recovery failed: %d\n", ret);
	}
unlock:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
}

/*
 * Called with udc_lock held. Keep the entire controller reconstruction
 * serialized, not just the SWRST register poll. In particular, request
 * callbacks drop udc_lock, allowing stop/suspend and IRQs to re-enter.
 */
static int crg_udc_recover_ctx(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags, enum crg_reset_poll poll)
{
	int ret;

	if (crg_udc->controller_recovering || crg_udc->shutting_down ||
	    crg_udc->gadget_stopping || crg_udc->hw_reset_asserted)
		return -EBUSY;

	crg_udc_recovery_begin(crg_udc);
	ret = crg_udc_reset(crg_udc, flags, poll);
	if (ret) {
		crg_udc->controller_faulted = true;
		crg_udc->dma_quiesce_failed = crg_udc->hw_dma_armed;
		crg_udc_reset_queues(crg_udc);
		/* Stop or shutdown may have taken over during polling or giveback. */
		if (crg_udc->dma_quiesce_failed && crg_udc->rst &&
		    !crg_udc->gadget_stopping && !crg_udc->shutting_down)
			crg_udc->external_reset_pending = true;
	}
	if (!ret && !crg_udc->shutting_down && !crg_udc->gadget_stopping)
		ret = crg_udc_reset_data_struct(crg_udc);
	if (!ret && !crg_udc->shutting_down && !crg_udc->gadget_stopping)
		ret = crg_udc_init_ep0(crg_udc);
	if (!ret && (crg_udc->shutting_down || crg_udc->gadget_stopping))
		ret = -ESHUTDOWN;

	crg_udc->controller_faulted = !!ret;
	crg_udc->resetting = !!ret;
	if (!ret)
		crg_udc->stopped_needs_reset = false;
	crg_udc_recovery_end(crg_udc);
	return ret;
}

int crg_udc_recover(struct crg_gadget_dev *crg_udc, unsigned long *flags)
{
	return crg_udc_recover_ctx(crg_udc, flags, CRG_POLL_ATOMIC);
}

/* Capture notification ownership before reset_session() clears it. */
static bool crg_udc_disconnect_needed(struct crg_gadget_dev *crg_udc,
				       bool notify_reset)
{
	return crg_udc->async_callbacks && crg_udc->gadget_driver &&
	       !crg_udc->disconnect_callback_active &&
	       (notify_reset || crg_udc->connected || crg_udc->bus_reset_pending ||
		crg_udc->reset_callback_active ||
		crg_udc->device_state == USB_STATE_CONFIGURED);
}

/* Called with udc_lock held for recovery of a live USB session. */
static int crg_udc_recover_link_ctx(struct crg_gadget_dev *crg_udc,
				    unsigned long *flags, bool notify_reset,
				    enum crg_reset_poll poll)
{
	bool notify_disconnect;
	int ret;

	if (crg_udc->controller_recovering || crg_udc->shutting_down ||
	    crg_udc->gadget_stopping || crg_udc->suspended ||
	    crg_udc->hw_reset_asserted)
		return -EBUSY;

	/* An in-flight reset suppresses another reset, not a disconnect. */
	notify_disconnect = crg_udc_disconnect_needed(crg_udc, notify_reset);
	if (crg_udc->deferred_system_error && notify_disconnect)
		crg_udc->disconnect_pending = true;
	notify_reset = notify_reset && crg_udc->async_callbacks &&
		       crg_udc->gadget_driver && !crg_udc->reset_callback_active &&
		       !crg_udc->disconnect_pending;
	crg_udc->connected = false;
	crg_udc->gadget.speed = USB_SPEED_UNKNOWN;
	ret = crg_udc_recover_ctx(crg_udc, flags, poll);

	if (crg_udc->shutting_down || crg_udc->gadget_stopping)
		return ret;

	if (ret) {
		dev_err(crg_udc->dev, "link recovery failed: %d\n", ret);
		if (crg_udc->external_reset_pending && notify_reset)
			crg_udc->bus_reset_pending = true;
		else
			crg_udc->disconnect_pending |= notify_disconnect;
	}

	if (crg_udc->disconnect_pending)
		crg_udc_kick_reset_work(crg_udc);
	return ret ?: crg_udc_restart_link(crg_udc, notify_reset);
}

int crg_udc_recover_link(struct crg_gadget_dev *crg_udc, unsigned long *flags,
			 bool notify_reset)
{
	return crg_udc_recover_link_ctx(crg_udc, flags, notify_reset, CRG_POLL_ATOMIC);
}

/* A full endpoint recovery also invalidates the gadget configuration. */
static int crg_udc_recover_endpoints_ctx(struct crg_gadget_dev *crg_udc,
					 unsigned long *flags,
					 enum crg_reset_poll poll)
{
	bool notify_reset = !crg_udc->disconnect_callback_active &&
			    (crg_udc->device_state == USB_STATE_CONFIGURED ||
			     crg_udc->bus_reset_pending ||
			     crg_udc->gadget_callbacks_active);

	if (crg_udc->suspended) {
		bool bus_reset_pending = crg_udc->bus_reset_pending;
		bool notify_disconnect = crg_udc_disconnect_needed(crg_udc, false);
		int ret;

		/*
		 * Suspend can be waiting for the callback that called
		 * ep_disable(). Give back its requests synchronously. Keep
		 * pullup and disconnect notification under suspend's control.
		 */
		ret = crg_udc_recover_ctx(crg_udc, flags, poll);
		if (!crg_udc->gadget_stopping && !crg_udc->shutting_down) {
			crg_udc->bus_reset_pending = bus_reset_pending;
			/* -EBUSY means another path still owns the controller. */
			if (ret != -EBUSY) {
				crg_udc->disconnect_pending |= notify_disconnect;
				crg_udc->suspend_recovery_result = ret;
			}
		}
		return ret;
	}

	return crg_udc_recover_link_ctx(crg_udc, flags, notify_reset, poll);
}

int crg_udc_recover_endpoints(struct crg_gadget_dev *crg_udc,
			      unsigned long *flags)
{
	return crg_udc_recover_endpoints_ctx(crg_udc, flags, CRG_POLL_ATOMIC);
}

static const struct crg_udc_priv crg_udc_data = {
	.quirks = CRG_UDC_QUIRKS_DEFAULT,
};

static const struct of_device_id of_crg_udc_match[] = {
	{ .compatible = "axiado,ax3000-udc", .data = &crg_udc_data },
	{ },
};
MODULE_DEVICE_TABLE(of, of_crg_udc_match);

static DEFINE_SIMPLE_DEV_PM_OPS(crg_udc_pm_ops, crg_udc_suspend,
				crg_udc_resume);

static struct platform_driver crg_udc_driver = {
	.probe = crg_udc_probe,
	.remove = crg_udc_remove,
	.shutdown = crg_udc_shutdown,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = of_crg_udc_match,
		.pm = pm_sleep_ptr(&crg_udc_pm_ops),
	},
};
module_platform_driver(crg_udc_driver);

MODULE_AUTHOR("Axiado Corporation");
MODULE_DESCRIPTION("Axiado AX3000/AX3005 USB Device Controller");
MODULE_LICENSE("GPL");

