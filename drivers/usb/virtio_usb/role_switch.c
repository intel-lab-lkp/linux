// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * virtio_usb: VirtIO USB device
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/mutex.h>
#include "controller.h"
#include "host.h"
#include "role_switch.h"
#include "vq_common.h"

// for usb_role enum from include/linux/usb/role.h
static const char * const role_switch_role_names[] = {
	"USB_ROLE_NONE", "USB_ROLE_HOST", "USB_ROLE_DEVICE"
};

/**
 * virtio_usb_rsw_role_set() - Ask the device to put a port into a role.
 * @vusb: VirtIO USB device.
 * @port_id: Dual-role port.
 * @role: Target role, VIRTIO_USB_ROLE_HOST or VIRTIO_USB_ROLE_DEVICE.
 *
 * ROLE_SET is idempotent: the device performs the whole transition before it
 * replies, and replies OK without doing anything if the port is already in
 * @role.
 *
 * Context: Process context.
 * Return: 0 on success, -errno on failure.
 */
static int virtio_usb_rsw_role_set(struct virtio_usb *vusb, u32 port_id,
				   u32 role)
{
	struct virtio_usb_role_set *request;
	struct virtio_usb_cmd *cmd;
	int rc;

	cmd = virtio_usb_cmd_alloc(sizeof(*request),
				   sizeof(struct virtio_usb_cmd_status),
				   GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	request = virtio_usb_cmd_request(cmd);
	request->hdr.code = cpu_to_le32(VIRTIO_USB_CMD_ROLE_SET);
	request->hdr.port = cpu_to_le32(port_id);
	request->role = cpu_to_le32(role);
	cmd->msg.queue = vusb->rsw->oqs[VIRTIO_USB_VQ_COMMAND_IDX];

	rc = virtio_usb_cmd_send_sync(vusb, NULL, NULL, cmd);
	if (rc)
		pr_err("%s port %u: virtio_usb_cmd_send_sync() error %d\n",
		       __func__, port_id, rc);

	return rc;
}

/**
 * virtio_usb_rsw_sync_locked() - Bring a port in line with the device's role.
 * @vusb: VirtIO USB device.
 * @port_id: Dual-role port.
 *
 * Reads the port's role from the device and, if it differs from the cached
 * one, creates or destroys the port's HCD accordingly. Used both after a
 * guest ROLE_SET and for a ROLE_CHANGE event; if the role did not change it
 * does nothing, so handling the same transition twice is harmless.
 *
 * Whether the port is dual-role is fixed at probe time and not updated
 * here: the role switch was registered based on it, and is unregistered
 * on remove regardless of what the device reports later.
 *
 * Context: Process context, vport->rsw->lock held.
 * Return: 0 on success, -errno on failure.
 */
static int virtio_usb_rsw_sync_locked(struct virtio_usb *vusb, u32 port_id)
{
	struct virtio_usb_port *vport = &vusb->vports[port_id];
	u32 status, role, supported_role, old_role = vport->role;
	int rc;

	lockdep_assert_held(&vport->rsw->lock);

	status = virtio_usb_rsw_get_role(vusb, port_id, &role, &supported_role);
	if (status != VIRTIO_USB_S_OK) {
		pr_err("%s port %u: virtio_usb_rsw_get_role status %d\n",
		       __func__, port_id, status);
		return -EIO;
	}
	if (role != VIRTIO_USB_ROLE_HOST && role != VIRTIO_USB_ROLE_DEVICE)
		return -EIO;

	/* A port's usb_hcd/root hub is only supposed to exist while that
	 * port is actually in host role - it's immediately visible to the
	 * rest of the kernel (lsusb, udev, ...) the moment usb_add_hcd()
	 * runs, unlike the device-role side's vudc, which stays dormant
	 * and kernel-invisible until a later BIND event. So, unlike vudc
	 * (already unconditionally pre-allocated for every dual-role
	 * port at probe time, regardless of its current role - see
	 * virtio_usb_probe()), vhc must be created/destroyed dynamically,
	 * exactly at the moment a port's role actually changes.
	 */
	if (role != old_role && role == VIRTIO_USB_ROLE_HOST) {
		rc = virtio_usb_hc_vp_init(vusb, port_id);
		if (rc) {
			pr_err("%s virtio_usb_hc_vp_init() port=%u error(%d)\n",
			       __func__, port_id, rc);
			/* Leave vport->role at its old value: reporting a
			 * host role with no working HCD behind it would be
			 * worse than not switching at all.
			 */
			return rc;
		}
	} else if (role != old_role && old_role == VIRTIO_USB_ROLE_HOST) {
		virtio_usb_hc_vp_deinit(vusb, port_id);
	}

	WRITE_ONCE(vport->role, role);
	if (role != old_role)
		pr_info("%s port %u: the new role (%s) is set\n", __func__,
			port_id,
			role == VIRTIO_USB_ROLE_DEVICE ?
				"VIRTIO_USB_ROLE_DEVICE" :
				"VIRTIO_USB_ROLE_HOST");

	return 0;
}

static int vusb_set_role_cb(struct usb_role_switch *sw, enum usb_role role)
{
	struct virtio_usb_port *vport = usb_role_switch_get_drvdata(sw);
	struct virtio_usb_port_rsw *vport_rsw = vport->rsw;
	int rc, sync_rc;
	u32 target;

	pr_info("%s set_role to %s\n", __func__, role_switch_role_names[role]);

	switch (role) {
	case USB_ROLE_HOST:
		target = VIRTIO_USB_ROLE_HOST;
		break;
	case USB_ROLE_DEVICE:
		target = VIRTIO_USB_ROLE_DEVICE;
		break;
	default:
		/* A virtio-usb port is always either host or device. */
		return -EINVAL;
	}

	/* The device completes the transition before it answers ROLE_SET,
	 * so do the whole switch here, under the port lock: a concurrent
	 * request or ROLE_CHANGE event waits for it and then sees the new
	 * role. ROLE_SET is sent even if the cached role already matches,
	 * so a role change whose event was lost is picked up here too.
	 *
	 * Resync even if ROLE_SET failed: on a timeout or a signal the
	 * device may still have switched (or be about to), and the cached
	 * role and the HCD must follow what the device actually reports.
	 * Report the ROLE_SET error to the caller in that case.
	 */
	mutex_lock(&vport_rsw->lock);
	rc = virtio_usb_rsw_role_set(vport_rsw->vusb, vport_rsw->port_id,
				     target);
	sync_rc =
		virtio_usb_rsw_sync_locked(vport_rsw->vusb, vport_rsw->port_id);
	mutex_unlock(&vport_rsw->lock);

	return rc ? rc : sync_rc;
}

static enum usb_role vusb_get_role_cb(struct usb_role_switch *sw)
{
	struct virtio_usb_port *vport = usb_role_switch_get_drvdata(sw);

	switch (READ_ONCE(vport->role)) {
	case VIRTIO_USB_ROLE_HOST:
		return USB_ROLE_HOST;
	case VIRTIO_USB_ROLE_DEVICE:
		return USB_ROLE_DEVICE;
	default:
		return USB_ROLE_NONE;
	}
}

static void virtio_usb_rsw_event_process(struct virtio_usb_event *event)
{
	struct virtio_usb *vusb = event->vusb;
	struct virtio_usb_role_event *evt = virtio_usb_event_buf(event);
	u32 port_id = le32_to_cpu(evt->port);
	struct virtio_usb_port *vport;
	int rc;

	if (le32_to_cpu(evt->code) != VIRTIO_USB_EVT_ROLE_CHANGE) {
		pr_err("%s wrong event code %d\n", __func__,
		       le32_to_cpu(evt->code));
		return;
	}

	if (!vusb->vports || port_id >= vusb->nports) {
		pr_err("%s port %u invalid (nports=%u)\n", __func__, port_id,
		       vusb->nports);
		return;
	}
	vport = &vusb->vports[port_id];

	/* A role switch only exists for ports that support switching (see
	 * virtio_usb_rsw_sysfs_init()); a ROLE_CHANGE for any other port is
	 * a backend bug - ignore it rather than dereferencing NULL.
	 */
	if (!vport->rsw || !vport->rsw->sw) {
		pr_err("%s ROLE_CHANGE for non-switchable port %u\n", __func__,
		       port_id);
		return;
	}

	pr_info("%s port %u VIRTIO_USB_EVT_ROLE_CHANGE\n", __func__, port_id);

	/* Either a device-initiated switch, or the echo of a guest ROLE_SET
	 * that vusb_set_role_cb() has already handled.
	 */
	mutex_lock(&vport->rsw->lock);
	rc = virtio_usb_rsw_sync_locked(vusb, port_id);
	mutex_unlock(&vport->rsw->lock);
	if (rc)
		pr_err("%s port %u: sync error %d\n", __func__, port_id, rc);
}

/**
 * virtio_usb_rsw_event_work() - role event queue receive worker.
 * @work: Kernel work to handle event completion.
 *
 * Context: Process context.
 */
static void virtio_usb_rsw_event_work(struct work_struct *work)
{
	struct virtio_usb_rsw *rsw =
		container_of(work, struct virtio_usb_rsw, event_process_work);
	struct virtio_usb_queue *evtq = rsw->oqs[VIRTIO_USB_VQ_EVENT_IDX];

	virtio_usb_evt_work(evtq, virtio_usb_rsw_event_process);
}

/**
 * virtio_usb_rsw_event_populate() - Add events to the role event queue.
 * @vusb: VirtIO USB device.
 *
 * Context: Any context.
 * Return: 0 on success -errno on failure.
 */
static int virtio_usb_rsw_event_populate(struct virtio_usb *vusb)
{
	struct virtio_usb_queue *evt_queue =
		vusb->rsw->oqs[VIRTIO_USB_VQ_EVENT_IDX];
	struct virtio_usb_event *events;

	events = virtio_usb_events_alloc(vusb, evt_queue,
					 sizeof(struct virtio_usb_role_event));
	if (!events)
		return -ENOMEM;

	return virtio_usb_events_populate(events);
}

/**
 * virtio_usb_rsw_sysfs_deinit() - Unregister the per-port role switches.
 * @vusb: VirtIO USB device.
 *
 * Must run before the host VPs are torn down: unregistering waits for a
 * vusb_set_role_cb() in progress, which may create or destroy a port's HCD,
 * and no new one can start afterwards.
 *
 * Context: Process context.
 */
void virtio_usb_rsw_sysfs_deinit(struct virtio_usb *vusb)
{
	if (!vusb->vports)
		return;

	for (int i = 0; i < vusb->nports; ++i) {
		struct virtio_usb_port *vport = &vusb->vports[i];

		/* Only what was actually registered: a probe failure before
		 * virtio_usb_rsw_sysfs_init() leaves rsw NULL, a failed or
		 * earlier deinit leaves sw NULL.
		 */
		if (!vport->rsw || !vport->rsw->sw)
			continue;

		usb_role_switch_unregister(vport->rsw->sw);
		vport->rsw->sw = NULL;
		kfree(vport->rsw->sysfs_name);
		vport->rsw->sysfs_name = NULL;
	}
}

static int rsw_vport_init(struct virtio_usb *vusb, int port_id)
{
	struct device *dev = &vusb->vdev->dev;
	struct virtio_usb_port *vport = &vusb->vports[port_id];
	struct virtio_usb_port_rsw *vport_rsw = vport->rsw;
	struct usb_role_switch_desc desc = { 0 };

	/* Reuse the devm allocation of an earlier probe of this device. */
	if (!vport_rsw) {
		vport_rsw = devm_kzalloc(dev, sizeof(*vport_rsw), GFP_KERNEL);
		if (!vport_rsw)
			return -ENOMEM;
		mutex_init(&vport_rsw->lock);
	}

	vport_rsw->vusb = vusb;
	vport_rsw->port_id = port_id;
	vport_rsw->sysfs_name = kasprintf(GFP_KERNEL, "port%u", port_id);

	desc.name = vport_rsw->sysfs_name;
	desc.set = vusb_set_role_cb;
	desc.get = vusb_get_role_cb;
	desc.driver_data = vport;
	desc.fwnode = NULL;
	desc.allow_userspace_control = true;

	/* vusb_set_role_cb() can be called as soon as the switch is
	 * registered, so vport->rsw must already be set.
	 */
	vport->rsw = vport_rsw;
	vport_rsw->sw = usb_role_switch_register(dev, &desc);
	if (IS_ERR(vport_rsw->sw)) {
		int rc = PTR_ERR(vport_rsw->sw);

		dev_err(dev, "port%u: usb_role_switch_register() failed: %d\n",
			port_id, rc);
		vport_rsw->sw = NULL;
		kfree(vport_rsw->sysfs_name);
		vport_rsw->sysfs_name = NULL;
		vport->rsw = NULL;
		return rc;
	}

	return 0;
}

int virtio_usb_rsw_init(struct virtio_usb *vusb)
{
	int rc;
	struct virtio_usb_rsw *rsw =
		devm_kzalloc(&vusb->vdev->dev, sizeof(*rsw), GFP_KERNEL);
	unsigned int i;

	if (!rsw)
		return -ENOMEM;

	rsw->vusb = vusb;
	vusb->rsw = rsw;
	for (i = 0; i < VIRTIO_USB_VQ_ROLE_MAX; i++)
		rsw->oqs[i] = &vusb->vqueues[vusb->role_vq_base + i];

	INIT_WORK((struct work_struct *)&rsw->event_process_work,
		  virtio_usb_rsw_event_work);

	rc = virtio_usb_rsw_event_populate(vusb);
	if (rc)
		return rc;

	return 0;
}

int virtio_usb_rsw_sysfs_init(struct virtio_usb *vusb)
{
	int i, rc;

	for (i = 0; i < vusb->nports; i++)
		if (vusb->vports[i].is_dual_role) {
			/* Skip if still registered - probe may be retried
			 * after a Virtio reset and the role switch device
			 * persists across retries. Calling
			 * usb_role_switch_register() again would return
			 * -EEXIST from device_register(). If it was
			 * unregistered, register it again.
			 */
			if (vusb->vports[i].rsw && vusb->vports[i].rsw->sw)
				continue;
			rc = rsw_vport_init(vusb, i);
			if (rc)
				return rc;
		}
	return 0;
}

void virtio_usb_rsw_deinit(struct virtio_usb *vusb)
{
	struct virtio_usb_rsw *rsw = vusb->rsw;

	if (!rsw)
		return;

	/*
	 * The role switches are already unregistered by
	 * virtio_usb_rsw_sysfs_deinit(), and event_process_work is already
	 * cancelled, both earlier in virtio_usb_remove().
	 */
	vusb->rsw = NULL;
}

/**
 * virtio_usb_rsw_evt_notify_cb() - role event virtqueue notification callback
 * @vqueue: Underlying event virtqueue.
 *
 * This callback function is called upon a vring interrupt request from the
 * device.
 *
 * Context: Interrupt context.
 */
static void virtio_usb_rsw_evt_notify_cb(struct virtqueue *vqueue)
{
	struct virtio_usb *vusb = vqueue->vdev->priv;

	if (!READ_ONCE(vusb->started) || !vusb->rsw)
		return;

	schedule_work(&vusb->rsw->event_process_work);
}

/* Send a role command and get a response.
 *
 * The function is implemented as synchronous. Design pattern is
 * virtio_can.c/virtio_can_send_ctrl_msg()
 */
u32 virtio_usb_rsw_get_role(struct virtio_usb *vusb, int port_id, u32 *role,
			    u32 *supported_role)
{
	struct virtio_usb_role_cmd_hdr *hdr;
	struct virtio_usb_role_info *resp;
	struct virtio_usb_cmd *cmd;
	u32 status = VIRTIO_USB_S_ERR_INTERNAL;
	int rc;

	cmd = virtio_usb_cmd_alloc(sizeof(*hdr), sizeof(*resp), GFP_KERNEL);
	if (!cmd)
		return status;

	hdr = virtio_usb_cmd_request(cmd);
	hdr->code = cpu_to_le32(VIRTIO_USB_CMD_ROLE_GET);
	hdr->port = cpu_to_le32(port_id);
	cmd->msg.queue = vusb->rsw->oqs[VIRTIO_USB_VQ_COMMAND_IDX];

	virtio_usb_cmd_ref(cmd);

	rc = virtio_usb_cmd_send_sync(vusb, NULL, NULL, cmd);

	if (rc) {
		pr_err("%s virtio_usb_cmd_send_sync() error %d\n", __func__,
		       rc);
		virtio_usb_cmd_unref(cmd);
		return status;
	}

	resp = virtio_usb_cmd_response(cmd);
	status = le32_to_cpu(resp->status.code);
	*role = le32_to_cpu(resp->role);
	*supported_role = le32_to_cpu(resp->supported_role);
	virtio_usb_cmd_unref(cmd);

	if (*role != VIRTIO_USB_ROLE_HOST && *role != VIRTIO_USB_ROLE_DEVICE) {
		pr_err("%s - wrong role (%d)\n", __func__, *role);
	} else {
		pr_info("%s role %s\n", __func__,
			*role == VIRTIO_USB_ROLE_HOST ?
				"VIRTIO_USB_ROLE_HOST" :
				"VIRTIO_USB_ROLE_DEVICE");
	}

	return status;
}

static void virtio_usb_rsw_evtq_stop_cb(struct virtio_usb *vusb,
					struct virtio_usb_queue *vq)
{
	/*
	 * Now that virtio_usb_rsw_get_role()/virtio_usb_rsw_role_set() go
	 * through the common, timeout-protected virtio_usb_cmd_send_sync()
	 * instead of blocking indefinitely on virtqueue_is_broken(), it's
	 * safe to cancel event_process_work directly here, same as every
	 * other role's own evtq stop callback.
	 */
	virtio_usb_evt_drain_stop_cb(
		vq, vusb->rsw ? &vusb->rsw->event_process_work : NULL);
}

const struct virtio_usb_vq_desc role_vqueues[VIRTIO_USB_VQ_ROLE_MAX] = {
	[VIRTIO_USB_VQ_COMMAND_IDX] = {
		.callback = virtio_usb_cmd_notify_cb,
		.name = "virtusb-role-cmd",
		.process = virtio_usb_cmd_process_cb,
		.stop = virtio_usb_cmdq_stop_cb,
	},
	[VIRTIO_USB_VQ_EVENT_IDX] = {
		.callback = virtio_usb_rsw_evt_notify_cb,
		.name = "virtusb-role-evt",
		.process = NULL,
		.stop = virtio_usb_rsw_evtq_stop_cb,
	},
};
