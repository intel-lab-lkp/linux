// SPDX-License-Identifier: GPL-2.0+
/*
 * virtio-snd: Virtio sound device
 * Copyright (C) 2021 OpenSynergy GmbH
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/virtio_config.h>
#include <sound/initval.h>
#include <uapi/linux/virtio_ids.h>

#include "virtio_card.h"

u32 virtsnd_msg_timeout_ms = MSEC_PER_SEC;
module_param_named(msg_timeout_ms, virtsnd_msg_timeout_ms, uint, 0644);
MODULE_PARM_DESC(msg_timeout_ms, "Message completion timeout in milliseconds");

static void virtsnd_remove(struct virtio_device *vdev);
static void virtsnd_recover_work(struct work_struct *work);

/**
 * virtsnd_event_send() - Add an event to the event queue.
 * @vqueue: Underlying event virtqueue.
 * @event: Event.
 * @notify: Indicates whether or not to send a notification to the device.
 * @gfp: Kernel flags for memory allocation.
 *
 * Context: Any context.
 */
static void virtsnd_event_send(struct virtqueue *vqueue,
			       struct virtio_snd_event *event, bool notify,
			       gfp_t gfp)
{
	struct scatterlist sg;
	struct scatterlist *psgs[1] = { &sg };

	/* reset event content */
	memset(event, 0, sizeof(*event));

	sg_init_one(&sg, event, sizeof(*event));

	if (virtqueue_add_sgs(vqueue, psgs, 0, 1, event, gfp) || !notify)
		return;

	if (virtqueue_kick_prepare(vqueue))
		virtqueue_notify(vqueue);
}

/**
 * virtsnd_event_dispatch() - Dispatch an event from the device side.
 * @snd: VirtIO sound device.
 * @event: VirtIO sound event.
 *
 * Context: Any context.
 */
static void virtsnd_event_dispatch(struct virtio_snd *snd,
				   struct virtio_snd_event *event)
{
	switch (le32_to_cpu(event->hdr.code)) {
	case VIRTIO_SND_EVT_JACK_CONNECTED:
	case VIRTIO_SND_EVT_JACK_DISCONNECTED:
		virtsnd_jack_event(snd, event);
		break;
	case VIRTIO_SND_EVT_PCM_PERIOD_ELAPSED:
	case VIRTIO_SND_EVT_PCM_XRUN:
		virtsnd_pcm_event(snd, event);
		break;
	case VIRTIO_SND_EVT_CTL_NOTIFY:
		virtsnd_kctl_event(snd, event);
		break;
	}
}

static void virtsnd_event_drain_locked(struct virtio_snd *snd,
				       struct virtqueue *vqueue)
{
	struct virtio_snd_event *event;
	u32 length;

	lockdep_assert_held(&virtsnd_event_queue(snd)->lock);
	do {
		virtqueue_disable_cb(vqueue);
		while ((event = virtqueue_get_buf(vqueue, &length))) {
			virtsnd_event_dispatch(snd, event);
			virtsnd_event_send(vqueue, event, true, GFP_ATOMIC);
		}
	} while (!virtqueue_enable_cb(vqueue));
}

/**
 * virtsnd_event_notify_cb() - Dispatch all reported events from the event queue.
 * @vqueue: Underlying event virtqueue.
 *
 * This callback function is called upon a vring interrupt request from the
 * device.
 *
 * Context: Interrupt context.
 */
static void virtsnd_event_notify_cb(struct virtqueue *vqueue)
{
	struct virtio_snd *snd = vqueue->vdev->priv;
	struct virtio_snd_queue *queue = virtsnd_event_queue(snd);

	guard(spinlock_irqsave)(&queue->lock);
	if (queue->vqueue != vqueue || !snd->event_vq_enabled)
		return;
	virtsnd_event_drain_locked(snd, vqueue);
}

/**
 * virtsnd_find_vqs() - Enumerate and initialize all virtqueues.
 * @snd: VirtIO sound device.
 *
 * After calling this function, the event queue is disabled.
 *
 * Context: Any context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_find_vqs(struct virtio_snd *snd)
{
	struct virtio_device *vdev = snd->vdev;
	struct virtqueue_info vqs_info[VIRTIO_SND_VQ_MAX] = {
		[VIRTIO_SND_VQ_CONTROL] = { "virtsnd-ctl",
					    virtsnd_ctl_notify_cb },
		[VIRTIO_SND_VQ_EVENT] = { "virtsnd-event",
					  virtsnd_event_notify_cb },
		[VIRTIO_SND_VQ_TX] = { "virtsnd-tx",
				       virtsnd_pcm_tx_notify_cb },
		[VIRTIO_SND_VQ_RX] = { "virtsnd-rx",
				       virtsnd_pcm_rx_notify_cb },
	};
	struct virtqueue *vqs[VIRTIO_SND_VQ_MAX] = { 0 };
	unsigned int i;
	unsigned int n;
	int rc;

	rc = virtio_find_vqs(vdev, VIRTIO_SND_VQ_MAX, vqs, vqs_info, NULL);
	if (rc) {
		dev_err(&vdev->dev, "failed to initialize virtqueues\n");
		return rc;
	}

	for (i = 0; i < VIRTIO_SND_VQ_MAX; ++i)
		snd->queues[i].vqueue = vqs[i];
	snd->vqs_initialized = true;

	/* Allocate events and populate the event queue */
	virtqueue_disable_cb(vqs[VIRTIO_SND_VQ_EVENT]);

	n = virtqueue_get_vring_size(vqs[VIRTIO_SND_VQ_EVENT]);

	snd->event_msgs = kmalloc_objs(*snd->event_msgs, n);
	if (!snd->event_msgs)
		return -ENOMEM;

	for (i = 0; i < n; ++i)
		virtsnd_event_send(vqs[VIRTIO_SND_VQ_EVENT],
				   &snd->event_msgs[i], false, GFP_KERNEL);

	return 0;
}

/**
 * virtsnd_enable_event_vq() - Enable the event virtqueue.
 * @snd: VirtIO sound device.
 *
 * Context: Any context.
 */
static void virtsnd_enable_event_vq(struct virtio_snd *snd)
{
	struct virtio_snd_queue *queue = virtsnd_event_queue(snd);

	guard(spinlock_irqsave)(&queue->lock);
	if (!queue->vqueue)
		return;
	snd->event_vq_enabled = true;
	if (!virtqueue_enable_cb(queue->vqueue))
		virtsnd_event_drain_locked(snd, queue->vqueue);
}

/**
 * virtsnd_disable_event_vq() - Disable the event virtqueue.
 * @snd: VirtIO sound device.
 *
 * Context: Any context.
 */
static void virtsnd_disable_event_vq(struct virtio_snd *snd)
{
	struct virtio_snd_queue *queue = virtsnd_event_queue(snd);
	struct virtio_snd_event *event;
	bool dispatch_events;
	u32 length;

	guard(spinlock_irqsave)(&queue->lock);
	dispatch_events = snd->event_vq_enabled;
	snd->event_vq_enabled = false;
	if (queue->vqueue) {
		virtqueue_disable_cb(queue->vqueue);
		while ((event = virtqueue_get_buf(queue->vqueue, &length))) {
			/* Reclaim used buffers even when failed probe cannot dispatch. */
			if (dispatch_events)
				virtsnd_event_dispatch(snd, event);
		}
	}
}

/**
 * virtsnd_build_devs() - Read configuration and build ALSA devices.
 * @snd: VirtIO sound device.
 *
 * Context: Any context that permits to sleep.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_build_devs(struct virtio_snd *snd)
{
	struct virtio_device *vdev = snd->vdev;
	struct device *dev = &vdev->dev;
	int rc;

	rc = snd_card_new(dev, SNDRV_DEFAULT_IDX1, SNDRV_DEFAULT_STR1,
			  THIS_MODULE, 0, &snd->card);
	if (rc < 0)
		return rc;

	snd->card->private_data = snd;

	strscpy(snd->card->driver, VIRTIO_SND_CARD_DRIVER,
		sizeof(snd->card->driver));
	strscpy(snd->card->shortname, VIRTIO_SND_CARD_NAME,
		sizeof(snd->card->shortname));
	if (dev->parent->bus)
		snprintf(snd->card->longname, sizeof(snd->card->longname),
			 VIRTIO_SND_CARD_NAME " at %s/%s/%s",
			 dev->parent->bus->name, dev_name(dev->parent),
			 dev_name(dev));
	else
		snprintf(snd->card->longname, sizeof(snd->card->longname),
			 VIRTIO_SND_CARD_NAME " at %s/%s",
			 dev_name(dev->parent), dev_name(dev));

	rc = virtsnd_jack_parse_cfg(snd);
	if (rc)
		return rc;

	rc = virtsnd_pcm_parse_cfg(snd);
	if (rc)
		return rc;

	rc = virtsnd_chmap_parse_cfg(snd);
	if (rc)
		return rc;

	if (virtio_has_feature(vdev, VIRTIO_SND_F_CTLS)) {
		rc = virtsnd_kctl_parse_cfg(snd);
		if (rc)
			return rc;
	}

	if (snd->njacks) {
		rc = virtsnd_jack_build_devs(snd);
		if (rc)
			return rc;
	}

	if (snd->nsubstreams) {
		rc = virtsnd_pcm_build_devs(snd);
		if (rc)
			return rc;
	}

	if (snd->nchmaps) {
		rc = virtsnd_chmap_build_devs(snd);
		if (rc)
			return rc;
	}

	if (snd->nkctls) {
		rc = virtsnd_kctl_build_devs(snd);
		if (rc)
			return rc;
	}

	return snd_card_register(snd->card);
}

/**
 * virtsnd_validate() - Validate if the device can be started.
 * @vdev: VirtIO parent device.
 *
 * Context: Any context.
 * Return: 0 on success, -EINVAL on failure.
 */
static int virtsnd_validate(struct virtio_device *vdev)
{
	if (!vdev->config->get) {
		dev_err(&vdev->dev, "configuration access disabled\n");
		return -EINVAL;
	}

	if (!virtio_has_feature(vdev, VIRTIO_F_VERSION_1)) {
		dev_err(&vdev->dev,
			"device does not comply with spec version 1.x\n");
		return -EINVAL;
	}

	if (!virtsnd_msg_timeout_ms) {
		dev_err(&vdev->dev, "msg_timeout_ms value cannot be zero\n");
		return -EINVAL;
	}

	if (virtsnd_pcm_validate(vdev))
		return -EINVAL;

	return 0;
}

/**
 * virtsnd_probe() - Create and initialize the device.
 * @vdev: VirtIO parent device.
 *
 * Context: Any context that permits to sleep.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_probe(struct virtio_device *vdev)
{
	struct virtio_snd *snd;
	unsigned int i;
	int rc;

	snd = devm_kzalloc(&vdev->dev, sizeof(*snd), GFP_KERNEL);
	if (!snd)
		return -ENOMEM;

	snd->vdev = vdev;
	INIT_LIST_HEAD(&snd->ctl_msgs);
	INIT_LIST_HEAD(&snd->pcm_list);
	INIT_DELAYED_WORK(&snd->recover_work, virtsnd_recover_work);
	init_waitqueue_head(&snd->recover_wait);
	/* Recovery needs the complete device; probe enables it last. */
	disable_delayed_work(&snd->recover_work);
	snd->recover_next = jiffies;

	vdev->priv = snd;

	for (i = 0; i < VIRTIO_SND_VQ_MAX; ++i)
		spin_lock_init(&snd->queues[i].lock);

	rc = virtsnd_find_vqs(snd);
	if (rc)
		goto on_exit;

	virtio_device_ready(vdev);

	rc = virtsnd_build_devs(snd);
	if (rc)
		goto on_exit;

	virtsnd_enable_event_vq(snd);
	enable_delayed_work(&snd->recover_work);

on_exit:
	if (rc)
		virtsnd_remove(vdev);

	return rc;
}

/**
 * virtsnd_reset_vqs() - Stop device access and unmap outstanding buffers.
 * @snd: VirtIO sound device.
 *
 * Context: Any context that permits to sleep.
 */
static void virtsnd_reset_vqs(struct virtio_snd *snd)
{
	struct virtio_device *vdev = snd->vdev;
	unsigned int i;

	for (i = 0; snd->substreams && i < snd->nsubstreams; ++i) {
		struct virtio_pcm_substream *vss = &snd->substreams[i];
		struct virtio_snd_queue *queue = virtsnd_pcm_queue(vss);

		guard(spinlock_irqsave)(&queue->lock);
		guard(spinlock)(&vss->lock);
		vss->reset_epoch++;
		vss->resetting = true;
		vss->prepared = false;
		vss->preparing = false;
		vss->device_running = false;
		vss->release_required = false;
		vss->control_uncertain = false;
		vss->control_late = 0;
		vss->io_flush_failed = false;
		vss->capture_reset_observing = false;
		vss->xfer_enabled = false;
		vss->suspended = true;
		/* Waiters observe resetting and return instead of timing out. */
		wake_up_all(&vss->control_wait);
	}
	virtio_reset_device(vdev);

	/* Deleting a virtqueue does not unmap its outstanding descriptors. */
	for (i = 0; i < VIRTIO_SND_VQ_MAX; ++i) {
		struct virtio_snd_queue *queue = &snd->queues[i];
		unsigned long flags;
		void *msg;

		spin_lock_irqsave(&queue->lock, flags);
		if (queue->vqueue)
			while ((msg = virtqueue_detach_unused_buf(queue->vqueue)))
				if (i == VIRTIO_SND_VQ_TX || i == VIRTIO_SND_VQ_RX)
					virtsnd_pcm_msg_cancel(msg);
		if (i == VIRTIO_SND_VQ_EVENT)
			snd->event_vq_enabled = false;
		/* IRQ callbacks must never see a detached ring as live. */
		queue->vqueue = NULL;
		spin_unlock_irqrestore(&queue->lock, flags);
	}
	if (snd->vqs_initialized) {
		vdev->config->del_vqs(vdev);
		snd->vqs_initialized = false;
	}
}

/**
 * virtsnd_cancel_period_work() - Drain PCM work after control cleanup.
 * @snd: VirtIO sound device.
 *
 * Must follow control message cleanup, which wakes work blocked on a PCM
 * control request.
 *
 * Context: Any context that permits to sleep.
 */
static void virtsnd_cancel_period_work(struct virtio_snd *snd)
{
	unsigned int i;

	for (i = 0; snd->substreams && i < snd->nsubstreams; ++i) {
		struct virtio_pcm_substream *vss = &snd->substreams[i];

		cancel_work_sync(&vss->elapsed_period);
		guard(spinlock_irqsave)(&vss->lock);
		vss->stopped = false;
		vss->xfer_xrun = false;
		vss->pause_restart_state = VIRTSND_PCM_PAUSE_RESTART_NONE;
	}
}

/**
 * virtsnd_remove() - Remove VirtIO and ALSA devices.
 * @vdev: VirtIO parent device.
 *
 * Context: Any context that permits to sleep.
 */
static void virtsnd_remove(struct virtio_device *vdev)
{
	struct virtio_snd *snd = vdev->priv;
	unsigned int i;

	disable_delayed_work_sync(&snd->recover_work);
	virtsnd_disable_event_vq(snd);

	if (snd->card)
		snd_card_free(snd->card);

	virtsnd_ctl_msg_cancel_all(snd);

	virtsnd_reset_vqs(snd);
	/* Wake PCM workers blocked on control replies before draining them. */
	virtsnd_ctl_msg_cleanup(snd);
	virtsnd_cancel_period_work(snd);

	for (i = 0; snd->substreams && i < snd->nsubstreams; ++i) {
		struct virtio_pcm_substream *vss = &snd->substreams[i];

		virtsnd_pcm_msg_free(vss);
	}

	kfree(snd->event_msgs);
}

/**
 * virtsnd_quiesce() - Stop device access and retire outstanding requests.
 * @snd: VirtIO sound device.
 *
 * Context: Any context that permits to sleep.
 */
static void virtsnd_quiesce(struct virtio_snd *snd)
{
	virtsnd_disable_event_vq(snd);
	virtsnd_ctl_msg_cancel_all(snd);

	virtsnd_reset_vqs(snd);
	/* Wake PCM workers blocked on control replies before draining them. */
	virtsnd_ctl_msg_cleanup(snd);
	virtsnd_cancel_period_work(snd);

	kfree(snd->event_msgs);
	snd->event_msgs = NULL;
}

/**
 * virtsnd_restart() - Reinitialize virtqueues after a device reset.
 * @snd: VirtIO sound device.
 *
 * Context: Any context that permits to sleep.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_restart(struct virtio_snd *snd)
{
	unsigned int i;
	int rc;

	rc = virtsnd_find_vqs(snd);
	if (rc) {
		virtsnd_reset_vqs(snd);
		return rc;
	}

	virtio_device_ready(snd->vdev);
	virtsnd_ctl_msg_enable(snd);

	for (i = 0; i < snd->nsubstreams; ++i) {
		struct virtio_pcm_substream *vss = &snd->substreams[i];

		guard(spinlock_irqsave)(&vss->lock);
		vss->resetting = false;
	}
	virtsnd_enable_event_vq(snd);

	return 0;
}

/* Minimum time between recovery resets of one device. */
#define VIRTSND_RECOVER_INTERVAL_MS	30000

static bool virtsnd_recover_needed(struct virtio_snd *snd)
{
	unsigned int i;

	for (i = 0; snd->substreams && i < snd->nsubstreams; ++i) {
		struct virtio_pcm_substream *vss = &snd->substreams[i];

		guard(spinlock_irqsave)(&vss->lock);
		if (vss->resetting)
			continue;
		if (vss->control_uncertain ||
		    vss->pause_restart_state ==
		    VIRTSND_PCM_PAUSE_RESTART_RESET_REQUIRED ||
		    (vss->io_flush_failed && vss->msg_count))
			return true;
	}

	return false;
}

/**
 * virtsnd_recover_work() - Reset the device when a PCM state stays unknown.
 * @work: Recovery work of the sound device.
 *
 * A control reply or released I/O request that never returns leaves its PCM
 * stream unusable. Suspend the open streams so applications prepare them
 * again, then reset the device with the transport reset sequence.
 *
 * Context: Process context.
 */
static void virtsnd_recover_work(struct work_struct *work)
{
	struct virtio_snd *snd = container_of(to_delayed_work(work),
					      struct virtio_snd, recover_work);
	struct virtio_device *vdev = snd->vdev;
	struct virtio_pcm *vpcm;
	unsigned int i;
	int rc;

	if (!virtsnd_recover_needed(snd))
		return;

	if (time_before(jiffies, snd->recover_next)) {
		queue_delayed_work(system_dfl_wq, &snd->recover_work,
				   snd->recover_next - jiffies);
		return;
	}
	snd->recover_next = jiffies +
			    msecs_to_jiffies(VIRTSND_RECOVER_INTERVAL_MS);

	dev_warn(&vdev->dev, "PCM device state is unknown; resetting device\n");

	WRITE_ONCE(snd->recovering, true);
	for (i = 0; i < snd->nsubstreams; ++i)
		wake_up_all(&snd->substreams[i].control_wait);

	/* Applications observe -ESTRPIPE and prepare their streams again. */
	list_for_each_entry(vpcm, &snd->pcm_list, list)
		snd_pcm_suspend_all(vpcm->pcm);

	rc = virtio_device_reset_prepare(vdev);
	if (!rc)
		rc = virtio_device_reset_done(vdev);
	WRITE_ONCE(snd->recover_failed, !!rc);
	/* Publish the result before releasing configuration waiters. */
	smp_store_release(&snd->recovering, false);
	wake_up_all(&snd->recover_wait);

	if (rc) {
		/*
		 * Wake configuration waiters before disconnect, which waits for
		 * their ALSA power references to be released.
		 */
		dev_err(&vdev->dev, "device recovery reset failed: %d; disconnecting\n",
			rc);
		snd_card_disconnect(snd->card);
	}
}

/**
 * virtsnd_recover_wait() - Wait until a recovery reset has finished.
 * @snd: VirtIO sound device.
 *
 * Applications prepare their streams again as soon as recovery suspends
 * them. Configuring a stream must wait until the reset has completed.
 *
 * Context: Process context. The caller must not hold the PCM open mutex or
 *          a substream lifecycle lock, which recovery takes.
 * Return: 0, -ENODEV if recovery failed, or -ERESTARTSYS if killed.
 */
int virtsnd_recover_wait(struct virtio_snd *snd)
{
	int rc;

	rc = wait_event_killable(snd->recover_wait,
				 /* Pair with recovery's result publication. */
				 !smp_load_acquire(&snd->recovering));
	if (rc)
		return rc;
	return READ_ONCE(snd->recover_failed) ? -ENODEV : 0;
}

/**
 * virtsnd_recover_schedule() - Request a recovery check.
 * @snd: VirtIO sound device.
 * @delay: Time before the check, in jiffies. Zero brings a pending check
 *         forward.
 *
 * Context: Any context.
 */
void virtsnd_recover_schedule(struct virtio_snd *snd, unsigned long delay)
{
	if (delay)
		queue_delayed_work(system_dfl_wq, &snd->recover_work, delay);
	else
		mod_delayed_work(system_dfl_wq, &snd->recover_work, 0);
}

/*
 * Transport resets and driver recovery use the freeze and restore sequence.
 * Recovery calls these callbacks from its own work item.
 */
static int virtsnd_reset_prepare(struct virtio_device *vdev)
{
	struct virtio_snd *snd = vdev->priv;

	if (current_work() != &snd->recover_work.work)
		disable_delayed_work_sync(&snd->recover_work);
	virtsnd_quiesce(snd);

	return 0;
}

static int virtsnd_reset_done(struct virtio_device *vdev)
{
	struct virtio_snd *snd = vdev->priv;
	int rc;

	rc = virtsnd_restart(snd);
	if (current_work() != &snd->recover_work.work)
		enable_delayed_work(&snd->recover_work);

	return rc;
}

#ifdef CONFIG_PM_SLEEP
/**
 * virtsnd_freeze() - Suspend device.
 * @vdev: VirtIO parent device.
 *
 * Context: Any context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_freeze(struct virtio_device *vdev)
{
	struct virtio_snd *snd = vdev->priv;

	disable_delayed_work_sync(&snd->recover_work);
	virtsnd_quiesce(snd);

	return 0;
}

/**
 * virtsnd_restore() - Resume device.
 * @vdev: VirtIO parent device.
 *
 * Context: Any context.
 * Return: 0 on success, -errno on failure.
 */
static int virtsnd_restore(struct virtio_device *vdev)
{
	struct virtio_snd *snd = vdev->priv;
	int rc;

	rc = virtsnd_restart(snd);
	enable_delayed_work(&snd->recover_work);

	return rc;
}
#endif /* CONFIG_PM_SLEEP */

static const struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_SOUND, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static unsigned int features[] = {
	VIRTIO_SND_F_CTLS
};

static struct virtio_driver virtsnd_driver = {
	.driver.name = KBUILD_MODNAME,
	.id_table = id_table,
	.feature_table = features,
	.feature_table_size = ARRAY_SIZE(features),
	.validate = virtsnd_validate,
	.probe = virtsnd_probe,
	.remove = virtsnd_remove,
	.reset_prepare = virtsnd_reset_prepare,
	.reset_done = virtsnd_reset_done,
#ifdef CONFIG_PM_SLEEP
	.freeze = virtsnd_freeze,
	.restore = virtsnd_restore,
#endif
};

module_virtio_driver(virtsnd_driver);

MODULE_DEVICE_TABLE(virtio, id_table);
MODULE_DESCRIPTION("Virtio sound card driver");
MODULE_LICENSE("GPL");
