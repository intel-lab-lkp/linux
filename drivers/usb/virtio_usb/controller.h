/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * virtio-usb: Virtio usb device
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef VIRTIO_USB_CONTROLLER_H
#define VIRTIO_USB_CONTROLLER_H

#include <linux/atomic.h>
#include <linux/slab.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>

#include <linux/virtio_usb.h>

/* Forward declaration - full definition in host.h */
struct virtio_usb_hc_vp;
/* Forward declaration - full definition in device.h */
struct virtio_usb_dc;
/* Forward declaration - full definitions in role_switch.h */
struct virtio_usb_rsw;
struct virtio_usb_port_rsw;

#define VIRTIO_USB_VQ_COMMAND_IDX 0
#define VIRTIO_USB_VQ_EVENT_IDX 1
#define VIRTIO_USB_VQ_DATA_IDX 2

#define VIRTIO_USB_VQ_HOST_MAX 3
#define VIRTIO_USB_VQ_DEV_MAX 3
#define VIRTIO_USB_VQ_ROLE_MAX 2

/**
 * struct virtio_usb_port - Per-virtual-port state.
 * @vusb: VirtIO usb device this port belongs to.
 * @is_dual_role: True if this port supports dynamic role switching.
 * @role: Role of this port (VIRTIO_USB_ROLE_HOST or _DEVICE).
 * @vhc_lock: Protects @vhc against concurrent role-switch init/deinit
 *            while the host event-processing worker is reading it, and
 *            protects @pending_evt and @pending_evt_mask. Only guards the
 *            pointer itself: the sleeping work of virtio_usb_hc_vp_init()
 *            and virtio_usb_hc_vp_deinit() (devm_kzalloc(), usb_add_hcd(),
 *            usb_remove_hcd()) happens outside this lock.
 * @vhc: Host controller - non-NULL when role is HOST.
 * @pending_evt: Latest host port event per leaf port that arrived while
 *               @vhc was NULL. On a switch to host role the device may
 *               report the port as connected before the role switch path
 *               has installed @vhc; virtio_usb_hc_vp_init() replays these
 *               when it does.
 * @pending_evt_mask: Bitmask of the valid @pending_evt slots.
 * @vudc: Device controller - non-NULL when role is DEVICE.
 * @rsw: Per-port role-switch state - non-NULL when is_dual_role.
 */
struct virtio_usb_port {
	struct virtio_usb *vusb;
	bool is_dual_role;
	unsigned int role;
	spinlock_t vhc_lock;
	struct virtio_usb_hc_vp *vhc;
	struct virtio_usb_host_port_event pending_evt[VIRTIO_USB_VP_MAX_PORTS];
	unsigned long pending_evt_mask;
	struct virtio_usb_dc *vudc;
	struct virtio_usb_port_rsw *rsw;
};

/**
 * struct virtio_usb - VirtIO USB device.
 * @vdev: Underlying virtio device
 * @vqueues: Array of virtqueue wrappers.
 * @vports: Array of per-port structures, one entry per virtual port.
 * @nports: number of supported ports
 * @nvqs: number of virtqueues for the device
 * @host_role: flag indicating support for host role
 * @device_role: flag indicating support for device role
 * @host_vq_base: index into vqueues[] where the HOST_COMMAND/EVENT/DATA
 *                triplet starts, or -1 if this instance has no host-role
 *                VP (in which case those queues do not exist on the wire
 *                and must not be negotiated).
 * @dev_vq_base: index into vqueues[] where the DEV_COMMAND/EVENT/DATA
 *               triplet starts, or -1 if this instance has no
 *               device-role VP.
 * @role_vq_base: index into vqueues[] where the ROLE_COMMAND/EVENT pair
 *               starts, or -1 if this instance has neither a host-role
 *               nor a device-role VP. Used to query each port's role via
 *               virtio_usb_rsw_get_role(), since with both host_role and
 *               device_role negotiated a port's own role is otherwise
 *               ambiguous.
 * @switch_role: flag indicating support for dynamically switching roles
 * @started: True once probe() has finished bringing up every VP - guards
 *           notify callbacks against running before setup is complete.
 * @vq_host_data_rx_work: Kernel work draining the host data queue, shared
 *                        across every host-role VP.
 * @vq_host_evt_work: Kernel work draining the host event queue, shared
 *                     across every host-role VP.
 * @vq_dev_data_rx_work: Kernel work draining the device data queue, shared
 *                       across every device-role port.
 * @vq_dev_event_work: Kernel work draining the device event queue, shared
 *                      across every device-role port.
 * @rsw: Device-wide role-switch state, see role_switch.h.
 * @data_tag_seq: Source of data request tags, see virtio_usb_data_tag_next().
 */
struct virtio_usb {
	struct virtio_device *vdev;
	struct virtio_usb_queue *vqueues;
	struct virtio_usb_port *vports;
	u32 nports;
	u32 nvqs;
	bool host_role;
	bool device_role;
	int host_vq_base;
	int dev_vq_base;
	int role_vq_base;
	bool switch_role;
	bool started;
	struct work_struct vq_host_data_rx_work;
	struct work_struct vq_host_evt_work;
	struct work_struct vq_dev_data_rx_work;
	struct work_struct vq_dev_event_work;
	struct virtio_usb_rsw *rsw;
	atomic64_t data_tag_seq;
};

/**
 * virtio_usb_data_tag_next() - Get a tag for a new data request submission.
 * @vusb: VirtIO USB device.
 *
 * The tag identifies one submission of a data request to the device and is
 * what a HOST_CANCEL/DEV_CANCEL refers to. It must not be derived from the
 * request's address: a usb_request is queued again with the same address,
 * and a freed request's memory is soon reused for the next one, so a cancel
 * still in flight for an earlier submission would match the new one and
 * cancel it. A 64-bit counter never repeats in practice.
 *
 * Context: Any context.
 * Return: A tag not used by any earlier submission.
 */
static inline u64 virtio_usb_data_tag_next(struct virtio_usb *vusb)
{
	return (u64)atomic64_inc_return(&vusb->data_tag_seq);
}

/**
 * struct virtio_usb_queue - Virtqueue wrapper structure.
 * @name: Name of the virtqueue.
 * @callback: Used to synchronize access to a virtqueue.
 * @vqueue: Underlying virtqueue.
 * @lock: Used to synchronize access to a virtqueue.
 * @process: queue process callback function
 * @stop: queue stop callback function
 */
struct virtio_usb_queue {
	const char *name;
	vq_callback_t *callback;
	struct virtqueue *vqueue;
	spinlock_t lock;
	void (*process)(struct virtio_usb *vusb, void *buf);
	void (*stop)(struct virtio_usb *vusb, struct virtio_usb_queue *vq);
};

/**
 * struct virtio_usb_vq_desc - Read-only virtqueue template.
 * @name: Name of the virtqueue.
 * @callback: Virtqueue notification callback function.
 * @process: queue process callback function.
 * @stop: queue stop callback function.
 *
 * Immutable per-role virtqueue description, copied into a fresh
 * per-instance struct virtio_usb_queue during probe() instead of being
 * shared directly - so that multiple probed virtio_usb instances never
 * alias the same struct virtqueue.
 */
struct virtio_usb_vq_desc {
	const char *name;
	vq_callback_t *callback;
	void (*process)(struct virtio_usb *vusb, void *buf);
	void (*stop)(struct virtio_usb *vusb, struct virtio_usb_queue *vq);
};

/* Command completion timeout in milliseconds. One second is enough for
 * everything the command queue is used for.
 */
#define VIRTIO_USB_CMD_TIMEOUT_MS MSEC_PER_SEC

#endif /* VIRTIO_USB_CONTROLLER_H */
