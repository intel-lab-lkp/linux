/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * virtio_usb: VirtIO USB device
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef VIRTIO_USB_ROLE_SWITCH_H
#define VIRTIO_USB_ROLE_SWITCH_H

#include <linux/usb/role.h>
#include "controller.h"

int virtio_usb_rsw_init(struct virtio_usb *vusb);
int virtio_usb_rsw_sysfs_init(struct virtio_usb *vusb);
void virtio_usb_rsw_sysfs_deinit(struct virtio_usb *vusb);
void virtio_usb_rsw_deinit(struct virtio_usb *vusb);
u32 virtio_usb_rsw_get_role(struct virtio_usb *vusb, int port_id,
			    u32 *role, u32 *supported_role);

struct virtio_usb_port_rsw {
	struct virtio_usb *vusb;
	/* Serializes role transitions of this port (guest ROLE_SET and
	 * ROLE_CHANGE events); protects the port's role and HCD lifecycle.
	 */
	struct mutex lock;
	struct usb_role_switch *sw;
	char *sysfs_name;
	int port_id;
};

struct virtio_usb_rsw {
	struct virtio_usb *vusb;
	struct virtio_usb_queue *oqs[VIRTIO_USB_VQ_ROLE_MAX];
	struct work_struct event_process_work;
};

extern const struct virtio_usb_vq_desc role_vqueues[VIRTIO_USB_VQ_ROLE_MAX];

#endif /* VIRTIO_USB_ROLE_SWITCH_H */
