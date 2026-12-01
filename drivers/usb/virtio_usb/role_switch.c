// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * virtio_usb: VirtIO USB device
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/mutex.h>
#include "controller.h"
#include "role_switch.h"
#include "vq_common.h"

int virtio_usb_rsw_init(struct virtio_usb *vusb)
{
	struct virtio_usb_rsw *rsw =
		devm_kzalloc(&vusb->vdev->dev, sizeof(*rsw), GFP_KERNEL);
	unsigned int i;

	if (!rsw)
		return -ENOMEM;

	rsw->vusb = vusb;
	vusb->rsw = rsw;
	for (i = 0; i < VIRTIO_USB_VQ_ROLE_MAX; i++)
		rsw->oqs[i] = &vusb->vqueues[vusb->role_vq_base + i];

	mutex_init(&rsw->lock);
	init_completion(&rsw->completion);

	return 0;
}

void virtio_usb_rsw_deinit(struct virtio_usb *vusb)
{
	struct virtio_usb_rsw *rsw = vusb->rsw;

	if (!rsw)
		return;

	/* Wake potential role command waiters before releasing role objects. */
	complete_all(&rsw->completion);

	vusb->rsw = NULL;
}

/* Send a role command and get a response.
 *
 * The function is implemented as synchronous. Design pattern is
 * virtio_can.c/virtio_can_send_ctrl_msg()
 */
u32 virtio_usb_rsw_get_role(struct virtio_usb *vusb, int port_id, u32 *role)
{
	struct scatterlist sg_out, sg_in, *sgs[2] = { &sg_out, &sg_in };
	struct virtqueue *vq =
		vusb->rsw->oqs[VIRTIO_USB_VQ_COMMAND_IDX]->vqueue;
	unsigned int len;
	u32 status = VIRTIO_USB_S_ERR_INTERNAL;

	struct role_get_msg {
		struct virtio_usb_role_cmd_hdr cmd_hdr;
		struct virtio_usb_role_info cmd_role;
	} *msg = kzalloc(sizeof(*msg), GFP_KERNEL);

	if (!msg)
		return status;

	msg->cmd_hdr.code = cpu_to_le32(VIRTIO_USB_CMD_ROLE_GET);
	msg->cmd_hdr.port = cpu_to_le32(port_id);
	sg_init_one(&sg_out, &msg->cmd_hdr, sizeof(msg->cmd_hdr));
	sg_init_one(&sg_in, &msg->cmd_role, sizeof(msg->cmd_role));

	mutex_lock(&vusb->rsw->lock);

	if (virtqueue_add_sgs(vq, sgs, 1u, 1u, msg, GFP_ATOMIC)) {
		pr_err("%s virtqueue_add_sgs error\n", __func__);
		goto exit;
	}

	if (!virtqueue_kick(vq)) {
		pr_err("%s virtqueue_kick error\n", __func__);
		goto exit;
	}

	while (!virtqueue_get_buf(vq, &len) && !virtqueue_is_broken(vq))
		wait_for_completion(&vusb->rsw->completion);

	status = le32_to_cpu(msg->cmd_role.status.code);
	*role = le32_to_cpu(msg->cmd_role.role);

	if (*role != VIRTIO_USB_ROLE_HOST && *role != VIRTIO_USB_ROLE_DEVICE) {
		pr_err("%s - wrong role (%d)\n", __func__, *role);
	} else {
		pr_info("%s role %s\n", __func__,
			*role == VIRTIO_USB_ROLE_HOST ?
				"VIRTIO_USB_ROLE_HOST" :
				"VIRTIO_USB_ROLE_DEVICE");
	}

exit:
	kfree(msg);
	mutex_unlock(&vusb->rsw->lock);
	return status;
}

static void virtio_usb_rsw_cmd_notify_cb(struct virtqueue *vqueue)
{
	struct virtio_usb *vusb = vqueue->vdev->priv;

	if (!vusb->rsw)
		return;

	complete(&vusb->rsw->completion);
}

static void virtio_usb_rsw_cmdq_stop_cb(struct virtio_usb *vusb,
					struct virtio_usb_queue *vq)
{
	unsigned long flags;

	if (!vusb->rsw || !vq->vqueue)
		return;

	/*
	 * Wake sleepers in role synchronous command paths so they can
	 * observe started=false and exit.
	 */
	complete_all(&vusb->rsw->completion);

	spin_lock_irqsave(&vq->lock, flags);
	virtqueue_disable_cb(vq->vqueue);
	spin_unlock_irqrestore(&vq->lock, flags);
}

static void virtio_usb_rsw_evtq_stop_cb(struct virtio_usb *vusb,
					struct virtio_usb_queue *vq)
{
	unsigned long flags;
	u32 length;
	void *buf;

	if (!vq->vqueue)
		return;

	/* The role event queue is not populated yet at this stage (no
	 * VIRTIO_USB_F_SWITCH_ROLE negotiation, no ROLE_CHANGE events),
	 * so this only has to make sure del_vqs() finds the ring empty.
	 */
	spin_lock_irqsave(&vq->lock, flags);
	virtqueue_disable_cb(vq->vqueue);
	while ((buf = virtqueue_get_buf(vq->vqueue, &length)))
		;
	spin_unlock_irqrestore(&vq->lock, flags);
}

const struct virtio_usb_vq_desc role_vqueues[VIRTIO_USB_VQ_ROLE_MAX] = {
	[VIRTIO_USB_VQ_COMMAND_IDX] = {
		.callback = virtio_usb_rsw_cmd_notify_cb,
		.name = "virtusb-role-cmd",
		.process = NULL,
		.stop = virtio_usb_rsw_cmdq_stop_cb,
	},
	[VIRTIO_USB_VQ_EVENT_IDX] = {
		.callback = NULL,
		.name = "virtusb-role-evt",
		.process = NULL,
		.stop = virtio_usb_rsw_evtq_stop_cb,
	},
};
