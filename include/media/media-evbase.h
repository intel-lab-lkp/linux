/* SPDX-License-Identifier: GPL-2.0 */
/*
 * media-evbase.h
 *
 * Copyright (C) 2018--2019 Intel Corporation
 */

#ifndef MEDIA_EVBASE_H
#define MEDIA_EVBASE_H

#include <linux/spinlock.h>
#include <linux/wait.h>

struct list_head;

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

#endif /* MEDIA_EVBASE_H */
