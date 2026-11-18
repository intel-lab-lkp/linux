// SPDX-License-Identifier: GPL-2.0-only
/*
 * v4l2-event.c
 *
 * V4L2 events.
 *
 * Copyright (C) 2019 Intel Corporation
 * Copyright (C) 2009--2010 Nokia Corporation.
 *
 * Contact: Sakari Ailus <sakari.ailus@iki.fi>
 */

#include <media/v4l2-dev.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-event.h>

#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/export.h>

static int v4l2_evop_add(struct media_subscribed_evbase *mse, unsigned int elems)
{
	struct v4l2_subscribed_event *sev = to_v4l2_subscribed_event(mse);

	if (sev->ops && sev->ops->add)
		return sev->ops->add(sev, elems);

	return 0;
}

static void v4l2_evop_del(struct media_subscribed_evbase *mse)
{
	struct v4l2_subscribed_event *sev = to_v4l2_subscribed_event(mse);

	if (sev->ops && sev->ops->del)
		sev->ops->del(sev);
}

static bool v4l2_evop_replace(struct media_subscribed_evbase *mse,
			      struct media_evbase *old,
			      const void *new)
{
	struct v4l2_subscribed_event *sev = to_v4l2_subscribed_event(mse);

	if (sev->ops && sev->ops->replace) {
		sev->ops->replace(&to_v4l2_kevent(old)->event, new);
		return true;
	}

	return false;
}

static void v4l2_evop_merge(struct media_subscribed_evbase *mse,
			    const struct media_evbase *old,
			    struct media_evbase *new)
{
	struct v4l2_subscribed_event *sev = to_v4l2_subscribed_event(mse);

	if (sev->ops && sev->ops->merge)
		sev->ops->merge(&to_v4l2_kevent_const(old)->event,
				&to_v4l2_kevent(new)->event);
}

static void v4l2_evop_queue(struct media_evbase *kev, const void *__ev,
			    u64 ts, u32 sequence, bool copy_payload)
{
	struct v4l2_event *old = &to_v4l2_kevent(kev)->event;
	const struct v4l2_event *new = __ev;
	struct timespec64 ts64;

	old->type = new->type;
	if (copy_payload)
		old->u = new->u;
	old->id = new->id;
	ts64 = ns_to_timespec64(ts);
	old->timestamp.tv_sec = ts64.tv_sec;
	old->timestamp.tv_nsec = ts64.tv_nsec;
	old->sequence = sequence;
	to_v4l2_kevent(kev)->ts = ts;
}

static bool v4l2_evop_is_subscribed(struct media_subscribed_evbase *mse,
				    const void *__evspec)
{
	const struct v4l2_event_spec *evspec = __evspec;
	struct v4l2_subscribed_event *sev = to_v4l2_subscribed_event(mse);

	return sev->evspec.type == evspec->type &&
		sev->evspec.id == evspec->id;
}

static bool v4l2_evup_is_queueable(struct media_subscribed_evbase *mse,
				   const void *__ev)
{
	const struct v4l2_event *ev = __ev;
	struct v4l2_subscribed_event *sev =
		container_of(mse, struct v4l2_subscribed_event, mse);

	return sev->evspec.type == ev->type && sev->evspec.id == ev->id;
}

static void v4l2_evop_release(struct media_subscribed_evbase *mse)
{
	kvfree(to_v4l2_subscribed_event(mse));
}

static const struct media_subscribed_evbase_ops v4l2_event_ops = {
	.add            = v4l2_evop_add,
	.del            = v4l2_evop_del,
	.replace        = v4l2_evop_replace,
	.merge          = v4l2_evop_merge,
	.queue          = v4l2_evop_queue,
	.is_subscribed  = v4l2_evop_is_subscribed,
	.is_queueable   = v4l2_evup_is_queueable,
	.release        = v4l2_evop_release,
};

static int __v4l2_event_dequeue(struct media_evbase_fh *fh,
				struct v4l2_event *event)
{
	struct media_evbase *mev;
	struct v4l2_kevent *kev;
	struct timespec64 ts;
	unsigned long flags;

	spin_lock_irqsave(fh->lock, flags);

	mev = __media_evbase_dequeue(fh);
	if (!mev) {
		spin_unlock_irqrestore(fh->lock, flags);
		return -ENOENT;
	}

	kev = container_of(mev, struct v4l2_kevent, mev);

	*event = kev->event;
	ts = ns_to_timespec64(kev->ts);
	event->timestamp.tv_sec = ts.tv_sec;
	event->timestamp.tv_nsec = ts.tv_nsec;
	event->pending = fh->navailable;

	spin_unlock_irqrestore(fh->lock, flags);

	return 0;
}

int v4l2_event_dequeue(struct v4l2_fh *fh, struct v4l2_event *event,
		       int nonblocking)
{
	int ret;

	if (nonblocking)
		return __v4l2_event_dequeue(&fh->ev_fh, event);

	/* Release the vdev lock while waiting */
	if (fh->vdev->lock)
		mutex_unlock(fh->vdev->lock);

	do {
		ret = wait_event_interruptible(fh->wait,
					       fh->ev_fh.navailable != 0);
		if (ret < 0)
			break;

		ret = __v4l2_event_dequeue(&fh->ev_fh, event);
	} while (ret == -ENOENT);

	if (fh->vdev->lock)
		mutex_lock(fh->vdev->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(v4l2_event_dequeue);

void v4l2_event_queue(struct video_device *vdev, const struct v4l2_event *ev)
{
	struct v4l2_fh *fh;
	unsigned long flags;
	u64 ts;

	if (vdev == NULL)
		return;

	ts = ktime_get_ns();

	spin_lock_irqsave(&vdev->fh_lock, flags);

	list_for_each_entry(fh, &vdev->fh_list, list)
		__media_evbase_queue_fh(&fh->ev_fh, ev, ts);

	spin_unlock_irqrestore(&vdev->fh_lock, flags);
}
EXPORT_SYMBOL_GPL(v4l2_event_queue);

int v4l2_event_pending(struct v4l2_fh *fh)
{
	return media_evbase_pending(&fh->ev_fh);
}
EXPORT_SYMBOL_GPL(v4l2_event_pending);

void v4l2_event_wake_all(struct video_device *vdev)
{
	struct v4l2_fh *fh;
	unsigned long flags;

	if (!vdev)
		return;

	spin_lock_irqsave(&vdev->fh_lock, flags);

	list_for_each_entry(fh, &vdev->fh_list, list)
		wake_up_all(&fh->wait);

	spin_unlock_irqrestore(&vdev->fh_lock, flags);
}
EXPORT_SYMBOL_GPL(v4l2_event_wake_all);

int v4l2_event_subscribe(struct v4l2_fh *fh,
			 const struct v4l2_event_subscription *sub, unsigned int elems,
			 const struct v4l2_subscribed_event_ops *ops)
{
	struct media_subscribed_evbase *mse;
	struct v4l2_subscribed_event *sev;

	if (sub->type == V4L2_EVENT_ALL)
		return -EINVAL;

	elems = max(elems, 1U);

	sev = kvzalloc(sizeof(*sev) + array_size(sizeof(struct v4l2_kevent),
						 elems), GFP_KERNEL);
	if (!sev)
		return -ENOMEM;
	sev->mse.elems = elems;
	sev->mse.ev_size = sizeof(struct v4l2_kevent);
	for (unsigned int i = 0; i < elems; i++)
		media_evbase_ptr(&sev->mse, i)->mse = &sev->mse;
	sev->evspec.type = sub->type;
	sev->evspec.id = sub->id;
	sev->evspec.flags = sub->flags;

	sev->ops = ops;

	mse = &sev->mse;

	mse->ops = &v4l2_event_ops;
	mse->fh = &fh->ev_fh;
	mse->evspec = &sev->evspec;

	return media_evbase_subscribe(&fh->ev_fh, mse, elems);
}
EXPORT_SYMBOL_GPL(v4l2_event_subscribe);

void v4l2_event_unsubscribe_all(struct v4l2_fh *fh)
{
	media_evbase_unsubscribe_all(&fh->ev_fh);
}
EXPORT_SYMBOL_GPL(v4l2_event_unsubscribe_all);

int v4l2_event_unsubscribe(struct v4l2_fh *fh,
			   const struct v4l2_event_subscription *sub)
{
	struct v4l2_event_spec evspec = {
		.type = sub->type,
		.id = sub->id,
		.flags = sub->flags,
	};

	if (sub->type == V4L2_EVENT_ALL) {
		v4l2_event_unsubscribe_all(fh);
		return 0;
	}

	media_evbase_unsubscribe(&fh->ev_fh, &evspec);

	return 0;
}
EXPORT_SYMBOL_GPL(v4l2_event_unsubscribe);

int v4l2_event_subdev_unsubscribe(struct v4l2_subdev *sd,
				  struct v4l2_fh *fh,
				  struct v4l2_event_subscription *sub)
{
	return v4l2_event_unsubscribe(fh, sub);
}
EXPORT_SYMBOL_GPL(v4l2_event_subdev_unsubscribe);

static void v4l2_event_src_replace(struct v4l2_event *old,
				const struct v4l2_event *new)
{
	u32 old_changes = old->u.src_change.changes;

	old->u.src_change = new->u.src_change;
	old->u.src_change.changes |= old_changes;
}

static void v4l2_event_src_merge(const struct v4l2_event *old,
				struct v4l2_event *new)
{
	new->u.src_change.changes |= old->u.src_change.changes;
}

static const struct v4l2_subscribed_event_ops v4l2_event_src_ch_ops = {
	.replace = v4l2_event_src_replace,
	.merge = v4l2_event_src_merge,
};

int v4l2_src_change_event_subscribe(struct v4l2_fh *fh,
				const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_SOURCE_CHANGE)
		return v4l2_event_subscribe(fh, sub, 0, &v4l2_event_src_ch_ops);
	return -EINVAL;
}
EXPORT_SYMBOL_GPL(v4l2_src_change_event_subscribe);

int v4l2_src_change_event_subdev_subscribe(struct v4l2_subdev *sd,
		struct v4l2_fh *fh, struct v4l2_event_subscription *sub)
{
	return v4l2_src_change_event_subscribe(fh, sub);
}
EXPORT_SYMBOL_GPL(v4l2_src_change_event_subdev_subscribe);
