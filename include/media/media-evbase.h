/* SPDX-License-Identifier: GPL-2.0 */
/*
 * media-evbase.h
 *
 * Copyright (C) 2018--2019 Intel Corporation
 */

#ifndef MEDIA_EVBASE_H
#define MEDIA_EVBASE_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

struct media_evbase;
struct media_subscribed_evbase;

/**
 * struct media_evbase - Internal kernel event struct.
 * @list:	List node for the media_evbase_fh->available list.
 * @mse:	Pointer to parent media_subscribed_evbase.
 *
 * The sub-system specific event payload must trail this event struct.
 */
struct media_evbase {
	struct list_head	list;
	struct media_subscribed_evbase *mse;
};

/*
 * struct media_evbase_fh - File handles for media subsystem events
 *
 * @lock: serialise access to fields and lists (apart from wait)
 * @subscribe_lock: serialise changes to the subscribed list; guarantee that
 *		    the add and del event callbacks are orderly called
 * @wait: waiting list for the events
 * @subscribed: list of subscribed events
 * @available: list of events waiting to be dequeued
 * @navailable: number of available events at @available list
 * @sequence: event sequence number
 *
 */
struct media_evbase_fh {
	spinlock_t		*lock;
	struct mutex		subscribe_lock;
	wait_queue_head_t	*wait;

	struct list_head	subscribed;
	struct list_head	available;
	unsigned int		navailable;
	u32			sequence;
};

/*
 * struct media_subscribed_evbase_ops - Subscribed event operations.
 *
 * @add:	Called when a new listener is added.
 * @del:	Called when a listener stops listening.
 * @replace:	Callback that can replace event 'old' with event 'new'.
 *		Returns true if the payload of 'new' was consumed, false if
 *		the caller still needs to copy it.
 * @merge:	Callback that can merge event 'old' into event 'new'.
 * @queue:	Copy a user-provided event to the event queue.
 * @is_subscribed: Tell whether a specified subscription already exists.
 * @is_queueable: Tell whether a given event matches a subscription.
 * @release:	Called to release a media event subscription.
 */
struct media_subscribed_evbase_ops {
	int  (*add)(struct media_subscribed_evbase *mse, unsigned int elems);
	void (*del)(struct media_subscribed_evbase *mse);
	bool (*replace)(struct media_subscribed_evbase *mse,
			struct media_evbase *old, const void *new);
	void (*merge)(struct media_subscribed_evbase *mse,
		      const struct media_evbase *old, struct media_evbase *new);
	void (*queue)(struct media_evbase *kev, const void *__ev, u64 ts,
		      u32 sequence, bool copy_payload);
	bool (*is_subscribed)(struct media_subscribed_evbase *mse,
			      const void *evspec);
	bool (*is_queueable)(struct media_subscribed_evbase *mse,
			     const void *ev);
	void (*release)(struct media_subscribed_evbase *mse);
};

/**
 * struct media_subscribed_evbase - Internal struct representing a subscribed
 *		event.
 *
 * @list:	List node for the v4l2_fh->subscribed list.
 * @fh:		Filehandle that subscribed to this event.
 * @node:	List node that hooks into the object's event list
 *		(if there is one).
 * @ops:	sub-system specific operations
 * @elems:	The number of elements in the events array.
 * @first:	The index of the events containing the oldest available event.
 * @in_use:	The number of queued events.
 * @ev_size:	Size of the payload of a single event in the kernel
 * @evspec:	The event subscription specifier. Sub-system specific.
 *		Unique for a given subscription.
 *
 * The array of sub-system specific in-kernel event array is immediately
 * followed by struct. The struct shall contain struct media_evbase as its first
 * member, followed by sub-system specific fields. The size of a single entry in
 * the array is specified by the ev_size field.
 *
 * The sub-system specific struct MUST contain this struct as its last field.
 */
struct media_subscribed_evbase {
	struct list_head	list;
	struct media_evbase_fh	*fh;
	struct list_head	node;
	const struct media_subscribed_evbase_ops *ops;
	unsigned int		elems;
	unsigned int		first;
	unsigned int		in_use;
	size_t			ev_size;
	const void		*evspec;
};

/**
 * struct media_evbase_subscription - Subscription of an event for a file handle
 *
 * A subscription of a given media event. Currently empty. The data is in the
 * sub-system specific struct which this is a member of.
 */
struct media_evbase_subscription {
};

/**
 * media_evbase_pos - Tell the position of the event structure in the event array
 *
 * @mse: The media event subscription
 * @idx: Position in the event array from the first used event (mse->first)
 */
static inline size_t media_evbase_pos(const struct media_subscribed_evbase *mse,
				     unsigned int idx)
{
	idx += mse->first;
	return idx >= mse->elems ? idx - mse->elems : idx;
}

/**
 * media_evbase_ptr - Tell the pointer to the next event structure in the event
 *		     array
 *
 * @mse: The media event subscription
 * @idx: Position in the event array from the first used event (mse->first)
 */
static inline struct media_evbase *
media_evbase_ptr(const struct media_subscribed_evbase *mse, unsigned int idx)
{
	return (void *)(mse + 1) +
		media_evbase_pos(mse, idx) * mse->ev_size;
}

/* Caller must hold fh->lock! */
struct media_subscribed_evbase *
media_evbase_is_subscribed(struct media_evbase_fh *fh, const void *evspec);

struct media_evbase *__media_evbase_dequeue(struct media_evbase_fh *fh);

void media_evbase_unsubscribe(struct media_evbase_fh *fh, const void *evspec);

void media_evbase_unsubscribe_all(struct media_evbase_fh *fh);

/**
 * __media_evbase_queue_fh - Queue events to the media event file descriptor
 *
 * @fh: pointer to &struct media_evbase_fh
 * @ev: pointer to &struct v4l2_event
 *
 * Queue an event to the media event file descriptor. The caller is responsible
 * for acquiring fh->lock before calling this function.
 */
void __media_evbase_queue_fh(struct media_evbase_fh *fh, const void *ev, u64 ts);

/**
 * __media_evbase_queue_fh - Queue events to the media event file descriptor
 *
 * @fh: pointer to &struct media_evbase_fh
 * @ev: pointer to &struct v4l2_event
 *
 * Queue an event to the media event file descriptor. This function acquires and
 * releases fh->lock.
 */
void media_evbase_queue_fh(struct media_evbase_fh *fh, const void *ev, u64 ts);

static inline int media_evbase_pending(struct media_evbase_fh *fh)
{
	return fh->navailable;
}

int media_evbase_subscribe(struct media_evbase_fh *fh,
			  struct media_subscribed_evbase *mse,
			  unsigned int elems);

struct media_subscribed_evbase *
media_evbase_is_queueable(struct media_evbase_fh *fh, const void *ev);

#endif /* MEDIA_EVBASE_H */
