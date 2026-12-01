/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * virtio_usb: VirtIO USB device
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef VIRTIO_USB_ROLE_SWITCH_H
#define VIRTIO_USB_ROLE_SWITCH_H

#include "controller.h"

int virtio_usb_rsw_init(struct virtio_usb *vusb);
void virtio_usb_rsw_deinit(struct virtio_usb *vusb);
u32 virtio_usb_rsw_get_role(struct virtio_usb *vusb, int port_id,
			    u32 *role);

struct virtio_usb_rsw {
	struct virtio_usb *vusb;
	struct mutex lock;
	struct completion completion;
	struct virtio_usb_queue *oqs[VIRTIO_USB_VQ_ROLE_MAX];
};

extern const struct virtio_usb_vq_desc role_vqueues[VIRTIO_USB_VQ_ROLE_MAX];

#endif /* VIRTIO_USB_ROLE_SWITCH_H */
