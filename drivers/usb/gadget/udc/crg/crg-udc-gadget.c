// SPDX-License-Identifier: GPL-2.0+
/*
 * Axiado AX3000/AX3005 USB Device Controller driver.
 *
 * Copyright (c) 2019 Corigine Inc.
 * Copyright (c) 2021-2026 Axiado Corporation.
 */
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/slab.h>

#include "crg-udc.h"
#include "crg-udc-trace.h"

/* Forward declarations for functions used before their definition. */
static int crg_udc_epcx_setup(struct crg_udc_ep *udc_ep);
static struct crg_transfer_trb *crg_udc_epcx_get_dqptr(struct crg_udc_ep *ep,
						      u8 *cycle);
static int crg_udc_epcx_set_dqptr(struct crg_udc_ep *ep,
				  struct crg_transfer_trb *trb, u8 cycle);
static int crg_udc_queue_trbs(struct crg_udc_ep *udc_ep_ptr,
			      struct crg_udc_request *udc_req_ptr, bool b_isoc,
			      u32 xfer_ring_size, u32 num_trbs_needed,
			      u64 buffer_length);
static int crg_udc_reinit(struct crg_gadget_dev *crg_udc, bool notify_reset);
static bool crg_udc_sg_advance(struct crg_udc_request *udc_req, u32 bytes);
static bool crg_udc_sg_current(struct crg_udc_request *udc_req, dma_addr_t *dma,
			       u32 *len);
static int crg_udc_sg_init(struct crg_udc_request *udc_req);
static int crg_udc_validate_ep_desc(struct crg_udc_ep *udc_ep,
				    const struct usb_endpoint_descriptor *desc);
static bool is_request_dequeued(struct crg_udc_ep *udc_ep,
				struct crg_event_trb *event);
static void crg_udc_stop_error_ep(struct crg_gadget_dev *crg_udc, u8 dci,
				   int status);

static int crg_gadget_get_frame(struct usb_gadget *g)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;
	int frame = -ESHUTDOWN;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!crg_udc->gadget_stopping && !crg_udc->shutting_down &&
	    !crg_udc->resetting && !crg_udc->controller_recovering &&
	    !crg_udc->suspended)
		frame = FIELD_GET(CRG_U3DC_MFINDEX_FRAME_MASK,
				  readl(&crg_udc->uccr->mfindex));
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return frame;
}

static int crg_gadget_pullup(struct usb_gadget *g, int is_on)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;
	int ret = 0;

	/*
	 * The core can call ->disconnect() as soon as pullup(0) returns.
	 * Return the requests even if hardware stop required quarantine.
	 */
	if (!is_on) {
		ret = crg_udc_stop_gadget(crg_udc);
		if (!ret)
			trace_crg_udc_pullup(false);
		return ret;
	}

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (crg_udc->shutting_down || crg_udc->controller_recovering ||
	    (!crg_udc->gadget_stopping &&
	     (crg_udc->resetting || crg_udc->controller_faulted))) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (crg_udc->gadget_stopping) {
		ret = crg_udc_restart_gadget(crg_udc, &flags);
		if (ret)
			goto out;
	} else if (crg_udc->stopped_needs_reset) {
		if (crg_udc->suspended) {
			ret = -EBUSY;
			goto out;
		}
		ret = crg_udc_recover(crg_udc, &flags);
		if (ret)
			goto out;
	}

	crg_udc->pullup_on = true;
	if (!crg_udc->suspended) {
		ret = crg_udc_set_pullup(crg_udc, true);
		if (ret)
			crg_udc->pullup_on = false;
	}
out:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	if (!ret)
		trace_crg_udc_pullup(true);
	return ret;
}

static int crg_gadget_set_remote_wakeup(struct usb_gadget *g, int set)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	crg_udc->u2_rwe = !!set;
	g->wakeup_armed = !!set;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	return 0;
}

static int crg_gadget_set_selfpowered(struct usb_gadget *g, int set)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	g->is_selfpowered = !!set;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	return 0;
}

static void crg_udc_set_speed(struct usb_gadget *gadget,
			      enum usb_device_speed speed)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(gadget);
	unsigned long flags;

	switch (speed) {
	case USB_SPEED_FULL:
	case USB_SPEED_HIGH:
	case USB_SPEED_SUPER:
		break;
	case USB_SPEED_LOW:
		speed = USB_SPEED_FULL;
		break;
	default:
		speed = gadget->max_speed;
		break;
	}
	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	crg_udc->max_speed = min(speed, gadget->max_speed);
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
}

static int crg_gadget_start(struct usb_gadget *g,
			    struct usb_gadget_driver *driver)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (crg_udc->shutting_down || crg_udc->suspended ||
	    crg_udc->controller_recovering ||
	    (!crg_udc->gadget_stopping &&
	     (crg_udc->resetting || crg_udc->controller_faulted))) {
		spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
		return -EBUSY;
	}
	if (crg_udc->gadget_stopping) {
		ret = crg_udc_restart_gadget(crg_udc, &flags);
	} else {
		ret = crg_udc_program_speed(crg_udc);
		if (!ret)
			crg_udc_set_vbus_detect(crg_udc, true);
	}
	if (!ret)
		crg_udc->gadget_driver = driver;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

static int crg_gadget_stop(struct usb_gadget *g)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;
	int ret;

	ret = crg_udc_stop_gadget(crg_udc);
	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	crg_udc->gadget_driver = NULL;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

static int crg_gadget_wakeup(struct usb_gadget *g)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	unsigned long flags;
	u32 portsc;
	int ret = 0;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!crg_udc_gadget_ready(crg_udc)) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (!crg_udc->connected || g->speed > USB_SPEED_HIGH) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (!crg_udc->u2_rwe) {
		ret = -EACCES;
		goto out;
	}

	portsc = readl(&uccr->portsc);
	if (FIELD_GET(CRG_U3DC_PORTSC_PLS_MASK, portsc) !=
	    CRG_U3DC_PORTSC_PLS_U3) {
		ret = -EINVAL;
		goto out;
	}

	portsc &= ~(CRG_U3DC_PORTSC_W1C_MASK | CRG_U3DC_PORTSC_PLS_MASK);
	portsc |= CRG_U3DC_PORTSC_LWS;
	writel(portsc, &uccr->portsc);
out:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

static void crg_gadget_async_callbacks(struct usb_gadget *g, bool enable)
{
	struct crg_gadget_dev *crg_udc = gadget_to_udc(g);
	unsigned long flags;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!enable)
		crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc->async_callbacks = enable;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	/* Also cover unbind paths that skip pullup(0). */
	if (!enable)
		crg_udc_stop_gadget(crg_udc);
}

struct usb_request *crg_udc_alloc_request(struct usb_ep *_ep, gfp_t gfp_flags)
{
	struct crg_udc_request *udc_req_ptr;

	udc_req_ptr = kzalloc_obj(*udc_req_ptr, gfp_flags);

	if (!udc_req_ptr)
		return NULL;

	udc_req_ptr->usb_req.dma = DMA_MAPPING_ERROR;
	INIT_LIST_HEAD(&udc_req_ptr->queue);

	trace_crg_udc_alloc_request(
		container_of(_ep, struct crg_udc_ep, usb_ep), udc_req_ptr);

	return &udc_req_ptr->usb_req;
}

static u32 crg_udc_data_ring_size(const struct usb_endpoint_descriptor *desc)
{
	if (usb_endpoint_xfer_bulk(desc))
		return CRG_UDC_BULK_EP_TD_RING_SIZE;
	if (usb_endpoint_xfer_isoc(desc))
		return CRG_UDC_ISOC_EP_TD_RING_SIZE;
	if (usb_endpoint_xfer_int(desc))
		return CRG_UDC_INT_EP_TD_RING_SIZE;
	return 0;
}

int crg_udc_build_td(struct crg_udc_ep *udc_ep_ptr,
		     struct crg_udc_request *udc_req_ptr)
{
	int status;
	struct crg_gadget_dev *crg_udc = udc_ep_ptr->crg_udc;
	u32 num_trbs_needed;
	u64 buffer_length;

	if (udc_req_ptr->trbs_needed) {
		/* If this is called to complete pending TRB transfers
		 * of previous Request
		 */
		buffer_length = udc_req_ptr->buff_len_left;
		num_trbs_needed = udc_req_ptr->trbs_needed;
	} else {
		buffer_length = udc_req_ptr->usb_req.length;
		if (udc_req_ptr->bounce && udc_req_ptr->bounce->sgt.nents)
			num_trbs_needed = crg_udc_count_trbs_sg(udc_req_ptr);
		else
			num_trbs_needed = crg_udc_count_trbs_linear(
				udc_req_ptr->bounce ? udc_req_ptr->bounce->dma : 0,
				buffer_length);
		if (!num_trbs_needed && buffer_length)
			return -EINVAL;
		if (!num_trbs_needed)
			num_trbs_needed = 1;
	}

	if (usb_endpoint_xfer_control(udc_ep_ptr->desc))
		status = crg_udc_queue_ctrl(udc_ep_ptr, udc_req_ptr,
					    num_trbs_needed);
	else
		status = crg_udc_queue_trbs(udc_ep_ptr, udc_req_ptr,
					   usb_endpoint_xfer_isoc(udc_ep_ptr->desc),
					   crg_udc_data_ring_size(udc_ep_ptr->desc),
					   num_trbs_needed, buffer_length);

	if (!status) {
		udc_req_ptr->td_pending = true;
		if (!usb_endpoint_xfer_control(udc_ep_ptr->desc))
			crg_udc_knock_doorbell(crg_udc, udc_ep_ptr->dci);
	}

	return status;
}

void crg_udc_clear_portpm(struct crg_gadget_dev *crg_udc)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 tmp;

	tmp = readl(&uccr->u3portpmsc);

	tmp &= ~(CRG_U3DC_U3PORTPM_U1IEN | CRG_U3DC_U3PORTPM_U2IEN |
		 CRG_U3DC_U3PORTPM_U1TMOUT_MASK | CRG_U3DC_U3PORTPM_U2TMOUT_MASK);

	writel(tmp, &uccr->u3portpmsc);

	crg_udc->feature_u1_enable = 0;
	crg_udc->feature_u2_enable = 0;
}

/* HALTED endpoints may hold requests for CLEAR_FEATURE(ENDPOINT_HALT).
 * STOPPED endpoints may accept a requeue only after STOP_EP has been
 * confirmed for a dequeue or isochronous error.
 * Neither state may publish new TRBs until RUNNING again.
 * Called with udc_lock held.
 */
static bool crg_udc_ep_can_queue(struct crg_udc_ep *ep)
{
	if (ep->nuking || ep->halt_failed)
		return false;

	if (ep->ep_state == EP_STATE_RUNNING)
		return true;

	return ep->dci && (ep->ep_state == EP_STATE_HALTED ||
			   (ep->ep_state == EP_STATE_STOPPED && ep->dequeue_paused));
}

static bool crg_udc_data_ep_current(struct crg_udc_ep *ep, u32 generation,
				    u32 event_generation)
{
	struct crg_gadget_dev *udc = ep->crg_udc;

	return crg_udc_gadget_ready(udc) && !udc->port_reset_pending &&
	       !udc->bus_reset_pending && !ep->halt_failed && !ep->nuking &&
	       ep->desc && ep->generation == generation &&
	       udc->udc_event[0].generation == event_generation;
}

static void crg_udc_retry_pending_trbs(struct crg_udc_ep *ep)
{
	u32 ring_size = ep->last_trb - ep->first_trb + 1;

	ep->tran_ring_full = !crg_udc_room_on_ring(ring_size,
						  ep->first_trb, ep->enq_pt, ep->deq_pt);
	if (!ep->tran_ring_full && crg_udc_queue_pending_trbs(ep))
		ep->tran_ring_full = true;
}

/* Called after DMA stops, before discarding published TRBs. */
static void crg_udc_defer_trb_reuse(struct crg_udc_ep *ep)
{
	struct crg_gadget_dev *udc = ep->crg_udc;
	struct crg_udc_event *event = &udc->udc_event[0];
	u32 pending = crg_udc_pending_event_count(event);

	if (pending) {
		ep->trb_reuse_after = event->dequeued + pending;
		__set_bit(ep->dci, &udc->deferred_trb_retries);
	}
}

void crg_udc_retry_deferred_trbs(struct crg_gadget_dev *udc)
{
	unsigned long pending = udc->deferred_trb_retries;
	unsigned int dci;

	for_each_set_bit(dci, &pending, CRG_NUM_EP_CX) {
		struct crg_udc_ep *ep = &udc->udc_ep[dci];

		if (!crg_udc_gadget_ready(udc))
			return;
		if (!test_bit(dci, &udc->deferred_trb_retries))
			continue;
		/* The target is at most one event ring ahead of the consumer. */
		if ((s32)(udc->udc_event[0].dequeued - ep->trb_reuse_after) < 0)
			continue;
		__clear_bit(dci, &udc->deferred_trb_retries);
		if (!udc->port_reset_pending && !udc->bus_reset_pending &&
		    ep->desc && !ep->halt_failed && ep->ep_state == EP_STATE_RUNNING)
			crg_udc_retry_pending_trbs(ep);
	}
}

static void crg_udc_resume_paused_ep(struct crg_udc_ep *ep, u32 generation,
				      u32 event_generation)
{
	if (!crg_udc_data_ep_current(ep, generation, event_generation) ||
	    ep->ep_state != EP_STATE_STOPPED || !ep->dequeue_paused)
		return;

	ep->dequeue_paused = false;
	ep->ep_state = EP_STATE_RUNNING;
	crg_udc_retry_pending_trbs(ep);
	/* A giveback while retrying may have stopped this endpoint again. */
	if (crg_udc_data_ep_current(ep, generation, event_generation) &&
	    ep->ep_state == EP_STATE_RUNNING && ep->deq_pt != ep->enq_pt)
		crg_udc_knock_doorbell(ep->crg_udc, ep->dci);
}

static int crg_udc_skip_td(struct crg_udc_ep *ep, struct crg_udc_request *req)
{
	struct crg_transfer_trb *next = req->last_trb + 1;
	u8 cycle;
	int ret;

	if (next == ep->last_trb)
		next = ep->first_trb;
	cycle = next > ep->enq_pt ? ep->pcs ^ 1 : ep->pcs;
	ret = crg_udc_epcx_set_dqptr(ep, next, cycle);
	if (ret)
		return ret;

	crg_udc_defer_trb_reuse(ep);

	/* Earlier TDs may still have completion events to process. */
	if (list_is_first(&req->queue, &ep->queue))
		crg_udc_advance_dequeue_pt(ep);
	return 0;
}

static int crg_udc_ep_dequeue(struct usb_ep *_ep, struct usb_request *_req)
{
	struct crg_udc_ep *udc_ep_ptr;
	struct crg_gadget_dev *crg_udc;
	struct crg_uccr __iomem *uccr;
	struct crg_udc_request *udc_req = NULL;
	struct crg_udc_request *iter;
	struct crg_transfer_trb *pause_pt;
	enum crg_ep_state old_ep_state;
	u32 tmp;
	u8 dci, cycle;
	u32 generation;
	unsigned long flags;
	u32 event_generation;
	int ret;

	if (!_ep || !_req)
		return -EINVAL;

	udc_ep_ptr = container_of(_ep, struct crg_udc_ep, usb_ep);
	crg_udc = udc_ep_ptr->crg_udc;
	uccr = crg_udc->uccr;
	dci = udc_ep_ptr->dci;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	list_for_each_entry(iter, &udc_ep_ptr->queue, queue) {
		if (&iter->usb_req == _req) {
			udc_req = iter;
			break;
		}
	}

	if (!udc_req) {
		ret = -EINVAL;
		goto out;
	}
	if (crg_udc->shutting_down || crg_udc->suspended ||
	    crg_udc->resetting || crg_udc->controller_recovering ||
	    crg_udc->gadget_stopping || crg_udc->endpoint_recovery_pending ||
	    crg_udc->deferred_system_error ||
	    udc_ep_ptr->ep_state == EP_STATE_DISABLED) {
		/* The pending teardown will give back this queued request. */
		ret = 0;
		goto out;
	}
	if (udc_ep_ptr->nuking) {
		/* A selective HALT drain may otherwise retain this request. */
		udc_req->cancel_pending = true;
		ret = 0;
		goto out;
	}
	if (dci == 0) {
		/* The abort schedules recovery on hardware failure. */
		if (crg_udc->port_reset_pending || crg_udc->bus_reset_pending ||
		    crg_udc_abort_ep0_for_setup(crg_udc) == -ESHUTDOWN)
			crg_udc_schedule_endpoint_recovery(crg_udc);
		ret = 0;
		goto out;
	}
	if (crg_udc->port_reset_pending || crg_udc->bus_reset_pending) {
		ret = 0;
		goto out;
	}
	if (udc_ep_ptr->halt_failed) {
		ret = -EIO;
		goto recover;
	}

	old_ep_state = udc_ep_ptr->ep_state;
	event_generation = crg_udc->udc_event[0].generation;
	generation = udc_ep_ptr->generation;

	if (udc_req->cancel_pending || udc_req->missed_service) {
		/* The terminal IOC still owns the missed-service TD. */
		udc_req->cancel_pending = true;
		ret = 0;
		goto out;
	}
	if (!udc_req->first_trb) {
		/* No published TD, including between TDs of a large request. */
		crg_udc_req_done(udc_ep_ptr, udc_req, -ECONNRESET);
		if (crg_udc_data_ep_current(udc_ep_ptr, generation, event_generation) &&
		    udc_ep_ptr->ep_state == EP_STATE_RUNNING)
			crg_udc_retry_pending_trbs(udc_ep_ptr);
		ret = 0;
		goto out;
	}

	/*
	 * RUN=0 quiesces endpoint DMA but prevents STOP_EP / SET_TR_DQPTR.
	 * Give the request back without touching the stopped hardware ring.
	 * Force a full controller rebuild before RUN can be asserted again.
	 */
	if (!(readl(&uccr->control) & CRG_U3DC_CTRL_RUN)) {
		ret = readl_poll_timeout_atomic(&uccr->ep_running, tmp,
					      !(tmp & BIT(dci)), 10, 10000);
		if (ret)
			goto recover;
		crg_udc->stopped_needs_reset = true;
		crg_udc_req_done(udc_ep_ptr, udc_req, -ECONNRESET);
		ret = 0;
		goto out;
	}

	/* A stopped ring may still contain published requests. */
	if (old_ep_state == EP_STATE_STOPPED && !udc_ep_ptr->dequeue_paused) {
		ret = -EBUSY;
		goto recover;
	}

	if (old_ep_state == EP_STATE_RUNNING) {
		ret = crg_udc_issue_command(crg_udc, CRG_CMD_STOP_EP,
						BIT(dci), 0);

		if (ret)
			goto recover;
	}

	ret = readl_poll_timeout_atomic(&uccr->ep_running, tmp,
					 !(tmp & BIT(dci)), 10, 10000);
	if (ret)
		goto recover;
	if (old_ep_state == EP_STATE_RUNNING) {
		udc_ep_ptr->ep_state = EP_STATE_STOPPED;
		udc_ep_ptr->dequeue_paused = true;
	}

	pause_pt = crg_udc_epcx_get_dqptr(udc_ep_ptr, &cycle);
	if (!pause_pt) {
		ret = -EIO;
		goto recover;
	}

	if (crg_udc_is_pointer_less_than(pause_pt, udc_req->first_trb,
					 udc_ep_ptr)) {
		crg_udc_squeeze_xfer_ring(udc_ep_ptr, udc_req);
		/* Give back the cancelled request BEFORE scheduling the tail:
		 * its callback may add/remove requests, and dropping udc_lock
		 * while traversing the old list is unsafe.
		 */
		crg_udc_req_done(udc_ep_ptr, udc_req, -ECONNRESET);
	} else if (udc_req->last_trb &&
		   crg_udc_is_pointer_less_than(udc_req->last_trb, pause_pt,
						udc_ep_ptr)) {
		/* The pending event owns the actual length and TRB reclamation. */
		udc_req->cancel_pending = true;
	} else {
		ret = crg_udc_skip_td(udc_ep_ptr, udc_req);
		if (ret)
			goto recover;
		udc_req->usb_req.actual =
			crg_udc_actual_before(udc_ep_ptr, udc_req, pause_pt);
		crg_udc_req_done(udc_ep_ptr, udc_req, -ECONNRESET);
	}

	if (old_ep_state == EP_STATE_RUNNING)
		crg_udc_resume_paused_ep(udc_ep_ptr, generation, event_generation);

	ret = 0;
	goto out;

recover:
	/*
	 * A gadget may hold its own lock across dequeue. Leave requests
	 * mapped and let the worker reset the controller and give them back.
	 */
	dev_err(crg_udc->dev, "EP%d dequeue failed (%d); scheduling recovery\n",
		dci, ret);
	udc_ep_ptr->dequeue_paused = false;
	udc_ep_ptr->halt_failed = true;
	udc_ep_ptr->ep_state = EP_STATE_STOPPED;
	crg_udc_schedule_endpoint_recovery(crg_udc);
	ret = 0;
out:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

/* endpoint operations */

/* udc_lock is held, but a teardown owner can confirm DMA idle outside it. */
static bool crg_udc_dma_quiesce_unconfirmed(const struct crg_gadget_dev *crg_udc)
{
	return crg_udc->dma_quiesce_failed ||
	       (crg_udc->resetting && READ_ONCE(crg_udc->hw_dma_armed));
}

static int crg_udc_ep_disable(struct usb_ep *ep)
{
	struct crg_udc_ep *udc_ep;
	struct crg_gadget_dev *crg_udc;
	struct crg_ep_cx *p_ep_cx;
	struct crg_uccr __iomem *uccr;
	unsigned long flags;
	u32 running, reset_generation;
	int ret;

	if (!ep)
		return -EINVAL;
	udc_ep = container_of(ep, struct crg_udc_ep, usb_ep);
	crg_udc = udc_ep->crg_udc;
	if (udc_ep->dci == 0)
		return 0;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	udc_ep->disable_depth++;
	if (udc_ep->ep_state == EP_STATE_DISABLED) {
		/*
		 * Software invalidation after a failed reset is not a DMA
		 * stop. Retry SWRST only if no other recovery owns it.
		 */
		if (udc_ep->disable_failed && !crg_udc->controller_recovering &&
		    !crg_udc->external_reset_pending && !crg_udc->shutting_down &&
		    !crg_udc->gadget_stopping && !crg_udc->hw_reset_asserted &&
		    udc_ep->disable_depth == 1 && !udc_ep->nuking) {
			ret = -EIO;
			goto disable_failed;
		}
		goto drain;
	}
	/* A reset owner will stop DMA. Detach requests without issuing MMIO. */
	if (crg_udc->resetting || crg_udc->controller_recovering) {
		udc_ep->disable_failed = crg_udc->dma_quiesce_failed ||
					 READ_ONCE(crg_udc->hw_dma_armed);
		goto disable;
	}

	uccr = crg_udc->uccr;
	/* The disable attempt owns this endpoint until DMA is quiescent. */
	udc_ep->ep_state = EP_STATE_STOPPED;
	udc_ep->dequeue_paused = false;
	writel(BIT(udc_ep->dci), &uccr->ep_enable);
	/*
	 * Wait once for each hardware state, with a bounded timeout. DWC3's
	 * delayed-stop retry uses a controller-specific SETUP event which CRG
	 * does not currently have. An asynchronous retry must not outlive
	 * usb_ep_disable() while Gadget owns the original request buffers.
	 */
	ret = readl_poll_timeout_atomic(&uccr->ep_enable, running,
					!(running & BIT(udc_ep->dci)), 10, 10000);
	if (ret)
		goto disable_failed;
	/* A cleared enable bit alone does not prove DMA is idle. */
	ret = readl_poll_timeout_atomic(&uccr->ep_running, running,
					!(running & BIT(udc_ep->dci)), 10, 10000);
	if (ret)
		goto disable_failed;

	/* Endpoint DMA is stopped: mappings can now be released. */
	crg_udc_defer_trb_reuse(udc_ep);
	udc_ep->disable_failed = false;
disable:
	crg_udc_invalidate_ep(udc_ep);

drain:
	udc_ep->desc = NULL;
	udc_ep->comp_desc = NULL;
	if (!udc_ep->disable_failed &&
	    !crg_udc_dma_quiesce_unconfirmed(crg_udc) && crg_udc->ep_cx.cpu_addr) {
		p_ep_cx = (struct crg_ep_cx *)crg_udc->ep_cx.cpu_addr +
			  (udc_ep->dci - 2);
		memset(p_ep_cx, 0, sizeof(*p_ep_cx));
	}

	/* crg_udc_req_done() drops the lock during giveback. All endpoint
	 * state has to be finalized before that can happen.
	 */
	crg_udc_ep_nuke(udc_ep, -ESHUTDOWN);
	ret = 0;
	goto out;

disable_failed:
	/*
	 * usb_ep_disable() may be called with IRQs disabled, and a gadget may
	 * release its requests as soon as this call returns. A background
	 * reset alone cannot make the outstanding DMA buffers safe to free.
	 * Block the endpoint first, then quiesce the entire controller now.
	 */
	udc_ep->disable_failed = true;
	udc_ep->halt_failed = true;
	dev_err(crg_udc->dev,
		"EP%d disable failed (%d); attempting controller reset\n",
		udc_ep->dci, ret);

	reset_generation = crg_udc->dma_reset_generation;
	ret = crg_udc_recover_endpoints(crg_udc, &flags);
	/*
	 * A successful SWRST can finish data endpoint teardown even if
	 * rebuilding EP0 or restarting the link subsequently fails. Report
	 * the endpoint result to the gadget core, not that later error.
	 * disable_depth excludes reconfiguration across recovery givebacks.
	 * A private DISABLED state alone is not evidence of DMA quiescence:
	 * failed resets also invalidate the software queues.
	 */
	if (ret && reset_generation != crg_udc->dma_reset_generation &&
	    !crg_udc->controller_recovering && !crg_udc->dma_quiesce_failed &&
	    !udc_ep->disable_failed && udc_ep->ep_state == EP_STATE_DISABLED &&
	    !udc_ep->desc && !udc_ep->comp_desc && list_empty(&udc_ep->queue)) {
		dev_dbg(crg_udc->dev,
			"EP%d disabled despite controller recovery error: %d\n",
			udc_ep->dci, ret);
		ret = 0;
	}

out:
	/*
	 * Requests removed and unmapped under udc_lock are committed to
	 * giveback. Callback lifetime accounting is independent of disable.
	 * Do not wait for callbacks that may be blocked on gadget locks.
	 */
	if (!ret && (!list_empty(&udc_ep->queue) ||
		     udc_ep->ep_state != EP_STATE_DISABLED))
		ret = -EBUSY;
	/*
	 * Keep logical teardown during an in-flight reset: its owner must
	 * finish the DMA stop and quarantined mappings remain protected.
	 * But do not hide a reset failure that has already been reported.
	 */
	if (udc_ep->disable_failed && crg_udc->dma_quiesce_failed) {
		if (!ret)
			ret = -EIO;
		/* Keep the public teardown debt separate from the hardware fence. */
		udc_ep->disable_error_pending = true;
	} else if (!ret) {
		udc_ep->disable_error_pending = false;
	}
	udc_ep->disable_depth--;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

static int crg_udc_ep_enable(struct usb_ep *ep,
			     const struct usb_endpoint_descriptor *desc)
{
	struct crg_udc_ep *udc_ep;
	struct crg_gadget_dev *crg_udc;
	size_t len;
	unsigned long flags;
	u32 ring_size;
	int ret;

	if (!ep || !desc || desc->bDescriptorType != USB_DT_ENDPOINT)
		return -EINVAL;
	udc_ep = container_of(ep, struct crg_udc_ep, usb_ep);
	if (udc_ep->dci == 0)
		return 0;
	crg_udc = udc_ep->crg_udc;

	ring_size = crg_udc_data_ring_size(desc);
	if (!ring_size)
		return -EINVAL;
	len = ring_size * sizeof(struct crg_transfer_trb);

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!crg_udc_gadget_ready(crg_udc) ||
	    crg_udc->bus_reset_pending || crg_udc->port_reset_pending) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (udc_ep->disable_depth || udc_ep->disable_failed ||
	    !list_empty(&udc_ep->queue) || udc_ep->ep_state != EP_STATE_DISABLED) {
		ret = -EBUSY;
		goto out;
	}
	/* Configuration is serialized by udc_lock until CONFIG_EP returns. */
	udc_ep->desc = desc;
	udc_ep->comp_desc = ep->comp_desc;
	ret = crg_udc_validate_ep_desc(udc_ep, desc);
	if (ret)
		goto err;

	/* Rings are allocated at probe, outside the atomic enable path. */
	if (!udc_ep->tran_ring_info.cpu_addr ||
	    udc_ep->tran_ring_info.len < len) {
		ret = -ENOMEM;
		goto err;
	}

	udc_ep->first_trb = udc_ep->tran_ring_info.cpu_addr;
	udc_ep->last_trb = udc_ep->first_trb + ring_size - 1;
	memset(udc_ep->first_trb, 0, len);
	dma_wmb();
	crg_udc_setup_link_trb(udc_ep->last_trb,
				 udc_ep->tran_ring_info.dma_addr);
	udc_ep->enq_pt = udc_ep->first_trb;
	udc_ep->deq_pt = udc_ep->first_trb;
	udc_ep->pcs = 1;
	udc_ep->tran_ring_full = false;
	ret = crg_udc_epcx_setup(udc_ep);
	if (ret)
		goto err;
	ret = crg_udc_issue_command(crg_udc, CRG_CMD_CONFIG_EP, BIT(udc_ep->dci), 0);
	if (ret)
		goto err;

	/*
	 * A completed disable may have emptied an older internal drain.
	 * Retire that drain only after CONFIG_EP succeeds. An in-flight
	 * public disable must still finish before a new configuration.
	 */
	udc_ep->drain_epoch++;
	udc_ep->nuking = 0;
	udc_ep->generation++;
	/* usb_ep.maxpacket must reflect the descriptor actually configured. */
	udc_ep->usb_ep.maxpacket = usb_endpoint_maxp(desc);
	udc_ep->wedge = false;
	udc_ep->halt_failed = false;
	udc_ep->disable_failed = false;
	/* The core dispatched enable after a completed public teardown. */
	udc_ep->disable_error_pending = false;
	udc_ep->dequeue_paused = false;
	udc_ep->ep_state = EP_STATE_RUNNING;
	goto out;

err:
	udc_ep->desc = NULL;
	udc_ep->comp_desc = NULL;
	/* Keep the preallocated ring for a later retry. */
	udc_ep->ep_state = EP_STATE_DISABLED;
out:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

/* A selective drain must also honour dequeue requests accepted during it. */
static struct crg_udc_request *
crg_udc_next_drain_request(struct crg_udc_ep *ep, bool published_only)
{
	struct crg_udc_request *req;

	list_for_each_entry(req, &ep->queue, queue)
		if (!published_only || req->first_trb || req->cancel_pending)
			return req;

	return NULL;
}

/* Called with udc_lock held; each giveback claims one queue entry. */
static void crg_udc_drain_requests(struct crg_udc_ep *ep, int status,
				   bool published_only)
{
	struct crg_udc_request *req;
	u32 epoch = ep->drain_epoch;

	ep->nuking++;
	while (epoch == ep->drain_epoch) {
		req = crg_udc_next_drain_request(ep, published_only);
		if (!req)
			break;
		crg_udc_req_done(ep, req, status);
	}
	/* Do not alter the counter of a new endpoint configuration. */
	if (epoch == ep->drain_epoch)
		ep->nuking--;
}

void crg_udc_ep_nuke(struct crg_udc_ep *udc_ep, int status)
{
	/* A reset may supersede a partial HALT drain during giveback. */
	crg_udc_drain_requests(udc_ep, status, false);
}

/* The CPU page list stays intact even if dma_map_sgtable() merges entries. */
static size_t crg_udc_copy_bounce_pages(struct crg_udc_bounce *bounce,
				       struct usb_request *req, size_t len)
{
	bool to_bounce = bounce->dir == DMA_TO_DEVICE;
	struct sg_mapping_iter miter;
	struct page *page;
	unsigned int sg_flags = to_bounce ? SG_MITER_FROM_SG : SG_MITER_TO_SG;
	size_t done = 0;

	if (req->num_sgs)
		sg_miter_start(&miter, req->sg, req->num_sgs,
			       SG_MITER_ATOMIC | sg_flags);

	list_for_each_entry(page, &bounce->pages, lru) {
		size_t count = min_t(size_t, PAGE_SIZE, len - done);
		size_t offset = 0;
		void *vaddr;

		if (!count)
			break;

		vaddr = kmap_local_page(page);
		if (req->num_sgs) {
			while (offset < count && sg_miter_next(&miter)) {
				size_t chunk = min(miter.length, count - offset);

				if (to_bounce)
					memcpy(vaddr + offset, miter.addr, chunk);
				else
					memcpy(miter.addr, vaddr + offset, chunk);
				miter.consumed = chunk;
				offset += chunk;
			}
			sg_miter_stop(&miter);
		} else {
			if (to_bounce)
				memcpy(vaddr, req->buf + done, count);
			else
				memcpy(req->buf + done, vaddr, count);
			offset = count;
		}
		kunmap_local(vaddr);

		done += offset;
		if (offset != count)
			break;
	}
	return done;
}

static int crg_udc_bounce_map_pages(struct device *dev,
				   struct crg_udc_bounce *bounce,
				   struct usb_request *req, gfp_t gfp)
{
	unsigned int nr_pages = DIV_ROUND_UP_ULL(req->length, PAGE_SIZE);
	size_t remaining = req->length;
	struct scatterlist *sg;
	unsigned int i;
	int ret;

	if (bounce->dir == DMA_FROM_DEVICE)
		gfp |= __GFP_ZERO;
	ret = sg_alloc_table(&bounce->sgt, nr_pages, gfp);
	if (ret)
		return ret;

	for_each_sgtable_sg(&bounce->sgt, sg, i) {
		size_t len = min_t(size_t, remaining, PAGE_SIZE);
		struct page *page = alloc_page(gfp);

		if (!page)
			return -ENOMEM;

		list_add_tail(&page->lru, &bounce->pages);
		sg_set_page(sg, page, len, 0);
		remaining -= len;
	}

	if (bounce->dir == DMA_TO_DEVICE &&
	    crg_udc_copy_bounce_pages(bounce, req, req->length) != req->length)
		return -EINVAL;

	return dma_map_sgtable(dev, &bounce->sgt, bounce->dir, 0);
}

static int crg_udc_bounce_map_ep0(struct device *dev,
				 struct crg_udc_bounce *bounce,
				 struct usb_request *req, gfp_t gfp)
{
	bounce->buf = kzalloc(req->length, gfp);
	if (!bounce->buf)
		return -ENOMEM;

	if (bounce->dir == DMA_TO_DEVICE)
		memcpy(bounce->buf, req->buf, req->length);

	bounce->dma = dma_map_single(dev, bounce->buf, bounce->len, bounce->dir);
	return dma_mapping_error(dev, bounce->dma) ? -EIO : 0;
}

int crg_udc_bounce_map_request(struct crg_udc_ep *udc_ep,
			       struct crg_udc_request *udc_req,
			       enum dma_data_direction dir, gfp_t gfp)
{
	struct device *dev = udc_ep->crg_udc->dev;
	struct usb_request *req = &udc_req->usb_req;
	struct crg_udc_bounce *bounce;
	int nents, ret;

	if (!req->length)
		return 0;
	if (udc_req->bounce)
		return -EBUSY;

	/* CPU copies require buffers the UDC is allowed to access. */
	if (req->sg_was_mapped || req->dma_mapped)
		return -EOPNOTSUPP;
	if (req->num_sgs) {
		if (!req->sg)
			return -EINVAL;
		nents = sg_nents_for_len(req->sg, req->length);
		if (nents < 0 || nents > req->num_sgs)
			return -EINVAL;
	} else if (!req->buf) {
		return -EINVAL;
	}

	bounce = kzalloc_obj(*bounce, gfp);
	if (!bounce)
		return -ENOMEM;
	INIT_LIST_HEAD(&bounce->pages);
	bounce->dir = dir;
	bounce->len = req->length;
	udc_req->bounce = bounce;

	if (udc_ep->dci)
		ret = crg_udc_bounce_map_pages(dev, bounce, req, gfp);
	else
		ret = crg_udc_bounce_map_ep0(dev, bounce, req, gfp);

	if (ret) {
		crg_udc_unmap_request(udc_ep, udc_req, 0);
		return ret;
	}

	bounce->mapped = true;
	return 0;
}

/* A reset or potential link loss may trigger gadget teardown. */
static bool crg_udc_port_teardown_pending(const struct crg_gadget_dev *udc,
					  u32 events)
{
	return udc->port_reset_pending ||
	       ((events | udc->deferred_port_events) &
		(CRG_U3DC_PORTSC_CSC | CRG_U3DC_PORTSC_PPC));
}

/* No new buffer preparation across a pending or active gadget teardown. */
static bool crg_udc_queue_blocked(const struct crg_gadget_dev *udc)
{
	return !crg_udc_gadget_ready(udc) || udc->bus_reset_pending ||
	       udc->restart_after_reset || udc->reset_callback_active ||
	       udc->disconnect_callback_active ||
	       crg_udc_port_teardown_pending(udc, 0);
}

static int crg_udc_ep_queue(struct usb_ep *_ep, struct usb_request *_req,
			    gfp_t gfp_flags)
{
	struct crg_udc_request *udc_req_ptr;
	struct crg_udc_ep *udc_ep_ptr;
	struct crg_gadget_dev *crg_udc;
	enum dma_data_direction dma_data_dir;
	const struct usb_endpoint_descriptor *desc;
	unsigned long flags;
	int status;
	bool is_sg;
	u8 setup_tag;
	enum crg_setup_status setup_status = WAIT_FOR_SETUP;
	u32 generation;

	if (!_ep || !_req)
		return -EINVAL;

	udc_req_ptr = container_of(_req, struct crg_udc_request, usb_req);
	udc_ep_ptr = container_of(_ep, struct crg_udc_ep, usb_ep);
	crg_udc = udc_ep_ptr->crg_udc;
	is_sg = _req->num_sgs != 0 && _req->length != 0;

	if (is_sg && !_req->sg)
		return -EINVAL;
	if (_req->stream_id)
		return -EOPNOTSUPP;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	/*
	 * A completion callback for an aborted EP0 transfer may requeue the
	 * same request. Reject EP0 requests while the previous control
	 * transfer is being aborted or EP0 is in an error state. EP0 becomes
	 * available again only after the new SETUP has been accepted and
	 * the EP0 transfer ring has been successfully reinitialized.
	 */
	if (udc_ep_ptr->dci == 0 &&
	    (crg_udc->ep0_state != EP0_STATE_IDLE || crg_udc->pending_setup_valid)) {
		status = -ECONNRESET;
		goto unlock;
	}
	if (udc_req_ptr->free_pending || udc_req_ptr->mapping ||
	    !udc_ep_ptr->first_trb || !_req->complete ||
	    (_req->length && !is_sg && !_req->buf) ||
	    !list_empty(&udc_req_ptr->queue)) {
		status = -EINVAL;
		goto unlock;
	}
	/*
	 * pullup(false) stops RUN without necessarily changing the EP
	 * generation. Do not accept requests into a stopped USB session.
	 */
	if (crg_udc_queue_blocked(crg_udc)) {
		status = -ESHUTDOWN;
		goto unlock;
	}
	if (!udc_ep_ptr->desc) {
		status = -EINVAL;
		goto unlock;
	}
	desc = udc_ep_ptr->desc;
	if (!crg_udc_ep_can_queue(udc_ep_ptr)) {
		status = -ESHUTDOWN;
		goto unlock;
	}
	setup_tag = crg_udc->setup_tag;
	if (udc_ep_ptr->dci == 0)
		setup_status = crg_udc->setup_status;
	generation = udc_ep_ptr->generation;

	if (usb_endpoint_xfer_control(desc) && is_sg) {
		status = -EOPNOTSUPP;
		goto unlock;
	}

	if (usb_endpoint_xfer_control(desc) && !_req->length) {
		if (crg_udc->setup_status == SETUP_PKT_PROCESS_IN_PROGRESS) {
			/* Only a control request without DATA needs STATUS now. */
			crg_udc_clear_req_container(udc_req_ptr);
			crg_udc->setup_status = STATUS_STAGE_XFER;
			status = crg_udc_build_ep0_status(udc_ep_ptr, false,
						 -EINPROGRESS, udc_req_ptr, 0, 0);
			if (status)
				crg_udc->setup_status = SETUP_PKT_PROCESS_IN_PROGRESS;
			goto unlock;
		}
		/* A zero-length DATA stage still needs a DATA-stage TRB. */
		if (crg_udc->setup_status != DATA_STAGE_XFER &&
		    crg_udc->setup_status != DATA_STAGE_RECV) {
			status = -EINVAL;
			goto unlock;
		}
	}

	if (usb_endpoint_xfer_control(desc)) {
		if (crg_udc->setup_status == DATA_STAGE_XFER) {
			dma_data_dir = DMA_TO_DEVICE;
		} else if (crg_udc->setup_status == DATA_STAGE_RECV) {
			dma_data_dir = DMA_FROM_DEVICE;
		} else {
			status = -EINVAL;
			goto unlock;
		}
	} else {
		dma_data_dir = usb_endpoint_dir_in(desc) ?
				       DMA_TO_DEVICE :
				       DMA_FROM_DEVICE;
	}
	udc_req_ptr->mapping = true;
	crg_udc->queueing++;
	if (!udc_ep_ptr->dci)
		crg_udc->ep0_queueing++;
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

	crg_udc_clear_req_container(udc_req_ptr);

	status = crg_udc_bounce_map_request(udc_ep_ptr, udc_req_ptr,
					   dma_data_dir, gfp_flags);
	if (status)
		goto out_queueing;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (udc_ep_ptr->desc != desc || !udc_req_ptr->usb_req.complete ||
	    !list_empty(&udc_req_ptr->queue) ||
	    crg_udc_queue_blocked(crg_udc) ||
	    !crg_udc_ep_can_queue(udc_ep_ptr) ||
	    udc_ep_ptr->generation != generation ||
	    (udc_ep_ptr->dci == 0 &&
	     (crg_udc->ep0_state != EP0_STATE_IDLE ||
	      crg_udc->pending_setup_valid ||
	      crg_udc->setup_status != setup_status ||
	      crg_udc->setup_tag != setup_tag))) {
		status = -ESHUTDOWN;
		spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
		goto unmap;
	}

	_req->status = -EINPROGRESS;
	_req->actual = 0;

	/* A halted or temporarily stopped endpoint may accept requests,
	 * but no TRBs may be published until it resumes.
	 */
	status = 0;
	if (udc_ep_ptr->ep_state == EP_STATE_RUNNING &&
	    !test_bit(udc_ep_ptr->dci, &crg_udc->deferred_trb_retries) &&
	    !udc_ep_ptr->tran_ring_full &&
	    (list_empty(&udc_ep_ptr->queue) ||
	     list_last_entry(&udc_ep_ptr->queue, struct crg_udc_request,
			     queue)->all_trbs_queued))
		status = crg_udc_build_td(udc_ep_ptr, udc_req_ptr);

	if (udc_ep_ptr->dci && (status == -ENOSPC || status == -EBUSY)) {
		udc_ep_ptr->tran_ring_full = true;
		status = 0;
	}
	if (!status) {
		list_add_tail(&udc_req_ptr->queue, &udc_ep_ptr->queue);
		if (udc_ep_ptr->dci && !udc_req_ptr->all_trbs_queued && !udc_ep_ptr->pending)
			udc_ep_ptr->pending = udc_req_ptr;
		goto out_locked;
	}
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);

unmap:
	crg_udc_unmap_request(udc_ep_ptr, udc_req_ptr, 0);
out_queueing:
	spin_lock_irqsave(&crg_udc->udc_lock, flags);
out_locked:
	udc_req_ptr->mapping = false;
	if (!udc_ep_ptr->dci)
		crg_udc->ep0_queueing--;
	crg_udc->queueing--;
	if (!crg_udc->queueing) {
		if (crg_udc->gadget_stopping || crg_udc->suspended ||
		    crg_udc->shutting_down)
			wake_up(&crg_udc->teardown_wait);
		/* A pending reset/disconnect may have deferred notification
		 * until all unlocked buffer preparation has finished.
		 */
		crg_udc_kick_reset_work(crg_udc);
	}
unlock:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return status;
}

static int crg_udc_ep_set_halt_common(struct usb_ep *_ep, int value, bool wedge)
{
	struct crg_udc_ep *ep;
	struct crg_gadget_dev *crg_udc;
	unsigned long flags;
	bool was_wedged;
	int ret;

	if (!_ep)
		return -EINVAL;

	ep = container_of(_ep, struct crg_udc_ep, usb_ep);
	crg_udc = ep->crg_udc;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!ep->desc) {
		ret = -EINVAL;
		goto out;
	}
	/* A failed HALT/STOP with queued requests needs deferred recovery. */
	if (value && !ep->halt_failed && usb_endpoint_dir_in(ep->desc) &&
	    !list_empty(&ep->queue)) {
		if (!wedge)
			dev_err(crg_udc->dev, "set_halt: list not empty\n");
		ret = -EAGAIN;
		goto out;
	}

	was_wedged = ep->wedge;
	if (wedge)
		ep->wedge = true;
	ret = crg_udc_ep_halt(ep, value, true);
	if (wedge && ret)
		ep->wedge = was_wedged;
out:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
	return ret;
}

static int crg_udc_ep_set_halt(struct usb_ep *ep, int value)
{
	return crg_udc_ep_set_halt_common(ep, value, false);
}

static int crg_udc_ep_set_wedge(struct usb_ep *ep)
{
	return crg_udc_ep_set_halt_common(ep, 1, true);
}

/* Encode the DMA dequeue pointer in the device-visible endpoint context. */
static void crg_udc_epcx_write_dqptr(struct crg_ep_cx *epcx,
				   dma_addr_t dma, u8 cycle)
{
	u32 dw = lower_32_bits(dma) & EP_CX_TR_DQPT_LO_MASK;

	FIELD_MODIFY(EP_CX_DEQ_CYC_STATE_MASK, &dw, cycle);
	epcx->dw2 = cpu_to_le32(dw);
	epcx->dw3 = cpu_to_le32(upper_32_bits(dma));
}

static int crg_udc_epcx_setup(struct crg_udc_ep *udc_ep)
{
	struct crg_gadget_dev *crg_udc = udc_ep->crg_udc;
	const struct usb_endpoint_descriptor *desc = udc_ep->desc;
	const struct usb_ss_ep_comp_descriptor *comp_desc = udc_ep->comp_desc;
	u8 dci = udc_ep->dci;
	struct crg_ep_cx *epcx = crg_udc->ep_cx.cpu_addr;
	enum crg_ep_type ep_type;
	u16 maxburst = 0;
	u8 maxstreams = 0;
	u16 maxsize;
	u32 dw;

	epcx += dci - 2;
	/* corigine gadget dir should be opposite to host dir */
	if (usb_endpoint_dir_out(desc))
		ep_type = usb_endpoint_type(desc) + EP_TYPE_INVALID2;
	else
		ep_type = usb_endpoint_type(desc);

	maxsize = usb_endpoint_maxp(desc) & 0x07ff;

	if (crg_udc->gadget.speed >= USB_SPEED_SUPER) {
		if (!comp_desc)
			return -EINVAL;
		maxburst = comp_desc->bMaxBurst;

		if (usb_endpoint_xfer_bulk(udc_ep->desc))
			maxstreams = comp_desc->bmAttributes & 0x1f;

	} else if ((crg_udc->gadget.speed == USB_SPEED_HIGH ||
		    crg_udc->gadget.speed == USB_SPEED_FULL) &&
		   (usb_endpoint_xfer_int(udc_ep->desc) ||
		    usb_endpoint_xfer_isoc(udc_ep->desc))) {
		if (crg_udc->gadget.speed == USB_SPEED_HIGH)
			maxburst = usb_endpoint_maxp_mult(desc) - 1;
		if (maxburst == 0x3) {
			dev_err(crg_udc->dev, "invalid maxburst\n");
			maxburst = 0x2;
		}
	}

	/* fill ep_dw0 */
	dw = 0;
	FIELD_MODIFY(EP_CX_LOGICAL_EP_NUM_MASK, &dw, udc_ep->dci / 2);
	FIELD_MODIFY(EP_CX_INTERVAL_MASK, &dw, desc->bInterval);
	if (maxstreams) {
		dev_err(crg_udc->dev, "maxstream=%d is not expected\n",
			maxstreams);
	}
	epcx->dw0 = cpu_to_le32(dw);

	/* fill ep_dw1 */
	dw = 0;
	FIELD_MODIFY(EP_CX_EP_TYPE_MASK, &dw, ep_type);
	FIELD_MODIFY(EP_CX_MAX_PACKET_SIZE_MASK, &dw, maxsize);
	FIELD_MODIFY(EP_CX_MAX_BURST_SIZE_MASK, &dw, maxburst);
	epcx->dw1 = cpu_to_le32(dw);

	crg_udc_epcx_write_dqptr(epcx, udc_ep->tran_ring_info.dma_addr,
				udc_ep->pcs);
	/* Ensure that epcx is updated */
	dma_wmb();
	return 0;
}

/* Read the next hardware TRB and its cycle after endpoint DMA has stopped. */
static struct crg_transfer_trb *crg_udc_epcx_get_dqptr(struct crg_udc_ep *ep,
						      u8 *cycle)
{
	struct crg_ep_cx *epcx = ep->crg_udc->ep_cx.cpu_addr;
	struct crg_transfer_trb *trb;
	u64 addr;
	u32 low;

	epcx += ep->dci - 2;
	dma_rmb();
	low = le32_to_cpu(epcx->dw2);
	addr = ((u64)le32_to_cpu(epcx->dw3) << 32) |
	       (low & EP_CX_TR_DQPT_LO_MASK);
	if (addr != (dma_addr_t)addr)
		return NULL;
	trb = crg_udc_tran_trb_dma_to_virt(ep, addr);
	if (!trb)
		return NULL;

	*cycle = FIELD_GET(EP_CX_DEQ_CYC_STATE_MASK, low);
	if (trb == ep->last_trb) {
		*cycle ^= FIELD_GET(TRB_LINK_TOGGLE_CYCLE_MASK, le32_to_cpu(trb->dw3));
		trb = ep->first_trb;
	}
	return trb;
}

static int crg_udc_epcx_set_dqptr(struct crg_udc_ep *udc_ep,
				  struct crg_transfer_trb *trb, u8 cycle)
{
	struct crg_gadget_dev *crg_udc = udc_ep->crg_udc;
	u8 dci = udc_ep->dci;
	struct crg_ep_cx *epcx;
	dma_addr_t dqptaddr;

	if (dci < 2 || dci >= CRG_NUM_EP_CX) {
		dev_err(crg_udc->dev, "invalid DCI %u for dequeue pointer\n", dci);
		return -EINVAL;
	}

	epcx = (struct crg_ep_cx *)crg_udc->ep_cx.cpu_addr + (dci - 2);
	dqptaddr = crg_udc_tran_trb_virt_to_dma(udc_ep, trb);

	if (dqptaddr == DMA_MAPPING_ERROR)
		return -EINVAL;

	crg_udc_epcx_write_dqptr(epcx, dqptaddr, cycle);
	/* Ensure that dqptr is updated */
	dma_wmb();

	return crg_udc_issue_command(crg_udc, CRG_CMD_SET_TR_DQPTR, BIT(dci), 0);
}

void crg_udc_free_request(struct usb_ep *_ep, struct usb_request *_req)
{
	struct crg_udc_request *req;
	struct crg_udc_ep *ep;
	unsigned long flags;

	if (!_ep || !_req)
		return;

	ep = container_of(_ep, struct crg_udc_ep, usb_ep);
	req = container_of(_req, struct crg_udc_request, usb_req);
	spin_lock_irqsave(&ep->crg_udc->udc_lock, flags);
	trace_crg_udc_free_request(ep, req);

	if (req->mapping || !list_empty(&req->queue) || req->bounce) {
		dev_err_ratelimited(ep->crg_udc->dev, "freeing active request on %s\n",
				    _ep->name);
	} else if (req->givebacks) {
		/* The callback itself may be the caller. Never wait for it. */
		req->free_pending = true;
	} else {
		kfree(req);
	}
	spin_unlock_irqrestore(&ep->crg_udc->udc_lock, flags);
}

static int crg_udc_queue_trbs(struct crg_udc_ep *udc_ep_ptr,
			      struct crg_udc_request *udc_req_ptr, bool b_isoc,
			      u32 xfer_ring_size, u32 num_trbs_needed,
			      u64 buffer_length)
{
	struct crg_gadget_dev *crg_udc = udc_ep_ptr->crg_udc;
	struct crg_transfer_trb *p_xfer_ring = udc_ep_ptr->first_trb;
	struct crg_transfer_trb *enq_pt = udc_ep_ptr->enq_pt;
	struct usb_request *usb_req = &udc_req_ptr->usb_req;
	/* Plan the whole TD before touching hardware-visible TRBs. */
	struct {
		dma_addr_t dma;
		u32 len;
	} plan[32];
	struct crg_udc_request sg_cursor = {
		.bounce = udc_req_ptr->bounce,
		.sg = udc_req_ptr->sg,
		.sg_index = udc_req_ptr->sg_index,
		.sg_offset = udc_req_ptr->sg_offset,
	};
	u64 remaining = buffer_length;
	u32 num_trbs_ava, count, i;
	u32 td_trbs, td_size, td_bytes, td_done = 0;
	u32 td_start_offset = usb_req->length - buffer_length;
	bool need_zlp = false;
	bool is_sg = udc_req_ptr->bounce && udc_req_ptr->bounce->sgt.nents;
	u8 original_pcs = udc_ep_ptr->pcs;

	if (!udc_ep_ptr->usb_ep.maxpacket)
		return -EINVAL;

	if (!b_isoc && usb_req->zero && usb_req->length &&
	    !(usb_req->length % udc_ep_ptr->usb_ep.maxpacket))
		need_zlp = true;

	if (!num_trbs_needed)
		return -EINVAL;

	/* TD_SIZE is five bits. A request may span multiple 32-TRB TDs. */
	td_trbs = min_t(u32, num_trbs_needed, ARRAY_SIZE(plan));
	num_trbs_ava = crg_udc_room_on_ring(xfer_ring_size,
					    p_xfer_ring, udc_ep_ptr->enq_pt,
					    udc_ep_ptr->deq_pt);

	if (num_trbs_ava < td_trbs) {
		if (b_isoc)
			return -EBUSY;
		trace_crg_udc_no_room_on_ring(
			"deferring TRBs to next doorbell");
		count = num_trbs_ava;
		need_zlp = false;
	} else {
		count = td_trbs;
	}

	if (!count) {
		/* There really is no room, not a malformed SG list. */
		udc_ep_ptr->tran_ring_full = true;
		return -ENOSPC;
	}

	/* Preflight all buffers, including every SG boundary.  No request SG
	 * state or hardware ring state changes if any entry is invalid.
	 */
	if (is_sg && !sg_cursor.sg && crg_udc_sg_init(&sg_cursor))
		return -EINVAL;

	for (i = 0; i < count; i++) {
		dma_addr_t dma;
		u32 len, sg_len = 0;

		if (is_sg) {
			if (!crg_udc_sg_current(&sg_cursor, &dma, &sg_len) ||
			    !sg_len || dma_mapping_error(crg_udc->dev, dma))
				return -EINVAL;
			len = min_t(u64, remaining,
					min_t(u32, sg_len,
						crg_udc_trb_chunk_len(dma, remaining)));
		} else {
			if (remaining)
				return -EINVAL;
			dma = 0;
			len = crg_udc_trb_chunk_len(dma, remaining);
		}

		if (!len && remaining)
			return -EINVAL;
		if (is_sg && !crg_udc_sg_advance(&sg_cursor, len))
			return -EINVAL;

		plan[i].dma = dma;
		plan[i].len = len;
		remaining -= len;
	}

	/* All validation is complete.  The following loop cannot fail; the
	 * first TRB's cycle bit is published last, after the complete TD.
	 */
	td_bytes = buffer_length - remaining;
	remaining = buffer_length;
	for (i = 0; i < count; i++) {
		u32 trb_len = plan[i].len;
		bool chain_bit = i != count - 1;
		bool ioc = !chain_bit;
		bool short_pkt = usb_endpoint_dir_out(udc_ep_ptr->desc);

		remaining -= trb_len;
		td_done += trb_len;
		td_size = crg_udc_td_size(td_bytes, td_done,
					  udc_ep_ptr->usb_ep.maxpacket, !chain_bit);

		crg_udc_setup_trb(enq_pt, trb_len, plan[i].dma, td_size,
				  i == 0 ? (original_pcs ^ 1) : udc_ep_ptr->pcs,
				  b_isoc && i == 0 ? TRB_TYPE_XFER_DATA_ISOCH :
						     TRB_TYPE_XFER_NORMAL,
				  short_pkt, chain_bit, ioc,
				  !b_isoc && ioc && !remaining && need_zlp);

		trace_crg_udc_queue_trb(udc_ep_ptr, enq_pt);
		enq_pt++;

		if (enq_pt == udc_ep_ptr->last_trb) {
			dma_wmb();
			le32p_replace_bits(&enq_pt->dw3, udc_ep_ptr->pcs,
					   TRB_CYCLE_BIT_MASK);
			udc_ep_ptr->pcs ^= 1;
			enq_pt = udc_ep_ptr->first_trb;
		}
	}

	dma_wmb();
	le32p_replace_bits(&udc_ep_ptr->enq_pt->dw3, original_pcs,
			   TRB_CYCLE_BIT_MASK);

	/* Commit request bookkeeping only after publishing the whole TD. */
	udc_req_ptr->first_trb = udc_ep_ptr->enq_pt;
	udc_req_ptr->td_start_offset = td_start_offset;
	udc_ep_ptr->enq_pt = enq_pt;
	udc_ep_ptr->tran_ring_full = count == num_trbs_ava;
	udc_req_ptr->buff_len_left = remaining;
	udc_req_ptr->td_pending = true;
	udc_req_ptr->trbs_needed = remaining ? num_trbs_needed - count : 0;
	if (!remaining)
		udc_req_ptr->all_trbs_queued = true;
	if (is_sg) {
		udc_req_ptr->sg = sg_cursor.sg;
		udc_req_ptr->sg_index = sg_cursor.sg_index;
		udc_req_ptr->sg_offset = sg_cursor.sg_offset;
	}

	if (udc_ep_ptr->enq_pt == udc_ep_ptr->first_trb)
		udc_req_ptr->last_trb = udc_ep_ptr->last_trb - 1;
	else
		udc_req_ptr->last_trb = udc_ep_ptr->enq_pt - 1;

	return 0;
}

static int crg_udc_reinit(struct crg_gadget_dev *crg_udc, bool notify_reset)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	struct crg_udc_ep *ep;
	u32 i, irq_mask, tmp;
	int ret;

	if (crg_udc->shutting_down || crg_udc->gadget_stopping ||
	    crg_udc->suspended)
		return -ESHUTDOWN;
	if (crg_udc->controller_recovering)
		return -EBUSY;
	irq_mask = crg_udc_set_irq_mask(crg_udc, 0);
	crg_udc_recovery_begin(crg_udc);

	/* A newer bus reset invalidates any already-running reset worker. */
	crg_udc->bus_reset_generation++;
	crg_udc->bus_reset_pending = notify_reset;
	crg_udc->deferred_trb_retries = 0;
	/* Invalidate EP0 mappings belonging to the old bus state. */
	crg_udc->udc_ep[0].generation++;
	crg_udc->setup_status = WAIT_FOR_SETUP;
	crg_udc->device_state = USB_STATE_RECONNECTING;
	crg_udc->port_reset_pending = false;

	/*
	 * The controller datasheet defines EP Enabled only in bits 31:2
	 * (RW1C). Bits 1:0 are reserved and may read as nonzero (bit 0
	 * stayed set on AX3000), so neither write them nor wait for them
	 * to clear when disabling endpoints before DMA cleanup.
	 */
	tmp = readl(&uccr->ep_enable) & GENMASK(31, 2);
	writel(tmp, &uccr->ep_enable);
	if (readl_poll_timeout_atomic(&uccr->ep_enable, tmp,
				      !(tmp & GENMASK(31, 2)), 10, 10000)) {
		/* Still DMA-visible: only SWRST can safely release these TRBs. */
		dev_err(crg_udc->dev,
			"bus reset: EP_ENABLE did not clear (0x%x)\n", tmp);
		crg_udc->resetting = true;
		ret = -ETIMEDOUT;
		goto out;
	}

	/*
	 * Disabling an endpoint does not itself prove that DMA stopped.
	 * Before unmapping any requests, verify every data endpoint is idle.
	 */
	if (readl_poll_timeout_atomic(&uccr->ep_running, tmp,
					      !(tmp & GENMASK(CRG_NUM_EP_CX - 1, 2)),
					      10, 10000)) {
		dev_err(crg_udc->dev,
			"bus reset: EP_RUNNING did not clear (0x%x)\n", tmp);
		crg_udc->resetting = true;
		ret = -ETIMEDOUT;
		goto out;
	}

	/*
	 * No callbacks until every endpoint has been marked inactive.  When
	 * notifying composite, keep usb_ep.enabled and descriptors intact:
	 * its ->disable() callbacks must still reach usb_ep_disable().
	 */
	for (i = 2; i < CRG_NUM_EP_CX; i++) {
		ep = &crg_udc->udc_ep[i];
		crg_udc_invalidate_ep(ep);
		ep->disable_failed = false;
		if (!notify_reset) {
			ep->desc = NULL;
			ep->comp_desc = NULL;
		}
	}

	for (i = 2; i < CRG_NUM_EP_CX; i++)
		crg_udc_ep_nuke(&crg_udc->udc_ep[i], -ESHUTDOWN);

	/*
	 * Givebacks release udc_lock. A system suspend/shutdown may have
	 * taken ownership of the controller during that window.
	 */
	if (crg_udc->suspended || crg_udc->shutting_down || crg_udc->resetting) {
		ret = -ESHUTDOWN;
		goto out;
	}
	/* A gadget disconnect may have stopped RUN during giveback. */
	if (crg_udc->stopped_needs_reset) {
		ret = -ECONNRESET;
		goto out;
	}

	/* EP0 is reinitialized after the event ring has been drained. */
	if (crg_udc->dev_addr != 0) {
		u32 param0 = FIELD_PREP(CRG_CMD2_0_DEV_ADDR_MASK, 0);

		if (crg_udc_issue_command(crg_udc, CRG_CMD_SET_ADDR,
					  param0, 0)) {
			/* Cleanup must still run, but no new transfers may start. */
			crg_udc->resetting = true;
			ret = -EIO;
			goto out;
		}
		crg_udc->dev_addr = 0;
	}

	crg_udc_clear_portpm(crg_udc);
	crg_udc_set_irq_mask(crg_udc, irq_mask);
	ret = 0;
out:
	crg_udc_recovery_end(crg_udc);
	return ret;
}

int crg_udc_set_pullup(struct crg_gadget_dev *crg_udc, bool is_on)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	unsigned long flags;
	u32 val;
	int ret = 0;

	if (is_on) {
		if (crg_udc->controller_faulted || crg_udc->resetting ||
		    crg_udc->controller_recovering || crg_udc->bus_reset_pending ||
		    crg_udc->endpoint_recovery_pending || crg_udc->deferred_system_error ||
		    crg_udc->disconnect_pending || crg_udc->shutting_down ||
		    crg_udc->gadget_stopping || crg_udc->suspended ||
		    !crg_udc->async_callbacks)
			return 0;
		/* Do not expose a new session with a failed old public teardown. */
		if (crg_udc_disable_error_pending(crg_udc)) {
			dev_err(crg_udc->dev,
				"cannot reconnect: endpoint disable error not acknowledged\n");
			crg_udc->stopped_needs_reset = true;
			return -EIO;
		}
		if (crg_udc->stopped_needs_reset)
			return -ESHUTDOWN;
		/* Explicit pullup and resume also reach this RUN transition.
		 * Do not expose a stopped session until old activity finishes.
		 * The last operation will kick the existing restart worker.
		 */
		if (!(readl(&uccr->control) & CRG_U3DC_CTRL_RUN) &&
		    (crg_udc->gadget_callbacks_active || crg_udc->queueing ||
		     crg_udc->reset_callback_active || crg_udc->disconnect_callback_active)) {
			crg_udc->restart_after_reset = true;
			return 0;
		}
		/* Capture port events that arrive while INIT_EP0 runs. */
		val = readl(&uccr->config1);
		val |= (CRG_U3DC_CFG1_CSC_EVENT_EN |
			CRG_U3DC_CFG1_PEC_EVENT_EN |
			CRG_U3DC_CFG1_PPC_EVENT_EN |
			CRG_U3DC_CFG1_PRC_EVENT_EN |
			CRG_U3DC_CFG1_PLC_EVENT_EN |
			CRG_U3DC_CFG1_CEC_EVENT_EN);
		writel(val, &uccr->config1);

		crg_udc_set_irq_mask(crg_udc, crg_udc->init_ep0_pending ? 0 :
				     CRG_U3DC_CTRL_IRQ_MASK);
		/* Serialize the CONTROL update with hard IRQ source masking. */
		raw_spin_lock_irqsave(&crg_udc->irq_lock, flags);
		val = readl(&uccr->control);
		val |= CRG_U3DC_CTRL_RUN;
		crg_udc->hw_dma_armed = true;
		crg_udc->transfer_rings_live = true;
		writel(val, &uccr->control);
		raw_spin_unlock_irqrestore(&crg_udc->irq_lock, flags);

		/* The next command would overwrite the staged command's status. */
		if (crg_udc->init_ep0_pending)
			ret = crg_udc_finish_staged_ep0(crg_udc);
		if (!ret) {
			crg_udc_set_irq_mask(crg_udc, CRG_U3DC_CTRL_IRQ_MASK);
			crg_udc->link_restart_retried = false;
			return 0;
		}
		dev_err(crg_udc->dev, "staged INIT_EP0 failed: %d\n", ret);
		crg_udc->stopped_needs_reset = true;
	}

	crg_udc_set_irq_mask(crg_udc, 0);
	val = readl(&uccr->control);
	writel(val & ~CRG_U3DC_CTRL_RUN, &uccr->control);
	return ret;
}

void crg_udc_set_vbus_detect(struct crg_gadget_dev *crg_udc, bool enable)
{
	u32 val = readl(crg_udc->mmio_virt_base + CRG_UDC_VENDOR_REG);

	if (enable)
		val |= CRG_UDC_VBUS_DETECT;
	else
		val &= ~CRG_UDC_VBUS_DETECT;

	writel(val, crg_udc->mmio_virt_base + CRG_UDC_VENDOR_REG);
}

static bool crg_udc_sg_advance(struct crg_udc_request *udc_req, u32 bytes)
{
	struct scatterlist *sg = udc_req->sg;
	unsigned int i = udc_req->sg_index;

	while (bytes) {
		u32 len;

		if (!sg || i >= udc_req->bounce->sgt.nents)
			return false;

		len = sg_dma_len(sg);
		if (!len || udc_req->sg_offset == len) {
			sg = sg_next(sg);
			i++;
			udc_req->sg_offset = 0;
			continue;
		}

		len -= udc_req->sg_offset;
		if (bytes < len) {
			udc_req->sg_offset += bytes;
			bytes = 0;
			break;
		}

		bytes -= len;
		sg = sg_next(sg);
		i++;
		udc_req->sg_offset = 0;
	}

	udc_req->sg = sg;
	udc_req->sg_index = i;
	return true;
}

static bool crg_udc_sg_current(struct crg_udc_request *udc_req, dma_addr_t *dma,
			       u32 *len)
{
	struct scatterlist *sg = udc_req->sg;

	while (sg && udc_req->sg_index < udc_req->bounce->sgt.nents &&
	       !sg_dma_len(sg)) {
		sg = sg_next(sg);
		udc_req->sg_index++;
		udc_req->sg_offset = 0;
	}
	udc_req->sg = sg;

	if (!sg || udc_req->sg_index >= udc_req->bounce->sgt.nents)
		return false;

	if (udc_req->sg_offset >= sg_dma_len(sg))
		return false;

	*dma = sg_dma_address(sg) + udc_req->sg_offset;
	*len = sg_dma_len(sg) - udc_req->sg_offset;
	return true;
}

static int crg_udc_sg_init(struct crg_udc_request *udc_req)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sgtable_dma_sg(&udc_req->bounce->sgt, sg, i) {
		if (sg_dma_len(sg)) {
			udc_req->sg = sg;
			udc_req->sg_index = i;
			udc_req->sg_offset = 0;
			return 0;
		}
	}

	return -EINVAL;
}

/* Unmap before CPU access; quarantined buffers have no copy-back target. */
static void crg_udc_bounce_release(struct device *dev,
				   struct crg_udc_bounce *bounce,
				   struct usb_request *req, size_t received)
{
	struct page *page, *next;

	if (bounce->mapped) {
		if (bounce->buf)
			dma_unmap_single(dev, bounce->dma, bounce->len, bounce->dir);
		else
			dma_unmap_sgtable(dev, &bounce->sgt, bounce->dir, 0);
	}
	if (req && bounce->dir == DMA_FROM_DEVICE && received) {
		size_t len = min(received, bounce->len);

		if (bounce->buf) {
			memcpy(req->buf, bounce->buf, len);
		} else {
			size_t copied = crg_udc_copy_bounce_pages(bounce, req, len);

			if (copied != len) {
				req->status = -EFAULT;
				req->actual = copied;
			}
		}
	}
	list_for_each_entry_safe(page, next, &bounce->pages, lru) {
		list_del(&page->lru);
		__free_page(page);
	}
	sg_free_table(&bounce->sgt);
	kfree(bounce->buf);
	kfree(bounce);
}

/* Call only after hardware can no longer access the retained mappings. */
void crg_udc_release_quarantine(struct crg_gadget_dev *crg_udc)
{
	struct crg_udc_bounce *bounce, *next;

	list_for_each_entry_safe(bounce, next, &crg_udc->dma_quarantine,
				 quarantine) {
		list_del(&bounce->quarantine);
		crg_udc_bounce_release(crg_udc->dev, bounce, NULL, 0);
	}
}

void crg_udc_unmap_request(struct crg_udc_ep *udc_ep,
			   struct crg_udc_request *udc_req, size_t received)
{
	struct crg_udc_bounce *bounce = udc_req->bounce;

	if (!bounce)
		return;

	udc_req->bounce = NULL;
	crg_udc_bounce_release(udc_ep->crg_udc->dev, bounce,
			       &udc_req->usb_req, received);
}

static int crg_udc_validate_ep_desc(struct crg_udc_ep *udc_ep,
				    const struct usb_endpoint_descriptor *desc)
{
	const struct usb_ss_ep_comp_descriptor *comp = udc_ep->comp_desc;
	u16 maxpacket = usb_endpoint_maxp(desc);

	if (usb_endpoint_xfer_control(desc) || !maxpacket ||
	    maxpacket > CRG_MAX_PACKET_SIZE)
		return -EINVAL;

	if (crg_udc_index2dci(desc->bEndpointAddress) != udc_ep->dci)
		return -EINVAL;

	if (usb_endpoint_xfer_bulk(desc) && comp && usb_ss_max_streams(comp))
		return -EOPNOTSUPP;

	if (usb_endpoint_xfer_isoc(desc) && desc->bInterval == 0)
		return -EINVAL;

	if (udc_ep->crg_udc->gadget.speed >= USB_SPEED_SUPER) {
		if (!comp || comp->bMaxBurst > 15)
			return -EINVAL;
		if (usb_endpoint_xfer_isoc(desc) &&
		    ((comp->bmAttributes & 0x3) > 2))
			return -EINVAL;
	} else if (udc_ep->crg_udc->gadget.speed == USB_SPEED_HIGH) {
		if (desc->bInterval > 16 && (usb_endpoint_xfer_int(desc) ||
					     usb_endpoint_xfer_isoc(desc)))
			return -EINVAL;
		if (usb_endpoint_xfer_isoc(desc) &&
		    usb_endpoint_maxp_mult(desc) > 3)
			return -EINVAL;
	} else if (udc_ep->crg_udc->gadget.speed == USB_SPEED_FULL) {
		if (maxpacket > 64 && !usb_endpoint_xfer_isoc(desc))
			return -EINVAL;
		if (usb_endpoint_xfer_isoc(desc) && maxpacket > 1023)
			return -EINVAL;
	}

	return 0;
}

static bool crg_udc_vbus_connected(struct crg_gadget_dev *crg_udc)
{
	return !!(readl(&crg_udc->uccr->portsc) & CRG_U3DC_PORTSC_PP);
}

static void crg_ep_struct_setup(struct crg_gadget_dev *crg_udc, u32 dci,
				const char *name)
{
	struct crg_udc_ep *ep = &crg_udc->udc_ep[dci];

	ep->dci = dci;

	if (ep->dci > 1) {
		strscpy_pad(ep->name, name, sizeof(ep->name));
		ep->usb_ep.name = ep->name;

		ep->usb_ep.caps.type_iso = 1;
		ep->usb_ep.caps.type_bulk = 1;
		ep->usb_ep.caps.type_int = 1;
		if (ep->dci % 2)
			ep->usb_ep.caps.dir_out = 1;
		else
			ep->usb_ep.caps.dir_in = 1;
		usb_ep_set_maxpacket_limit(&ep->usb_ep, CRG_MAX_PACKET_SIZE);
	} else {
		strscpy(ep->name, "ep0", sizeof(ep->name));
		ep->usb_ep.name = ep->name;
		ep->usb_ep.maxpacket = 512;
		ep->usb_ep.caps.type_control = 1;
		ep->usb_ep.caps.dir_in = 1;
		ep->usb_ep.caps.dir_out = 1;
	}

	ep->usb_ep.ops = &crg_udc_ep_ops;
	ep->crg_udc = crg_udc;

	INIT_LIST_HEAD(&ep->queue);
	if (ep->dci > 1)
		list_add_tail(&ep->usb_ep.ep_list, &crg_udc->gadget.ep_list);
}

void crg_udc_reset_work(struct work_struct *work)
{
	struct crg_gadget_dev *crg_udc =
		container_of(work, struct crg_gadget_dev, udc_reset_work);
	struct usb_gadget_driver *driver;
	unsigned long flags;
	u32 generation;
	int i, ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (crg_udc_work_blocked(crg_udc))
		goto unlock;

	if (crg_udc->draining_events) {
		crg_udc->reset_work_deferred = true;
		goto unlock;
	}

	if (crg_udc->disconnect_pending) {
		/* Finish any outstanding recovery before notifying the gadget. */
		if (crg_udc->external_reset_pending ||
		    crg_udc->endpoint_recovery_pending)
			goto kick_recovery;

		/* Queues were drained even if DMA had to be quarantined. */
		crg_udc->bus_reset_pending = false;
		crg_udc_notify_disconnect(crg_udc, &flags);
		crg_udc->disconnect_pending = false;
		if (!crg_udc->shutting_down && !crg_udc->gadget_stopping &&
		    !crg_udc->suspended && !crg_udc->controller_recovering)
			crg_udc_restart_if_pending(crg_udc);
		goto kick_recovery;
	}
	if (crg_udc->resetting)
		goto unlock;
	generation = crg_udc->bus_reset_generation;
	/* A pending system error consumes the reset notification as disconnect. */
	driver = crg_udc->bus_reset_pending && crg_udc->async_callbacks &&
		 !crg_udc->deferred_system_error ? crg_udc->gadget_driver : NULL;
	if (driver) {
		crg_udc->reset_callback_active = true;
		spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
		usb_gadget_udc_reset(&crg_udc->gadget, driver);
		spin_lock_irqsave(&crg_udc->udc_lock, flags);
	}

	if (driver && generation == crg_udc->bus_reset_generation &&
	    crg_udc->bus_reset_pending) {
		/*
		 * DMA was stopped by crg_udc_reinit() before scheduling this work.
		 * Finalize private endpoint state under the generation check.
		 * Do not clear usb_ep.enabled for a function that has not called
		 * usb_ep_disable(): that would bypass its teardown.
		 */
		for (i = 2; i < CRG_NUM_EP_CX; i++) {
			struct crg_udc_ep *ep = &crg_udc->udc_ep[i];
			struct crg_ep_cx *epcx;

			if (ep->ep_state != EP_STATE_DISABLED)
				continue;

			if (READ_ONCE(ep->usb_ep.enabled))
				dev_warn(crg_udc->dev,
					 "EP%d remained enabled after gadget reset\n", i);
			if (!ep->desc && !ep->comp_desc)
				continue;
			epcx = (struct crg_ep_cx *)crg_udc->ep_cx.cpu_addr + (i - 2);
			crg_udc_invalidate_ep(ep);
			ep->desc = NULL;
			ep->comp_desc = NULL;
			ep->disable_failed = false;
			memset(epcx, 0, sizeof(*epcx));
		}
		if (!crg_udc->resetting)
			crg_udc->bus_reset_pending = false;
	}

	/*
	 * Keep port reset events deferred through endpoint cleanup, not just
	 * through the gadget callback. Replay after clearing the guard.
	 */
	if (driver)
		crg_udc->reset_callback_active = false;
	if (crg_udc->resetting || crg_udc->suspended || crg_udc->shutting_down ||
	    crg_udc->gadget_stopping || crg_udc->controller_recovering ||
	    crg_udc->disconnect_pending)
		goto kick_recovery;

	if (crg_udc->deferred_system_error) {
		crg_udc_handle_system_error(crg_udc, &flags);
		goto kick_recovery;
	}
	/* The IRQ thread could have started while the reset callback ran. */
	if (crg_udc->draining_events) {
		crg_udc->reset_work_deferred = true;
		goto unlock;
	}
	if (crg_udc->deferred_port_events || crg_udc->port_reset_pending) {
		ret = crg_udc_handle_port_status(crg_udc, &flags);
		if (ret) {
			if (ret != -ECONNRESET)
				dev_err(crg_udc->dev,
					"deferred port status failed: %d\n", ret);
			goto kick_recovery;
		}
	}
	ret = crg_udc_restart_if_pending(crg_udc);
	if (!ret)
		crg_udc_finish_reconnect(crg_udc, &flags);

kick_recovery:
	if (crg_udc->bus_reset_pending || crg_udc->external_reset_pending ||
	    crg_udc->endpoint_recovery_pending || crg_udc->disconnect_pending)
		crg_udc_kick_reset_work(crg_udc);
unlock:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
}

/*
 * Called with udc_lock held from the port IRQ or its retry worker.
 * The old bus-reset path may have failed to quiesce endpoint DMA.  Never
 * unmap requests or restart RUN based on a failed EP_ENABLE/EP_RUNNING
 * poll; SWRST must succeed and rebuild all rings first.
 *
 * A successful full reset invalidates the current PORTSC snapshot/event
 * ring, so callers must stop processing that event (-ECONNRESET).
 */
static int crg_udc_recover_port_failure(struct crg_gadget_dev *crg_udc,
					unsigned long *flags, bool notify_reset)
{
	int ret;

	if (crg_udc->controller_recovering || crg_udc->suspended ||
	    crg_udc->shutting_down || !crg_udc->gadget_driver)
		return -ESHUTDOWN;

	ret = crg_udc_recover_link(crg_udc, flags, notify_reset);
	return ret ?: -ECONNRESET;
}

/* Stop processing the old port event if reinitialization requires SWRST. */
static int crg_udc_reinit_port(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags, bool notify_reset)
{
	int ret = crg_udc_reinit(crg_udc, notify_reset);

	if (ret)
		dev_err(crg_udc->dev, "port reinit failed: %d\n", ret);
	if (ret == -ETIMEDOUT || ret == -EIO)
		return crg_udc_recover_port_failure(crg_udc, flags, notify_reset);
	if (!ret)
		crg_udc_kick_reset_work(crg_udc);
	return ret;
}

/* PRC is W1C at detection, not a completion notification. */
#define CRG_PORT_RESET_RETRY_MS 50
#define CRG_PORT_RESET_MAX_RETRIES 40

void crg_udc_port_retry_work(struct work_struct *work)
{
	struct crg_gadget_dev *crg_udc =
		container_of(to_delayed_work(work), struct crg_gadget_dev,
			     port_retry_work);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&crg_udc->udc_lock, flags);
	if (!crg_udc->port_reset_pending && !crg_udc->deferred_port_events)
		goto out;
	if (crg_udc->resetting || crg_udc->suspended ||
	    crg_udc->shutting_down || !crg_udc->pullup_on ||
	    !crg_udc->gadget_driver || !crg_udc->async_callbacks)
		goto out;
	/* A port timeout must not erase a pending disconnect notification. */
	if (crg_udc->deferred_system_error || crg_udc->disconnect_pending) {
		crg_udc_kick_reset_work(crg_udc);
		goto out;
	}
	/* Reset work replays deferred events after the callback. A controller
	 * reconstruction is different: retry once its register state is stable.
	 */
	if (crg_udc->draining_events || crg_udc->controller_recovering ||
	    crg_udc->reset_callback_active ||
	    crg_udc->gadget_callbacks_active ||
	    (crg_udc->queueing && crg_udc_port_teardown_pending(crg_udc, 0)) ||
	    (crg_udc->portsc_on_reconnecting && !crg_udc_is_event_rings_empty(crg_udc))) {
		mod_delayed_work(system_wq, &crg_udc->port_retry_work,
				 msecs_to_jiffies(CRG_PORT_RESET_RETRY_MS));
		goto out;
	}
	if (crg_udc->port_reset_pending &&
	    crg_udc->port_reset_retry_count++ >= CRG_PORT_RESET_MAX_RETRIES) {
		bool notify_reset = crg_udc->bus_reset_pending ||
				    crg_udc->device_state == USB_STATE_CONFIGURED;

		dev_err(crg_udc->dev,
			"port reset did not become ready; resetting controller\n");
		ret = crg_udc_recover_port_failure(crg_udc, &flags,
						   notify_reset);
		if (ret != -ECONNRESET)
			dev_err(crg_udc->dev,
				"port-reset recovery returned %d\n", ret);
		goto out;
	}
	ret = crg_udc_handle_port_status(crg_udc, &flags);
	if (!ret)
		crg_udc_finish_reconnect(crg_udc, &flags);
	else if (ret != -ECONNRESET)
		dev_dbg(crg_udc->dev, "port reset poll: %d\n", ret);
out:
	spin_unlock_irqrestore(&crg_udc->udc_lock, flags);
}

static void crg_udc_disconnect_link(struct crg_gadget_dev *crg_udc,
				    unsigned long *flags)
{
	bool notify = crg_udc->connected || crg_udc->bus_reset_pending;

	crg_udc->connected = false;
	crg_udc->bus_reset_pending = false;
	crg_udc->pending_setup_valid = false;
	crg_udc->device_state = USB_STATE_ATTACHED;
	crg_udc->gadget.speed = USB_SPEED_UNKNOWN;
	if (notify)
		crg_udc_notify_disconnect(crg_udc, flags);
}

void crg_udc_handle_system_error(struct crg_gadget_dev *crg_udc,
				 unsigned long *flags)
{
	u32 generation = crg_udc->udc_event[0].generation;

	/* Keep the gate set across the disconnect callback's lock drop. */
	crg_udc->deferred_system_error = true;
	if (crg_udc->reset_callback_active || crg_udc->gadget_callbacks_active ||
	    crg_udc->queueing)
		return;

	dev_err(crg_udc->dev, "controller system error\n");
	crg_udc_disconnect_link(crg_udc, flags);
	if (crg_udc->resetting || crg_udc->suspended || crg_udc->shutting_down ||
	    crg_udc->gadget_stopping || crg_udc->controller_recovering ||
	    generation != crg_udc->udc_event[0].generation)
		return;

	crg_udc_recover_link(crg_udc, flags, false);
}

static u32 crg_udc_read_port_status(struct crg_gadget_dev *crg_udc)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 status = readl(&uccr->portsc);

	trace_crg_udc_portsc(status);
	writel(status & CRG_U3DC_PORTSC_W1C_MASK, &uccr->portsc);
	if (status & CRG_U3DC_PORTSC_PRC) {
		/* A SETUP seen after this reset belongs to the new session. */
		crg_udc->pending_setup_valid = false;
		if (!crg_udc->port_reset_pending)
			crg_udc->port_reset_retry_count = 0;
		crg_udc->port_reset_pending = true;
	}

	return status;
}

static enum usb_device_speed crg_udc_portsc_speed(u32 portsc)
{
	switch (FIELD_GET(CRG_U3DC_PORTSC_SPEED_MASK, portsc)) {
	case CRG_U3DC_PORTSC_SPEED_SSP:
		return USB_SPEED_SUPER_PLUS;
	case CRG_U3DC_PORTSC_SPEED_SS:
		return USB_SPEED_SUPER;
	case CRG_U3DC_PORTSC_SPEED_HS:
		return USB_SPEED_HIGH;
	case CRG_U3DC_PORTSC_SPEED_FS:
		return USB_SPEED_FULL;
	case CRG_U3DC_PORTSC_SPEED_LS:
		return USB_SPEED_LOW;
	default:
		return USB_SPEED_UNKNOWN;
	}
}

static int crg_udc_port_link_up(struct crg_gadget_dev *crg_udc,
				unsigned long *flags,
				enum usb_device_speed speed)
{
	int ret;

	crg_udc->gadget.speed = speed;

	ret = crg_udc_update_ep0_maxpacketsize(crg_udc);
	if (ret) {
		dev_err(crg_udc->dev,
			"failed to configure EP0 maxpacket: %d\n", ret);
		return crg_udc_recover_port_failure(crg_udc, flags,
				crg_udc->bus_reset_pending ||
				crg_udc->device_state == USB_STATE_CONFIGURED);
	}

	crg_udc->connected = 1;

	if (crg_udc->device_state < USB_STATE_RECONNECTING)
		crg_udc_enable_setup(crg_udc);

	return 0;
}

int crg_udc_handle_port_status(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	bool was_connected = crg_udc->connected;
	u32 portsc_val;
	u32 tmp;
	enum usb_device_speed speed;
	int ret;

	if (crg_udc->resetting || crg_udc->suspended || crg_udc->shutting_down ||
	    crg_udc->gadget_stopping)
		return -ESHUTDOWN;

	if (crg_udc->portsc_on_reconnecting &&
	    !crg_udc_is_event_rings_empty(crg_udc))
		goto retry_port_status;

	portsc_val = crg_udc_read_port_status(crg_udc);
	/* Preserve acknowledged events until callbacks or SYS_ERR finish. */
	if (crg_udc->reset_callback_active || crg_udc->gadget_callbacks_active ||
	    (crg_udc->queueing && crg_udc_port_teardown_pending(crg_udc, portsc_val)) ||
	    crg_udc->controller_recovering || crg_udc->deferred_system_error ||
	    crg_udc->disconnect_pending) {
		crg_udc->deferred_port_events |=
			portsc_val & CRG_U3DC_PORTSC_W1C_MASK;
		crg_udc_kick_reset_work(crg_udc);
		goto retry_port_status;
	}

	portsc_val |= crg_udc->deferred_port_events;
	crg_udc->deferred_port_events = 0;
	crg_udc->portsc_on_reconnecting = false;

	/* Process link changes before any disconnect path can reset the UDC. */
	if (portsc_val & CRG_U3DC_PORTSC_PLC) {
		tmp = readl(&uccr->portsc);
		if (FIELD_GET(CRG_U3DC_PORTSC_PLS_MASK, tmp) == 0xf) {
			tmp &= ~CRG_U3DC_PORTSC_W1C_MASK;
			FIELD_MODIFY(CRG_U3DC_PORTSC_PLS_MASK, &tmp, 0x0);
			tmp |= CRG_U3DC_PORTSC_LWS;
			writel(tmp, &uccr->portsc);
		}
	}

	/* Retry even when no new W1C event was raised: PRC describes when
	 * the reset was detected, not when PED becomes ready.
	 */
	if (crg_udc->port_reset_pending) {
		tmp = readl(&uccr->portsc);
		if (tmp & CRG_U3DC_PORTSC_PRC) {
			dev_dbg(crg_udc->dev, "PRC is still set\n");
		} else if (tmp & CRG_U3DC_PORTSC_PR) {
			/* first port status change event for port reset */
			dev_dbg(crg_udc->dev,
				"PRC is not set, but PR is set\n");
		} else {
			if (FIELD_GET(CRG_U3DC_PORTSC_PLS_MASK, tmp) != 0 ||
			    !(tmp & CRG_U3DC_PORTSC_PED)) {
				dev_dbg(crg_udc->dev, "portsc=0x%x no PED\n",
					tmp);
				goto prc_done;
			}

			speed = crg_udc_portsc_speed(tmp);
			if (speed == USB_SPEED_UNKNOWN)
				goto prc_done;

			/* All prerequisites are met; the deferred reset is consumed. */
			crg_udc->port_reset_pending = false;

			if (crg_udc->device_state >= USB_STATE_DEFAULT ||
			    crg_udc->device_state == USB_STATE_RECONNECTING) {
				/*
				 * A single enumeration commonly involves two
				 * bus resets (an initial one, then another
				 * after SET_ADDRESS before SET_CONFIGURATION).
				 * By the second reset device_state is already
				 * USB_STATE_ADDRESS, which is >= DEFAULT but
				 * has no active configuration to tear down.
				 * Only notify composite when a configuration
				 * was actually active: otherwise this races
				 * with the SET_CONFIGURATION that's about to
				 * arrive, since the deferred work below can
				 * run after fsg_set_alt() has already raised
				 * its own FSG_STATE_CONFIG_CHANGE exception
				 * and reset_config()'s ->disable() would
				 * overwrite that exception's argument back to
				 * NULL before the function's thread consumes
				 * it, silently skipping the real enable.
				 */
				bool was_configured = crg_udc->bus_reset_pending ||
					crg_udc->device_state == USB_STATE_CONFIGURED;
				bool notify_reset = was_configured &&
					crg_udc->async_callbacks &&
					crg_udc->gadget_driver;

				ret = crg_udc_reinit_port(crg_udc, flags, notify_reset);
				if (ret)
					return ret;
			}

			ret = crg_udc_port_link_up(crg_udc, flags, speed);
			if (ret)
				return ret;
		}
	}
prc_done:
	/* handle Port Reset end */

	/* Port-enable and power changes can also complete initialization. */
	if (portsc_val & (CRG_U3DC_PORTSC_CSC |
			 CRG_U3DC_PORTSC_PEC |
			 CRG_U3DC_PORTSC_PPC)) {
		tmp = readl(&uccr->portsc);
		if ((tmp & (CRG_U3DC_PORTSC_CCS | CRG_U3DC_PORTSC_PP)) ==
		    (CRG_U3DC_PORTSC_CCS | CRG_U3DC_PORTSC_PP)) {
			/* A reset may have started since the first PORTSC read. */
			if (crg_udc->port_reset_pending ||
			    (tmp & (CRG_U3DC_PORTSC_PR | CRG_U3DC_PORTSC_PRC)))
				goto csc_done;
			if (FIELD_GET(CRG_U3DC_PORTSC_PLS_MASK, tmp) != 0 ||
			    (!(tmp & CRG_U3DC_PORTSC_PED)))
				goto csc_done;

			speed = crg_udc_portsc_speed(tmp);
			if (speed == USB_SPEED_UNKNOWN)
				goto csc_done;
			ret = crg_udc_port_link_up(crg_udc, flags, speed);
			if (ret)
				return ret;

		} else if (portsc_val & (CRG_U3DC_PORTSC_CSC |
					 CRG_U3DC_PORTSC_PPC)) {
			bool cable_connected;
			bool ccs_drop_ignore = false;

			if ((FIELD_GET(CRG_U3DC_PORTSC_PLS_MASK, tmp) == 0x0) &&
			    (FIELD_GET(CRG_U3DC_PORTSC_SPEED_MASK, tmp) <
			     CRG_U3DC_PORTSC_SPEED_SS)) {
				ccs_drop_ignore = true;
				dev_err(crg_udc->dev, "ccs glitch detect on HS/FS!\n");
			}

			cable_connected = crg_udc_vbus_connected(crg_udc);
			/* A missing port-power bit overrides the HS/FS CCS glitch rule. */
			if (cable_connected && ccs_drop_ignore)
				goto csc_done;

			/*
			 * A transient drop with VBUS present can carry a reset
			 * notification forward. Physical disconnect consumes it.
			 */
			if (!cable_connected ||
			    (was_connected && crg_udc->connected &&
			     !crg_udc->bus_reset_pending)) {
				u32 generation = crg_udc->udc_event[0].generation;

				crg_udc_disconnect_link(crg_udc, flags);
				if (crg_udc->resetting || crg_udc->suspended ||
				    crg_udc->shutting_down || crg_udc->gadget_stopping ||
				    crg_udc->controller_recovering ||
				    generation != crg_udc->udc_event[0].generation)
					return -ECONNRESET;

				if (crg_udc->connected)
					goto csc_done;

				cable_connected = crg_udc_vbus_connected(crg_udc);
			}

			if (cable_connected) {
				bool notify_reset = crg_udc->bus_reset_pending;

				crg_udc->connected = false;
				crg_udc->gadget.speed = USB_SPEED_UNKNOWN;
				crg_udc->pending_setup_valid = false;
				ret = crg_udc_reinit_port(crg_udc, flags, notify_reset);
				if (ret)
					return ret;
			} else {
				dev_dbg(crg_udc->dev,
					"cable disconnected, rst controller\n");
				/* Keep RUN and port interrupts enabled for the next cable. */
				crg_udc_recover_link(crg_udc, flags, false);
				return -ECONNRESET;
			}
		}
	}
csc_done:
retry_port_status:
	/* PED can become ready after PRC was acknowledged, without another IRQ. */
	if ((crg_udc->port_reset_pending || crg_udc->deferred_port_events) &&
	    !crg_udc->resetting && !crg_udc->shutting_down &&
	    !crg_udc->suspended && !crg_udc->gadget_stopping &&
	    crg_udc->pullup_on && crg_udc->gadget_driver &&
	    crg_udc->async_callbacks)
		mod_delayed_work(system_wq, &crg_udc->port_retry_work,
				 msecs_to_jiffies(CRG_PORT_RESET_RETRY_MS));
	return 0;
}

/*
 * A giveback drops udc_lock; its callback can reset, stall, or replace
 * the control transfer. Never advance an old EP0 transaction afterwards.
 */
static void crg_udc_ep0_complete_if_current(struct crg_gadget_dev *crg_udc,
					    struct crg_udc_ep *ep, u32 generation,
					    u32 event_generation, u8 setup_tag,
					    enum crg_setup_status setup_status)
{
	if (!crg_udc_gadget_ready(crg_udc) || crg_udc->bus_reset_pending ||
	    crg_udc->port_reset_pending ||
	    crg_udc->device_state == USB_STATE_RECONNECTING ||
	    crg_udc->ep0_state != EP0_STATE_IDLE ||
	    ep->ep_state != EP_STATE_RUNNING || ep->nuking || !ep->desc ||
	    !usb_endpoint_xfer_control(ep->desc) ||
	    ep->generation != generation ||
	    crg_udc->udc_event[0].generation != event_generation ||
	    crg_udc->setup_tag != setup_tag ||
	    crg_udc->setup_status != setup_status)
		return;

	crg_udc_ep0_req_complete(ep);
}

/* The controller skips the remainder of an isochronous TD on a missed
 * service interval. A later IOC may report the skipped tail; its residual
 * is not valid. Keep the entire TD reserved until the last TRB's event.
 */
static bool crg_udc_handle_missed_service(struct crg_udc_ep *ep,
					 struct crg_event_trb *event,
					 u16 code, bool *trbs_dequeued)
{
	struct crg_udc_request *req;
	struct crg_transfer_trb *trb;
	u32 len, residual;
	u64 actual;

	if (!ep->dci || !ep->desc || !usb_endpoint_xfer_isoc(ep->desc) ||
	    list_empty(&ep->queue))
		return false;

	req = list_first_entry(&ep->queue, struct crg_udc_request, queue);
	if (code != CMPL_CODE_MISSED_SERVICE_ERR &&
	    (code != CMPL_CODE_SUCCESS || !req->missed_service))
		return false;
	if (!req->td_pending || !req->first_trb || !req->last_trb ||
	    is_request_dequeued(ep, event))
		return false;

	trb = crg_udc_tran_trb_dma_to_virt(ep,
		(u64)le32_to_cpu(event->dw0) |
		((u64)le32_to_cpu(event->dw1) << 32));
	if (!trb || trb == ep->last_trb)
		return false;

	if (!req->missed_service) {
		len = FIELD_GET(TRB_TRANSFER_LEN_MASK, le32_to_cpu(trb->dw2));
		residual = FIELD_GET(EVE_TRB_TRAN_LEN_MASK,
				     le32_to_cpu(event->dw2));
		if (residual > len)
			return false;
		actual = (u64)crg_udc_actual_before(ep, req, trb) +
			 len - residual;
		req->usb_req.actual = min_t(u64, actual, req->usb_req.length);
		req->missed_service = true;
	}

	if (trb != req->last_trb)
		return true;

	/* The final event retires this TD, even for a multi-TD request. */
	req->missed_service = false;
	req->td_pending = false;
	*trbs_dequeued = true;
	crg_udc_advance_dequeue_pt(ep);
	crg_udc_req_done(ep, req, req->cancel_pending ? -ECONNRESET : -EXDEV);
	return true;
}

static int crg_udc_handle_xfer_event(struct crg_gadget_dev *crg_udc,
				     struct crg_event_trb *event)
{
	u32 dw3 = le32_to_cpu(event->dw3);
	u8 dci = FIELD_GET(EVE_TRB_ENDPOINT_ID_MASK, dw3);
	u16 comp_code =
		FIELD_GET(EVE_TRB_COMPL_CODE_MASK, le32_to_cpu(event->dw2));
	struct crg_udc_ep *udc_ep_ptr;
	struct crg_udc_request *udc_req_ptr;
	struct crg_transfer_trb *trb;
	bool trbs_dequeued = false;
	u32 ep_generation, event_generation;
	enum crg_setup_status setup_status = WAIT_FOR_SETUP;
	u8 setup_tag = 0;
	u32 residual;
	int status;

	if (dci >= CRG_NUM_EP_CX || dci == 1)
		return -EINVAL;

	udc_ep_ptr = &crg_udc->udc_ep[dci];
	ep_generation = udc_ep_ptr->generation;
	event_generation = crg_udc->udc_event[0].generation;
	if (dci == 0) {
		setup_tag = crg_udc->setup_tag;
		setup_status = crg_udc->setup_status;
	}
	/* Recovery owns the mappings while DMA state is uncertain. */
	if (crg_udc->endpoint_recovery_pending || crg_udc->deferred_system_error ||
	    crg_udc->disconnect_pending || crg_udc->port_reset_pending ||
	    udc_ep_ptr->halt_failed || udc_ep_ptr->nuking)
		return 0;
	if (!udc_ep_ptr->first_trb ||
	    crg_udc_get_ep_state(crg_udc, dci) == EP_STATE_DISABLED)
		return -ENODEV;

	/* EP0 transfer events from an abort must not affect the new ring. */
	if (dci == 0 && crg_udc->ep0_state != EP0_STATE_IDLE)
		return 0;

	if (crg_udc_handle_missed_service(udc_ep_ptr, event, comp_code,
					  &trbs_dequeued))
		goto retry_pending;

	if (comp_code != CMPL_CODE_STOPPED &&
	    comp_code != CMPL_CODE_STOPPED_LENGTH_INVALID &&
	    comp_code != CMPL_CODE_DISABLED &&
	    comp_code != CMPL_CODE_DISABLED_LENGTH_INVALID &&
	    comp_code != CMPL_CODE_HALTED &&
	    comp_code != CMPL_CODE_HALTED_LENGTH_INVALID &&
	    comp_code != CMPL_CODE_SETUP_TAG_MISMATCH) {
		/*
		 * Only live requests may advance the transfer-ring dequeue
		 * pointer. EP0 data and status requests both track their TRBs.
		 */
		if (list_empty(&udc_ep_ptr->queue) ||
		    is_request_dequeued(udc_ep_ptr, event))
			return 0;

		crg_udc_update_dequeue_pt(event, udc_ep_ptr);
	}

	switch (comp_code) {
	case CMPL_CODE_SUCCESS:
		trb = crg_udc_tran_trb_dma_to_virt(
			udc_ep_ptr,
			(u64)le32_to_cpu(event->dw0) |
				((u64)le32_to_cpu(event->dw1) << 32));
		if (!trb || list_empty(&udc_ep_ptr->queue))
			break;

		/*
		 * A control transfer has separate data-stage and status-stage
		 * TRBs.  The status request is an internal zero-length request
		 * and its successful completion must not go through
		 * crg_udc_build_td().  Doing that attempts to queue another
		 * control TD while the status request is already on the EP0
		 * software queue, leaving it stuck in -EINPROGRESS.  The next
		 * SETUP then sees a non-empty queue and enumeration fails.
		 */
		if (FIELD_GET(TRB_TYPE_MASK, le32_to_cpu(trb->dw3)) ==
		    TRB_TYPE_XFER_STATUS_STAGE) {
			if (dci) {
				dev_err(crg_udc->dev,
					"status-stage TRB on endpoint %u\n", dci);
				break;
			}
			udc_req_ptr = list_first_entry(&udc_ep_ptr->queue,
						       struct crg_udc_request, queue);
			udc_req_ptr->usb_req.actual = 0;
			status = 0;
			goto giveback;
		}

		if (!FIELD_GET(TRB_CHAIN_BIT_MASK, le32_to_cpu(trb->dw3))) {
			udc_req_ptr = list_first_entry(&udc_ep_ptr->queue,
						       struct crg_udc_request,
						       queue);
			trbs_dequeued = true;
			udc_req_ptr->td_pending = false;

			udc_req_ptr->usb_req.actual = udc_req_ptr->usb_req.length -
						     udc_req_ptr->buff_len_left;
			residual = FIELD_GET(EVE_TRB_TRAN_LEN_MASK, le32_to_cpu(event->dw2));
			if (residual <= udc_req_ptr->usb_req.actual)
				udc_req_ptr->usb_req.actual -= residual;

			if (udc_req_ptr->all_trbs_queued || udc_req_ptr->cancel_pending) {
				if (dci)
					crg_udc_advance_dequeue_pt(udc_ep_ptr);
				status = udc_req_ptr->cancel_pending ? -ECONNRESET : 0;
				goto giveback;
			} else if (dci) {
				/* The next TD can only be published once the ring runs. */
				udc_req_ptr->first_trb = NULL;
				udc_req_ptr->last_trb = NULL;
			} else if (crg_udc_gadget_ready(crg_udc)) {
				int ret;

				ret = crg_udc_build_td(udc_ep_ptr, udc_req_ptr);
				if (ret == -ENOSPC || ret == -EBUSY) {
					/* A previous TD completed, but this next TD
					 * could not yet be published. Retry later.
					 */
					udc_ep_ptr->tran_ring_full = true;
				} else if (ret) {
					udc_req_ptr->usb_req.actual =
						udc_req_ptr->usb_req.length -
						udc_req_ptr->buff_len_left;
					crg_udc_req_done(udc_ep_ptr, udc_req_ptr,
							 ret);
				}
			}
		}
		break;

	case CMPL_CODE_SHORT_PKT:
		if (list_empty(&udc_ep_ptr->queue))
			break;

		udc_req_ptr = list_first_entry(&udc_ep_ptr->queue,
					       struct crg_udc_request, queue);
		trb = crg_udc_tran_trb_dma_to_virt(
			udc_ep_ptr,
			(u64)le32_to_cpu(event->dw0) |
			((u64)le32_to_cpu(event->dw1) << 32));
		if (!trb)
			break;

		residual = FIELD_GET(EVE_TRB_TRAN_LEN_MASK,
				     le32_to_cpu(event->dw2));
		udc_req_ptr->usb_req.actual =
			crg_udc_actual_before(udc_ep_ptr, udc_req_ptr, trb) +
			FIELD_GET(TRB_TRANSFER_LEN_MASK,
					  le32_to_cpu(trb->dw2)) -
			min_t(u32, residual,
			      FIELD_GET(TRB_TRANSFER_LEN_MASK,
						le32_to_cpu(trb->dw2)));
		udc_req_ptr->usb_req.actual = min(udc_req_ptr->usb_req.actual,
						    udc_req_ptr->usb_req.length);

		/*
		 * Advance past the completed request before giveback drops
		 * udc_lock and a completion callback can modify the queue.
		 */
		crg_udc_advance_dequeue_pt(udc_ep_ptr);
		if (udc_req_ptr->cancel_pending)
			status = -ECONNRESET;
		else if (udc_req_ptr->usb_req.short_not_ok &&
			 usb_endpoint_dir_out(udc_ep_ptr->desc))
			status = -EREMOTEIO;
		else
			status = 0;
		goto giveback;

	case CMPL_CODE_PROTOCOL_STALL:
	case CMPL_CODE_TRB_STALL:
		if (dci) {
			crg_udc_stop_error_ep(crg_udc, dci, -EPIPE);
			break;
		}
		/*
		 * Close the old data stage before giveback. Leave any residual
		 * TRBs visible so dispatch_setup stops EP0 before reusing them.
		 */
		crg_udc->setup_status = WAIT_FOR_SETUP;
		if (!list_empty(&udc_ep_ptr->queue)) {
			udc_req_ptr = list_first_entry(&udc_ep_ptr->queue,
						       struct crg_udc_request,
						       queue);
			crg_udc_req_done(udc_ep_ptr, udc_req_ptr, -EPIPE);
		}
		break;

	case CMPL_CODE_SETUP_TAG_MISMATCH:
		/*
		 * EP0 SETUP changes are serialized by the SETUP event handler.
		 * When a new SETUP arrives, crg_udc_abort_ep0_for_setup() stops
		 * EP0, gives back the old request, resets the EP0 ring, and then
		 * accepts the new SETUP. A SETUP_TAG_MISMATCH event generated
		 * afterwards therefore belongs to the aborted control transfer.
		 *
		 * Do not complete the current EP0 request or change setup_status
		 * here: doing so could operate on the new control transfer and
		 * recreate the EP0 queue/state race this path is intended to avoid.
		 */
		if (dci == 0) {
			dev_dbg(crg_udc->dev,
				"ignoring stale EP0 SETUP_TAG_MISMATCH\n");
			break;
		}

		/* This completion code is meaningful only for EP0. */
		dev_warn(crg_udc->dev,
			 "SETUP_TAG_MISMATCH on non-EP0 endpoint %u\n", dci);
		break;

	case CMPL_CODE_BABBLE_DETECTED_ERR:
	case CMPL_CODE_DATA_BUFFER_ERR:
	case CMPL_CODE_INVALID_STREAM_TYPE_ERR:
	case CMPL_CODE_RING_UNDERRUN:
	case CMPL_CODE_RING_OVERRUN:
	case CMPL_CODE_EVENT_RING_FULL_ERR:
	case CMPL_CODE_ISOCH_BUFFER_OVERRUN:
	case CMPL_CODE_USB_TRANS_ERR:
	case CMPL_CODE_TRB_ERR:
	default:
		/* Unknown codes are not proof that endpoint DMA has stopped. */
		dev_err(crg_udc->dev, "transfer error, completion code 0x%x\n",
			comp_code);
		if (dci == 0) {
			int ret;

			/* EP0 must stop DMA before completing a failed transfer. */
			if (!list_empty(&udc_ep_ptr->queue)) {
				udc_req_ptr = list_first_entry(&udc_ep_ptr->queue,
							       struct crg_udc_request,
							       queue);
				if (udc_req_ptr->usb_req.status == -EINPROGRESS)
					udc_req_ptr->usb_req.status = -EIO;
			}
			ret = crg_udc_abort_ep0_for_setup(crg_udc);
			if (ret)
				dev_err(crg_udc->dev,
					"failed to stop EP0 after transfer error: %d\n",
					ret);
		} else {
			crg_udc_stop_error_ep(crg_udc, dci, -EIO);
		}
		break;

	case CMPL_CODE_STOPPED:
	case CMPL_CODE_STOPPED_LENGTH_INVALID:
	case CMPL_CODE_HALTED:
	case CMPL_CODE_HALTED_LENGTH_INVALID:
	case CMPL_CODE_DISABLED:
	case CMPL_CODE_DISABLED_LENGTH_INVALID:
		break;
	}
	goto retry_pending;

giveback:
	trbs_dequeued = true;
	crg_udc_req_done(udc_ep_ptr, udc_req_ptr, status);
	if (!dci)
		crg_udc_ep0_complete_if_current(crg_udc, udc_ep_ptr,
					 ep_generation, event_generation,
					 setup_tag, setup_status);

retry_pending:
	/* A completed TD frees room, but this event may also have published
	 * the next TD and filled the ring again.  Recompute from the current
	 * pointers: unconditionally clearing tran_ring_full loses that state.
	 */
	if (trbs_dequeued && dci && udc_ep_ptr->ep_state == EP_STATE_RUNNING &&
	    crg_udc_data_ep_current(udc_ep_ptr, ep_generation, event_generation))
		crg_udc_retry_pending_trbs(udc_ep_ptr);

	return 0;
}

static bool crg_udc_setup_deferred(const struct crg_gadget_dev *crg_udc)
{
	return crg_udc->port_reset_pending || crg_udc->bus_reset_pending ||
	       crg_udc->reset_callback_active ||
	       crg_udc->deferred_system_error || crg_udc->disconnect_pending ||
	       crg_udc->portsc_on_reconnecting;
}

static void crg_udc_save_setup(struct crg_gadget_dev *crg_udc,
			       const struct usb_ctrlrequest *setup, u8 setup_tag)
{
	crg_udc->pending_setup = *setup;
	crg_udc->pending_setup_tag = setup_tag;
	crg_udc->pending_setup_valid = true;
}

static void crg_udc_dispatch_setup(struct crg_gadget_dev *crg_udc,
				   struct usb_ctrlrequest *setup, u8 setup_tag,
				   unsigned long *flags)
{
	struct crg_udc_ep *ep0 = &crg_udc->udc_ep[0];

	/* A completed control transfer can leave old TRBs on the ring even
	 * after its software queue becomes empty. A new SETUP aborts those
	 * TRBs: stop and reinitialize EP0 before accepting another request.
	 */
	if (crg_udc->setup_status != WAIT_FOR_SETUP ||
	    crg_udc->ep0_state != EP0_STATE_IDLE ||
	    ep0->ep_state != EP_STATE_RUNNING ||
	    !list_empty(&ep0->queue) || ep0->enq_pt != ep0->deq_pt ||
	    ep0->tran_ring_full) {
		/* Do not submit TRBs if STOP_EP failed. */
		if (crg_udc_abort_ep0_for_setup(crg_udc))
			return;
	}

	/* An EP0 giveback can race with an IRQ deferring a newer SETUP. */
	if (crg_udc->pending_setup_valid || crg_udc_setup_deferred(crg_udc) ||
	    crg_udc->device_state == USB_STATE_RECONNECTING)
		return;
	if (crg_udc->gadget_callbacks_active || crg_udc->ep0_queueing) {
		/* Finish old EP0 preparation before invoking the next SETUP. */
		crg_udc_save_setup(crg_udc, setup, setup_tag);
		return;
	}

	crg_udc_handle_setup_pkt(crg_udc, setup, setup_tag, flags);
}

void crg_udc_finish_reconnect(struct crg_gadget_dev *crg_udc,
			      unsigned long *flags)
{
	struct usb_ctrlrequest setup;
	u8 tag;
	int ret;

	if (!crg_udc_gadget_ready(crg_udc) || crg_udc->reset_callback_active ||
	    crg_udc->gadget_callbacks_active || crg_udc->ep0_queueing ||
	    (crg_udc->device_state != USB_STATE_RECONNECTING &&
	     !crg_udc->pending_setup_valid) ||
	    !crg_udc_is_event_rings_empty(crg_udc))
		return;

	if (crg_udc->portsc_on_reconnecting &&
	    crg_udc_handle_port_status(crg_udc, flags))
		return;

	if (!crg_udc_gadget_ready(crg_udc) || !crg_udc->connected ||
	    crg_udc_setup_deferred(crg_udc) || !crg_udc_is_event_rings_empty(crg_udc))
		return;

	if (crg_udc->device_state == USB_STATE_RECONNECTING) {
		ret = crg_udc_prepare_for_setup(crg_udc);
		if (ret) {
			if (ret != -EBUSY && ret != -ECONNRESET)
				dev_err(crg_udc->dev,
					"failed to prepare EP0 after reset: %d\n", ret);
			return;
		}
	}

	/* EP0 preparation can give back a request with udc_lock dropped. */
	if (!crg_udc_gadget_ready(crg_udc) || !crg_udc->connected ||
	    crg_udc->gadget_callbacks_active || crg_udc->ep0_queueing ||
	    crg_udc_setup_deferred(crg_udc) ||
	    !crg_udc->pending_setup_valid ||
	    !crg_udc_is_event_rings_empty(crg_udc))
		return;

	setup = crg_udc->pending_setup;
	tag = crg_udc->pending_setup_tag;
	crg_udc->pending_setup_valid = false;
	crg_udc_dispatch_setup(crg_udc, &setup, tag, flags);
}

int crg_udc_handle_event(struct crg_gadget_dev *crg_udc,
			 struct crg_event_trb *event, unsigned long *flags)
{
	int ret;

	trace_crg_udc_event_trb(event);

	switch (FIELD_GET(EVE_TRB_TYPE_MASK, le32_to_cpu(event->dw3))) {
	case TRB_TYPE_EVT_PORT_STATUS_CHANGE:
		if (crg_udc->suspended || crg_udc->resetting ||
		    crg_udc->shutting_down || crg_udc->gadget_stopping)
			return -ESHUTDOWN;
		if (crg_udc->device_state == USB_STATE_RECONNECTING) {
			/* Record reset before reading later SETUPs from the ring. */
			crg_udc->deferred_port_events |= crg_udc_read_port_status(crg_udc) &
							CRG_U3DC_PORTSC_W1C_MASK;
			crg_udc->portsc_on_reconnecting = true;
			break;
		}
		/* 1.Port Reset  2.Port Connection Change 3.Port Link Change */
		ret = crg_udc_handle_port_status(crg_udc, flags);
		if (ret)
			return ret;

		break;
	case TRB_TYPE_EVT_TRANSFER:
		if (crg_udc->device_state < USB_STATE_RECONNECTING) {
			dev_err(crg_udc->dev,
				"Xfer compl event rcved when dev state=%d !\n",
				crg_udc->device_state);
			break;
		}

		ret = crg_udc_handle_xfer_event(crg_udc, event);
		if (ret)
			return ret;
		break;
	case TRB_TYPE_EVT_SETUP_PKT: {
		struct usb_ctrlrequest setup;
		u32 dw0 = le32_to_cpu(event->dw0);
		u32 dw1 = le32_to_cpu(event->dw1);
		u8 setup_tag;

		BUILD_BUG_ON(sizeof(struct usb_ctrlrequest) != 8);
		setup.bRequestType = dw0 & 0xff;
		setup.bRequest = (dw0 >> 8) & 0xff;
		setup.wValue = cpu_to_le16((dw0 >> 16) & 0xffff);
		setup.wIndex = cpu_to_le16(dw1 & 0xffff);
		setup.wLength = cpu_to_le16((dw1 >> 16) & 0xffff);

		setup_tag = FIELD_GET(EVE_TRB_SETUP_TAG_MASK,
				      le32_to_cpu(event->dw3));
		if (!crg_udc_gadget_ready(crg_udc))
			break;
		if (crg_udc->device_state == USB_STATE_RECONNECTING ||
		    crg_udc->gadget_callbacks_active || crg_udc->ep0_queueing ||
		    crg_udc_setup_deferred(crg_udc) || crg_udc->pending_setup_valid) {
			/* Retain the latest SETUP until EP0 and the gadget are ready. */
			crg_udc_save_setup(crg_udc, &setup, setup_tag);
			break;
		}
		if (crg_udc->connected)
			crg_udc_dispatch_setup(crg_udc, &setup, setup_tag, flags);

		break;
	}
	default:
		dev_dbg(crg_udc->dev, "unexpected TRB_TYPE = 0x%lx",
			FIELD_GET(EVE_TRB_TYPE_MASK, le32_to_cpu(event->dw3)));
		break;
	}

	return 0;
}

/*
 * Invoke the bound gadget driver's ->disconnect() callback, if any.
 *
 * The gadget disconnect callback may be called in interrupt context.
 * Release only udc_lock while keeping local IRQs disabled.
 */
void crg_udc_notify_disconnect(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags)
{
	struct usb_gadget_driver *driver = crg_udc->gadget_driver;

	/* Report link loss even when there is no gadget callback. */
	usb_gadget_set_state(&crg_udc->gadget, USB_STATE_NOTATTACHED);

	if (!crg_udc->async_callbacks || !driver || !driver->disconnect)
		return;

	/*
	 * The unbind path disables async callbacks and synchronizes the IRQ
	 * before freeing the gadget driver. Keep this pointer across unlock.
	 */
	crg_udc->disconnect_callback_active = true;
	crg_udc_callback_enter(crg_udc);
	spin_unlock_irqrestore(&crg_udc->udc_lock, *flags);
	driver->disconnect(&crg_udc->gadget);
	spin_lock_irqsave(&crg_udc->udc_lock, *flags);
	crg_udc->disconnect_callback_active = false;
	crg_udc_callback_exit(crg_udc);
	crg_udc_restart_if_pending(crg_udc);
}

int crg_udc_ep_halt(struct crg_udc_ep *udc_ep_ptr, int halt, bool from_gadget)
{
	struct crg_gadget_dev *crg_udc = udc_ep_ptr->crg_udc;
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	enum crg_ep_state ep_state;
	bool recovering;
	int do_halt, ret;
	u32 param0;
	u32 tmp;

	if (!crg_udc_gadget_ready(crg_udc))
		return -ESHUTDOWN;
	if (!udc_ep_ptr->desc) {
		dev_err(crg_udc->dev, "NULL desc\n");
		return -EINVAL;
	}
	/* Failed disable is only recoverable by disable retry or reset. */
	if (udc_ep_ptr->disable_failed)
		return -ESHUTDOWN;

	if (usb_endpoint_xfer_isoc(udc_ep_ptr->desc)) {
		dev_err(crg_udc->dev, "Isoc ep, halt not supported\n");
		return -EOPNOTSUPP;
	}

	if (udc_ep_ptr->dci == 0) {
		/* EP0 stalls with a STATUS-stage TRB, not SET_HALT. */
		if (!halt)
			return -EOPNOTSUPP;

		return crg_udc_set_ep0_halt(crg_udc);
	}

	/* A giveback can drop udc_lock while ep_nuke() still owns requests.
	 * Never resume DMA until the entire cancellation drain is finished.
	 */
	if (udc_ep_ptr->nuking && !halt)
		return -EBUSY;

	/* Keep the stopped ring owned by the active dequeue or error recovery. */
	if (udc_ep_ptr->dequeue_paused)
		return -EBUSY;

	/* A failed halt cannot be cleared until DMA is safely stopped. */
	if (udc_ep_ptr->halt_failed && !halt)
		return -EIO;
	recovering = udc_ep_ptr->halt_failed;

	ep_state = crg_udc_get_ep_state(crg_udc, udc_ep_ptr->dci);

	if (ep_state == EP_STATE_DISABLED ||
	    (ep_state == EP_STATE_HALTED && halt))
		return 0;

	if (halt)
		do_halt = 1;
	else if (ep_state == EP_STATE_HALTED && udc_ep_ptr->wedge && !from_gadget)
		do_halt = -1;
	else
		do_halt = 0;

	trace_crg_udc_ep_halt(udc_ep_ptr, do_halt == 1, udc_ep_ptr->wedge);

	param0 = BIT(udc_ep_ptr->dci);
	if (do_halt == 1) {
		/* Gadget callers may hold a lock needed by a completion. Do
		 * not cancel published requests synchronously from set_halt()
		 * or set_wedge(). Host SET_FEATURE still uses the protocol path.
		 */
		if (from_gadget && !list_empty(&udc_ep_ptr->queue)) {
			struct crg_udc_request *req;

			if (recovering) {
				crg_udc_schedule_endpoint_recovery(crg_udc);
				return -EIO;
			}
			req = list_first_entry(&udc_ep_ptr->queue,
					       struct crg_udc_request, queue);
			if (crg_udc->gadget.speed >= USB_SPEED_SUPER && req->first_trb)
				return -EAGAIN;
		}
		/* Stop hardware DMA before updating the ring or giving back. */
		ret = crg_udc_issue_command(crg_udc, CRG_CMD_SET_HALT,
					    param0, 0);
		if (!ret)
			ret = readl_poll_timeout_atomic(&uccr->ep_running, tmp,
							       !(tmp & param0), 10, 10000);
		if (ret) {
			/* The controller might still own the mapped buffers. */
			udc_ep_ptr->halt_failed = true;
			udc_ep_ptr->ep_state = EP_STATE_STOPPED;
			dev_err(crg_udc->dev,
				"EP%d halt failed (%d); DMA mappings retained\n",
				udc_ep_ptr->dci, ret);
			return ret;
		}
		udc_ep_ptr->halt_failed = false;
		udc_ep_ptr->dequeue_paused = false;

		if (recovering || crg_udc->gadget.speed >= USB_SPEED_SUPER) {
			crg_udc_defer_trb_reuse(udc_ep_ptr);
			udc_ep_ptr->deq_pt = udc_ep_ptr->enq_pt;
			udc_ep_ptr->tran_ring_full = false;
		}
		udc_ep_ptr->ep_state = EP_STATE_HALTED;
		/*
		 * A failed stop retained mappings even at HS/FS. Otherwise
		 * cancel the published SS prefix only. The unpublished tail
		 * has no hardware ownership and can wait for CLEAR_HALT.
		 */
		if (recovering)
			crg_udc_ep_nuke(udc_ep_ptr, -ECONNRESET);
		else if (crg_udc->gadget.speed >= USB_SPEED_SUPER)
			crg_udc_drain_requests(udc_ep_ptr, -ECONNRESET, true);
	} else if (do_halt == 0) {
		/* clearing ep halt state */
		/* reset sequence number */
		if (crg_udc_issue_command(crg_udc, CRG_CMD_RESET_SEQNUM, param0,
					  0))
			return -EIO;

		if (ep_state == EP_STATE_HALTED) {
			struct crg_transfer_trb *resume = udc_ep_ptr->enq_pt;
			u8 cycle = udc_ep_ptr->pcs;

			/* The stopped hardware can be partway through a live TD. */
			if (udc_ep_ptr->deq_pt != udc_ep_ptr->enq_pt) {
				resume = crg_udc_epcx_get_dqptr(udc_ep_ptr, &cycle);
				if (!resume) {
					ret = -EIO;
					goto clear_halt_failed;
				}
			}

			/* Clear halt for a halted EP. */
			/* NOTE: we must CLEAR_HALT first,
			 * then SET_TR_DQPTR
			 */
			ret = crg_udc_issue_command(crg_udc,
						    CRG_CMD_CLEAR_HALT, param0, 0);
			if (ret)
				goto clear_halt_failed;
			ret = crg_udc_epcx_set_dqptr(udc_ep_ptr, resume, cycle);
			if (ret)
				goto clear_halt_failed;
		}

		udc_ep_ptr->wedge = 0;
		udc_ep_ptr->ep_state = EP_STATE_RUNNING;

		/* Recalculate ring space after clearing HALT. */
		udc_ep_ptr->tran_ring_full =
			!crg_udc_room_on_ring(udc_ep_ptr->last_trb - udc_ep_ptr->first_trb + 1,
				udc_ep_ptr->first_trb, udc_ep_ptr->enq_pt,
				udc_ep_ptr->deq_pt);

		/* Requests queued during HALT have DMA mappings but no TRBs.
		 * Build them before notifying the resumed controller.
		 */
		if (!list_empty(&udc_ep_ptr->queue)) {
			u32 generation = udc_ep_ptr->generation;

			ret = crg_udc_queue_pending_trbs(udc_ep_ptr);
			if (ret == -ENOSPC || ret == -EBUSY)
				udc_ep_ptr->tran_ring_full = true;
			else if (ret)
				return ret;

			/* Pending-request giveback can drop udc_lock. */
			if (!crg_udc_gadget_ready(crg_udc) ||
			    crg_udc->port_reset_pending || crg_udc->bus_reset_pending ||
			    udc_ep_ptr->halt_failed ||
			    udc_ep_ptr->generation != generation ||
			    udc_ep_ptr->ep_state != EP_STATE_RUNNING ||
			    !udc_ep_ptr->desc)
				return -ESHUTDOWN;
			if (udc_ep_ptr->deq_pt != udc_ep_ptr->enq_pt)
				crg_udc_knock_doorbell(crg_udc, udc_ep_ptr->dci);
		}
	} else {
		/* wedged EP deny CLEAR HALT */
		dev_dbg(crg_udc->dev, "wedged EP deny CLEAR HALT dci = %d\n",
			udc_ep_ptr->dci);
		/* reset sequence number */
		if (crg_udc_issue_command(crg_udc, CRG_CMD_RESET_SEQNUM, param0,
					  0))
			return -EIO;
	}

	return 0;

clear_halt_failed:
	/*
	 * The dequeue pointer is untrustworthy, or CLEAR_HALT may have
	 * taken effect. Retain the DMA mappings until recovery stops DMA.
	 */
	udc_ep_ptr->halt_failed = true;
	udc_ep_ptr->dequeue_paused = false;
	udc_ep_ptr->ep_state = EP_STATE_STOPPED;
	dev_err(crg_udc->dev, "EP%d unhalt failed (%d); scheduling recovery\n",
		udc_ep_ptr->dci, ret);
	crg_udc_schedule_endpoint_recovery(crg_udc);
	return ret;
}

enum crg_ep_state crg_udc_get_ep_state(struct crg_gadget_dev *crg_udc, int dci)
{
	/*
	 * DCI 0 is ep0; DCI 1 is unused in the Corigine ep-context layout
	 * (ep contexts start from DCI 2 for ep1in/ep1out). This is why the
	 * ep-context array is indexed by dci - 2 elsewhere.
	 */
	if (dci < 0 || dci >= CRG_NUM_EP_CX || dci == 1)
		return EP_STATE_DISABLED;

	return crg_udc->udc_ep[dci].ep_state;
}

u32 crg_udc_index2dci(u16 index)
{
	if (index == 0)
		return 0;

	return (index & USB_ENDPOINT_NUMBER_MASK) * 2 +
	       ((index & USB_DIR_IN) ? 0 : 1);
}

int crg_udc_init_device_context(struct crg_gadget_dev *crg_udc)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	u32 buff_length;
	int ret;

	/* ep0 is not included in ep contexts in crg udc */
	buff_length = (CRG_NUM_EP_CX - 2) * sizeof(struct crg_ep_cx);
	ret = crg_udc_get_buffer(crg_udc->dev, &crg_udc->ep_cx, buff_length);
	if (ret)
		return ret;
	memset(crg_udc->ep_cx.cpu_addr, 0, buff_length);
	/*
	 * Ensure the endpoint contexts are initialized before making their
	 * DMA address visible to the controller.
	 */
	dma_wmb();
	/* hw ops DCBAPLO DCBAPHI */
	writel(lower_32_bits(crg_udc->ep_cx.dma_addr), &uccr->dcbaplo);
	writel(upper_32_bits(crg_udc->ep_cx.dma_addr), &uccr->dcbaphi);

	return 0;
}

void crg_udc_init_ep_info(struct crg_gadget_dev *crg_udc)
{
	int i;

	/* udc_ep[0] is reserved */
	crg_ep_struct_setup(crg_udc, 0, NULL);

	for (i = 1; i < CRG_NUM_EP_CX / 2; i++) {
		char name[14];

		snprintf(name, sizeof(name), "ep%din", i);
		crg_ep_struct_setup(crg_udc, i * 2, name);
		snprintf(name, sizeof(name), "ep%dout", i);
		crg_ep_struct_setup(crg_udc, i * 2 + 1, name);
	}
}

static bool is_request_dequeued(struct crg_udc_ep *udc_ep,
				struct crg_event_trb *event)
{
	struct crg_udc_request *udc_req;
	u32 trb_pt_lo = le32_to_cpu(event->dw0);
	u32 trb_pt_hi = le32_to_cpu(event->dw1);
	u64 trb_addr = (u64)trb_pt_lo | ((u64)trb_pt_hi << 32);
	struct crg_transfer_trb *trb_pt;

	if (list_empty(&udc_ep->queue))
		return true;

	trb_pt = crg_udc_tran_trb_dma_to_virt(udc_ep, trb_addr);
	if (!trb_pt)
		return true;

	/* The transfer event handler consumes the queue head only. Do not
	 * accept an event for a later request and attribute it to the head.
	 */
	udc_req = list_first_entry(&udc_ep->queue, struct crg_udc_request, queue);
	if (trb_pt == udc_req->first_trb || trb_pt == udc_req->last_trb)
		return false;

	return !(crg_udc_is_pointer_less_than(trb_pt, udc_req->last_trb,
						      udc_ep) &&
		 crg_udc_is_pointer_less_than(udc_req->first_trb, trb_pt,
						     udc_ep));
}

void crg_udc_knock_doorbell(struct crg_gadget_dev *crg_udc, int dci)
{
	u32 tmp;
	struct crg_uccr __iomem *uccr;

	uccr = crg_udc->uccr;
	/* Ensure everything is written before notifying the HW */
	dma_wmb();

	tmp = FIELD_PREP(CRG_U3DC_DB_TARGET_MASK, dci);
	writel(tmp, &uccr->doorbell);

	trace_crg_udc_doorbell(crg_udc, dci);
}

/*
 * Complete a request and give it back to the gadget layer via the
 * standard usb_gadget_giveback_request() helper.
 *
 * Must be called with udc_lock held and interrupts disabled.
 *
 * The request's ->complete() callback must not sleep. crg_udc_req_done() drops
 * udc_lock before the giveback and re-acquires it before returning.
 * Callers therefore cannot assume state protected by udc_lock is
 * unchanged across this call.
 */
void crg_udc_req_done(struct crg_udc_ep *udc_ep,
		      struct crg_udc_request *udc_req, int status)
{
	struct crg_gadget_dev *crg_udc = udc_ep->crg_udc;

	if (likely(udc_req->usb_req.status == -EINPROGRESS))
		udc_req->usb_req.status = status;

	trace_crg_udc_request_giveback(udc_ep, udc_req);

	crg_udc_advance_pending(udc_ep, udc_req);
	list_del_init(&udc_req->queue);

	/*
	 * Only published payloads can still be owned by the DMA master.
	 * Move the mapping off the request before giving it back. No CPU
	 * access to the bounce pages is allowed while they are quarantined.
	 */
	if ((udc_ep->disable_failed ||
	     crg_udc_dma_quiesce_unconfirmed(crg_udc)) && udc_req->bounce &&
	    udc_req->first_trb) {
		list_add_tail(&udc_req->bounce->quarantine,
			      &crg_udc->dma_quarantine);
		udc_req->bounce = NULL;
		udc_req->usb_req.status = -ESHUTDOWN;
		udc_req->usb_req.actual = 0;
	} else {
		crg_udc_unmap_request(udc_ep, udc_req, udc_req->usb_req.actual);
	}

	if (udc_req->usb_req.complete) {
		udc_req->givebacks++;
		crg_udc_callback_enter(crg_udc);
		spin_unlock(&crg_udc->udc_lock);
		usb_gadget_giveback_request(&udc_ep->usb_ep, &udc_req->usb_req);
		spin_lock(&crg_udc->udc_lock);
		/* A requeue can complete before the outer callback returns. */
		if (!--udc_req->givebacks && udc_req->free_pending)
			kfree(udc_req);
		crg_udc_callback_exit(crg_udc);
	}
}

/*
 * A transfer error must stop hardware DMA before giving requests back.
 * Keep the endpoint blocked if the stop command fails, so callers cannot
 * queue more TRBs while old requests still own DMA mappings.
 */
static void crg_udc_stop_error_ep(struct crg_gadget_dev *crg_udc, u8 dci,
				   int status)
{
	struct crg_uccr __iomem *uccr = crg_udc->uccr;
	struct crg_udc_ep *udc_ep_ptr = &crg_udc->udc_ep[dci];
	struct crg_udc_request *req = NULL;
	u32 generation = udc_ep_ptr->generation;
	u32 event_generation = crg_udc->udc_event[0].generation;
	bool isoc, already_paused;
	u32 tmp;
	int ret;

	if (crg_udc->resetting || !udc_ep_ptr->desc ||
	    udc_ep_ptr->ep_state == EP_STATE_DISABLED)
		return;

	/* Preserve the transfer status through endpoint or controller recovery. */
	if (!list_empty(&udc_ep_ptr->queue)) {
		req = list_first_entry(&udc_ep_ptr->queue,
				       struct crg_udc_request, queue);
		if (req->usb_req.status == -EINPROGRESS)
			req->usb_req.status = req->cancel_pending ? -ECONNRESET : status;
	}

	isoc = usb_endpoint_xfer_isoc(udc_ep_ptr->desc);
	already_paused = isoc && udc_ep_ptr->dequeue_paused;
	if (udc_ep_ptr->ep_state != EP_STATE_HALTED && !already_paused) {
		/* Block queues while stopping, including on command failure. */
		udc_ep_ptr->ep_state = EP_STATE_STOPPED;
		udc_ep_ptr->dequeue_paused = false;
		ret = crg_udc_issue_command(crg_udc,
				isoc ? CRG_CMD_STOP_EP : CRG_CMD_SET_HALT,
				BIT(dci), 0);
		if (ret)
			goto stop_failed;
	}

	ret = readl_poll_timeout_atomic(&uccr->ep_running, tmp,
					 !(tmp & BIT(dci)), 10, 10000);
	if (ret)
		goto stop_failed;

	/* The controller is no longer reading request buffers. */
	udc_ep_ptr->halt_failed = false;
	if (isoc) {
		struct crg_transfer_trb *pause;
		u8 cycle;

		pause = crg_udc_epcx_get_dqptr(udc_ep_ptr, &cycle);
		if (!pause || !req || !req->last_trb) {
			ret = -EIO;
			goto stop_failed;
		}
		if (crg_udc_is_pointer_less_than(req->last_trb, pause, udc_ep_ptr)) {
			crg_udc_advance_dequeue_pt(udc_ep_ptr);
		} else {
			ret = crg_udc_skip_td(udc_ep_ptr, req);
			if (ret)
				goto stop_failed;
		}

		/* Let the completion callback requeue while the endpoint is paused. */
		udc_ep_ptr->dequeue_paused = true;
		crg_udc_defer_trb_reuse(udc_ep_ptr);
		crg_udc_req_done(udc_ep_ptr, req, status);
		if (!already_paused)
			crg_udc_resume_paused_ep(udc_ep_ptr, generation, event_generation);
		return;
	}

	crg_udc_defer_trb_reuse(udc_ep_ptr);
	udc_ep_ptr->deq_pt = udc_ep_ptr->enq_pt;
	udc_ep_ptr->tran_ring_full = false;
	udc_ep_ptr->ep_state = EP_STATE_HALTED;

	crg_udc_ep_nuke(udc_ep_ptr, -ECONNRESET);

	return;

stop_failed:
	udc_ep_ptr->halt_failed = true;
	udc_ep_ptr->dequeue_paused = false;
	udc_ep_ptr->ep_state = EP_STATE_STOPPED;
	dev_err(crg_udc->dev, "failed to stop EP%u after transfer error: %d\n",
		dci, ret);
	crg_udc_schedule_endpoint_recovery(crg_udc);
}

void crg_udc_clear_req_container(struct crg_udc_request *udc_req_ptr)
{
	udc_req_ptr->buff_len_left = 0;
	udc_req_ptr->trbs_needed = 0;
	udc_req_ptr->all_trbs_queued = 0;
	udc_req_ptr->td_pending = false;
	udc_req_ptr->missed_service = false;
	udc_req_ptr->cancel_pending = false;
	udc_req_ptr->first_trb = NULL;
	udc_req_ptr->last_trb = NULL;
	udc_req_ptr->td_start_offset = 0;
	udc_req_ptr->sg = NULL;
	udc_req_ptr->sg_index = 0;
	udc_req_ptr->sg_offset = 0;
}

const struct usb_ep_ops crg_udc_ep_ops = {
	.enable = crg_udc_ep_enable,
	.disable = crg_udc_ep_disable,
	.alloc_request = crg_udc_alloc_request,
	.free_request = crg_udc_free_request,
	.queue = crg_udc_ep_queue,
	.dequeue = crg_udc_ep_dequeue,
	.set_halt = crg_udc_ep_set_halt,
	.set_wedge = crg_udc_ep_set_wedge,
};

const struct usb_gadget_ops crg_gadget_ops = {
	.get_frame = crg_gadget_get_frame,
	.wakeup = crg_gadget_wakeup,
	.set_remote_wakeup = crg_gadget_set_remote_wakeup,
	.set_selfpowered = crg_gadget_set_selfpowered,
	.pullup = crg_gadget_pullup,
	.udc_start = crg_gadget_start,
	.udc_stop = crg_gadget_stop,
	.udc_set_speed = crg_udc_set_speed,
	.udc_async_callbacks = crg_gadget_async_callbacks,
};

