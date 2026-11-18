// SPDX-License-Identifier: GPL-2.0
/*
 * Media events
 *
 * Copyright (C) 2019, 2026 Intel Corporation
 * Copyright (C) 2009--2010 Nokia Corporation.
 *
 * Based on V4L2 events in drivers/media/v4l2-core/v4l2-events.c .
 */

#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/export.h>

#include <media/media-device.h>
#include <media/media-event.h>
#include <media/media-fh.h>

static int media_evop_add(struct media_subscribed_evbase *mse, unsigned int elems)
{
	struct media_subscribed_event *sev = to_media_subscribed_event(mse);

	if (sev->ops && sev->ops->add)
		return sev->ops->add(sev, elems);

	return 0;
}

static void media_evop_del(struct media_subscribed_evbase *mse)
{
	struct media_subscribed_event *sev = to_media_subscribed_event(mse);

	if (sev->ops && sev->ops->del)
		sev->ops->del(sev);
}

static bool media_evop_replace(struct media_subscribed_evbase *mse,
			       struct media_evbase *old,
			       const void *new)
{
	struct media_subscribed_event *sev = to_media_subscribed_event(mse);

	if (sev->ops && sev->ops->replace) {
		sev->ops->replace(&to_media_kevent(old)->event, new);
		return true;
	}

	return false;
}

static void media_evop_merge(struct media_subscribed_evbase *mse,
			     const struct media_evbase *old,
			     struct media_evbase *new)
{
	struct media_subscribed_event *sev = to_media_subscribed_event(mse);

	if (sev->ops && sev->ops->merge)
		sev->ops->merge(&to_media_kevent_const(old)->event,
				&to_media_kevent(new)->event);
}

static void media_evop_queue(struct media_evbase *kev, const void *__ev,
			     u64 ts, u32 sequence, bool copy_payload)
{
	struct media_event *old = &to_media_kevent(kev)->event;
	const struct media_event *new = __ev;

	old->type = new->type;
	if (copy_payload)
		old->u = new->u;
	old->id = new->id;
	old->timestamp = ts;
	old->sequence = sequence;
}

static bool media_evop_is_subscribed(struct media_subscribed_evbase *mse,
				     const void *__evspec)
{
	const struct media_event_spec *evspec = __evspec;
	struct media_subscribed_event *sev =
		container_of(mse, struct media_subscribed_event, mse);

	return sev->evspec.type == evspec->type &&
		sev->evspec.id == evspec->id;
}

static bool media_evop_is_queueable(struct media_subscribed_evbase *mse,
				    const void *__ev)
{
	const struct media_event *ev = __ev;
	struct media_subscribed_event *sev =
		container_of(mse, struct media_subscribed_event, mse);

	return sev->evspec.type == ev->type && sev->evspec.id == ev->id;
}

static void media_evop_release(struct media_subscribed_evbase *mse)
{
	kvfree(to_media_subscribed_event(mse));
}

static const struct media_subscribed_evbase_ops media_event_ops = {
	.add            = media_evop_add,
	.del            = media_evop_del,
	.replace        = media_evop_replace,
	.merge          = media_evop_merge,
	.queue          = media_evop_queue,
	.is_subscribed  = media_evop_is_subscribed,
	.is_queueable   = media_evop_is_queueable,
	.release        = media_evop_release,
};

static int __media_event_dequeue(struct media_evbase_fh *fh,
				 struct media_event *event)
{
	struct media_evbase *mev;
	struct media_kevent *kev;
	unsigned long flags;

	spin_lock_irqsave(fh->lock, flags);

	mev = __media_evbase_dequeue(fh);
	if (!mev) {
		spin_unlock_irqrestore(fh->lock, flags);
		return -ENOENT;
	}

	kev = container_of(mev, struct media_kevent, mev);

	*event = kev->event;
	event->pending = fh->navailable;

	spin_unlock_irqrestore(fh->lock, flags);

	return 0;
}

long media_event_dequeue(struct media_device_fh *fh, struct media_event *event,
			 int nonblocking)
{
	int ret;

	if (nonblocking)
		return __media_event_dequeue(&fh->ev_fh, event);

	do {
		ret = wait_event_interruptible(fh->wait,
					       fh->ev_fh.navailable != 0);
		if (ret < 0)
			break;

		ret = __media_event_dequeue(&fh->ev_fh, event);
	} while (ret == -ENOENT);

	return ret;
}
EXPORT_SYMBOL_GPL(media_event_dequeue);

void media_event_queue(struct media_device *mdev, const struct media_event *ev)
{
	struct media_device_fh *fh;
	unsigned long flags;
	u64 ts;

	if (mdev == NULL)
		return;

	ts = ktime_get_ns();

	spin_lock_irqsave(&mdev->fh_list_lock, flags);

	list_for_each_entry(fh, &mdev->fh_list, mdev_list)
		__media_evbase_queue_fh(&fh->ev_fh, ev, ts);

	spin_unlock_irqrestore(&mdev->fh_list_lock, flags);
}
EXPORT_SYMBOL_GPL(media_event_queue);

int media_event_pending(struct media_device_fh *fh)
{
	return media_evbase_pending(&fh->ev_fh);
}
EXPORT_SYMBOL_GPL(media_event_pending);

long media_event_subscribe(struct media_device_fh *fh,
			   const struct media_event_subscription *sub,
			   unsigned int elems,
			   const struct media_subscribed_event_ops *ops)
{
	struct media_subscribed_evbase *mse;
	struct media_subscribed_event *sev;

	if (sub->type == MEDIA_EVENT_ALL)
		return -EINVAL;

	elems = max(elems, 1U);

	sev = kvzalloc(sizeof(*sev) + array_size(sizeof(struct media_kevent),
						 elems), GFP_KERNEL);
	if (!sev)
		return -ENOMEM;

	sev->evspec.type = sub->type;
	sev->evspec.id = sub->id;
	sev->evspec.flags = sub->flags;
	sev->ops = ops;

	mse = &sev->mse;

	mse->ev_size = sizeof(struct media_kevent);
	mse->ops = &media_event_ops;
	mse->fh = &fh->ev_fh;
	mse->evspec = &sev->evspec;

	return media_evbase_subscribe(&fh->ev_fh, mse, elems);
}
EXPORT_SYMBOL_GPL(media_event_subscribe);

void media_event_unsubscribe_all(struct media_device_fh *fh)
{
	media_evbase_unsubscribe_all(&fh->ev_fh);
}
EXPORT_SYMBOL_GPL(media_event_unsubscribe_all);

long media_event_unsubscribe(struct media_device_fh *fh,
			    const struct media_event_subscription *sub)
{
	struct media_event_spec evspec = {
		.type = sub->type,
		.id = sub->id,
		.flags = sub->flags,
	};

	if (sub->type == MEDIA_EVENT_ALL) {
		media_event_unsubscribe_all(fh);
		return 0;
	}

	media_evbase_unsubscribe(&fh->ev_fh, &evspec);

	return 0;
}
EXPORT_SYMBOL_GPL(media_event_unsubscribe);
