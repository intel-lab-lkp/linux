/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * media-event.h
 *
 * Media controller events.
 *
 * Copyright (C) 2019, 2026 Intel Corporation
 * Copyright (C) 2009--2010 Nokia Corporation.
 *
 * Based on V4L2 events.
 */

#ifndef MEDIA_EVENT_H
#define MEDIA_EVENT_H

#include <linux/types.h>
#include <linux/media.h>

#include <media/media-evbase.h>

struct media_device;
struct media_device_fh;
struct media_subscribed_event;

/**
 * struct media_event_spec - Event subscription parameters
 *
 * @type:	Media event type, MEDIA_EVENT_*.
 * @id:		Media event id.
 * @flags:	Media event flags.
 */
struct media_event_spec {
	u32 type;
	u32 id;
	u32 flags;
};

/**
 * struct media_subscribed_event_ops - Subscribed event operations.
 *
 * @add:	Optional callback, called when a new listener is added
 * @del:	Optional callback, called when a listener stops listening
 * @replace:	Optional callback that can replace event 'old' with event 'new'.
 * @merge:	Optional callback that can merge event 'old' into event 'new'.
 */
struct media_subscribed_event_ops {
	int  (*add)(struct media_subscribed_event *sev, unsigned int elems);
	void (*del)(struct media_subscribed_event *sev);
	void (*replace)(struct media_event *old, const struct media_event *new);
	void (*merge)(const struct media_event *old, struct media_event *new);
};

/**
 * struct media_subscribed_event - Describes a single subscribed media event.
 *
 * @evspec:	Parameters of the subscribed event.
 * @ops:	Operations for the subscribed event.
 * @mse:	Common media event descriptor.
 */
struct media_subscribed_event {
	struct media_event_spec evspec;
	const struct media_subscribed_event_ops *ops;
	struct media_subscribed_evbase mse;
};

/**
 * struct media_kevent - Internal kernel event struct.
 *
 * @mev:	Generic media subsystem kernel event.
 * @event:	The media event itself.
 */
struct media_kevent {
	struct media_evbase mev;
	struct media_event event;
};

/**
 * to_media_kevent - Convert a generic media_evbase into a media_kevent
 *
 * @mev: The generic media event
 */
static inline struct media_kevent *to_media_kevent(struct media_evbase *mev)
{
	return container_of(mev, struct media_kevent, mev);
}

/**
 * to_media_kevent_const - Convert a const generic media_evbase into a
 *			   media_kevent
 *
 * @mev: The generic media event
 *
 * This is just like @to_media_kevent, but const.
 */
static inline const struct media_kevent *
to_media_kevent_const(const struct media_evbase *mev)
{
	return container_of(mev, const struct media_kevent, mev);
}

/**
 * to_media_subscribed_event - Convert a generic media_subscribed_evbase into
 *			       a media_subscribed_event.
 *
 * @mse: The generic media subscribed event base
 */
static inline struct media_subscribed_event *
to_media_subscribed_event(struct media_subscribed_evbase *mse)
{
	return container_of(mse, struct media_subscribed_event, mse);
}

/**
 * media_event_dequeue - Dequeue events from a media device.
 *
 * @fh: pointer to struct media_device_fh
 * @event: pointer to struct media_event
 * @nonblocking: if zero, wait for an event to arrive
 */
long media_event_dequeue(struct media_device_fh *fh,
			 struct media_event *event, int nonblocking);

/**
 * media_event_queue - Queue events to a media device.
 *
 * @mdev: pointer to &struct media_device
 * @ev: pointer to &struct media_event
 *
 * The event will be queued for all &struct media_device_fh file handlers.
 *
 * .. note::
 *    The driver's only responsibility is to fill in the type and the data
 *    fields. The other fields will be filled in by the framework.
 */
void media_event_queue(struct media_device *mdev,
		       const struct media_event *ev);

/**
 * media_event_pending - Check if an event is available
 *
 * @fh: pointer to &struct media_device_fh
 *
 * Returns the number of pending events.
 */
int media_event_pending(struct media_device_fh *fh);

/**
 * media_event_subscribe - Subscribes to a media event.
 *
 * @fh: pointer to &struct media_device_fh
 * @sub: pointer to &struct media_event_subscription
 * @elems: size of the events queue
 * @ops: pointer to &media_subscribed_event_ops
 *
 * .. note::
 *
 *    if @elems is zero, the framework will fill in a default value,
 *    which is currently 1 element.
 */
long media_event_subscribe(struct media_device_fh *fh,
			   const struct media_event_subscription *sub,
			   unsigned int elems,
			   const struct media_subscribed_event_ops *ops);

/**
 * media_event_unsubscribe - Unsubscribe from a media event.
 *
 * @fh: pointer to &struct media_device_fh
 * @sub: pointer to &struct media_event_subscription
 */
long media_event_unsubscribe(struct media_device_fh *fh,
			     const struct media_event_subscription *sub);

/**
 * media_event_unsubscribe_all - Unsubscribe from all media events.
 *
 * @fh: pointer to &struct media_device_fh
 */
void media_event_unsubscribe_all(struct media_device_fh *fh);

#endif /* MEDIA_EVENT_H */
