// SPDX-License-Identifier: GPL-2.0
/*
 * Media event base
 *
 * Copyright (C) 2018--2019 Intel Corporation
 * Copyright (C) 2009--2010 Nokia Corporation.
 *
 * Based on V4L2 events in drivers/media/v4l2-core/v4l2-events.c .
 */

#include <linux/errno.h>
#include <linux/lockdep.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>

#include <media/media-evbase.h>

/* Caller must hold &fh->lock! */
struct media_subscribed_evbase *
media_evbase_is_subscribed(struct media_evbase_fh *fh, const void *evspec)
{
	struct media_subscribed_evbase *mse;

	assert_spin_locked(fh->lock);

	list_for_each_entry(mse, &fh->subscribed, list)
		if (mse->ops->is_subscribed(mse, evspec))
			return mse;

	return NULL;
}
EXPORT_SYMBOL_GPL(media_evbase_is_subscribed);

struct media_subscribed_evbase *
media_evbase_is_queueable(struct media_evbase_fh *fh, const void *ev)
{
	struct media_subscribed_evbase *mse;

	assert_spin_locked(fh->lock);

	list_for_each_entry(mse, &fh->subscribed, list)
		if (mse->ops->is_queueable(mse, ev))
			return mse;

	return NULL;
}
EXPORT_SYMBOL_GPL(media_evbase_is_queueable);

/* Caller must hold &fh->lock and &fh->subscribe_lock! */
static void __media_evbase_unsubscribe(struct media_subscribed_evbase *mse)
{
	struct media_evbase_fh *fh = mse->fh;
	unsigned int i;

	lockdep_assert_held(&fh->subscribe_lock);
	assert_spin_locked(fh->lock);

	/* Remove any pending events for this subscription */
	for (i = 0; i < mse->in_use; i++) {
		list_del(&media_evbase_ptr(mse, i)->list);
		fh->navailable--;
	}
	list_del(&mse->list);
}

static void media_evbase_unsubscribe_one(struct media_subscribed_evbase *mse)
{
	struct media_evbase_fh *fh = mse->fh;
	unsigned long flags;

	lockdep_assert_held(&fh->subscribe_lock);

	spin_lock_irqsave(fh->lock, flags);
	__media_evbase_unsubscribe(mse);
	spin_unlock_irqrestore(fh->lock, flags);

	mse->ops->del(mse);
}

struct media_evbase *__media_evbase_dequeue(struct media_evbase_fh *fh)
{
	struct media_evbase *kev;

	assert_spin_locked(fh->lock);

	if (list_empty(&fh->available))
		return NULL;

	WARN_ON(fh->navailable == 0);

	kev = list_first_entry(&fh->available, struct media_evbase, list);
	list_del(&kev->list);
	fh->navailable--;

	kev->mse->first = media_evbase_pos(kev->mse, 1);
	kev->mse->in_use--;

	return kev;
}
EXPORT_SYMBOL_GPL(__media_evbase_dequeue);

void __media_evbase_queue_fh(struct media_evbase_fh *fh, const void *ev, u64 ts)
{
	struct media_subscribed_evbase *mse;
	struct media_evbase *kev;
	bool copy_payload = true;

	/* Are we subscribed? */
	mse = media_evbase_is_queueable(fh, ev);
	if (mse == NULL)
		return;

	/* Increase event sequence number on fh. */
	fh->sequence++;

	/* Do we have any free events? */
	if (mse->in_use == mse->elems) {
		/* no, remove the oldest one */
		kev = media_evbase_ptr(mse, 0);
		list_del(&kev->list);
		mse->in_use--;
		mse->first = media_evbase_pos(mse, 1);
		fh->navailable--;
		if (mse->elems == 1) {
			if (mse->ops->replace(mse, kev, ev))
				copy_payload = false;
		} else {
			mse->ops->merge(mse, kev, media_evbase_ptr(mse, 0));
		}
	}

	/* Take one and fill it. */
	kev = media_evbase_ptr(mse, mse->in_use);
	mse->ops->queue(kev, ev, ts, fh->sequence, copy_payload);
	mse->in_use++;
	list_add_tail(&kev->list, &fh->available);

	fh->navailable++;

	wake_up_all(fh->wait);
}
EXPORT_SYMBOL_GPL(__media_evbase_queue_fh);

void media_evbase_queue_fh(struct media_evbase_fh *fh, const void *ev, u64 ts)
{
	unsigned long flags;

	spin_lock_irqsave(fh->lock, flags);
	__media_evbase_queue_fh(fh, ev, ts);
	spin_unlock_irqrestore(fh->lock, flags);
}
EXPORT_SYMBOL_GPL(media_evbase_queue_fh);

int media_evbase_subscribe(struct media_evbase_fh *fh,
			  struct media_subscribed_evbase *mse,
			  unsigned int elems)
{
	struct media_subscribed_evbase *found_mse;
	unsigned long flags;
	int ret = 0;

	/* Require all callbacks in order to avoid checks elsewhere */
	if (WARN_ON(!mse->ops->add || !mse->ops->del || !mse->ops->replace ||
		    !mse->ops->merge || !mse->ops->queue ||
		    !mse->ops->is_subscribed || !mse->ops->is_queueable ||
		    !mse->ops->release))
		return -EINVAL;

	if (elems < 1)
		return -EINVAL;

	mse->elems = elems;

	mutex_lock(&fh->subscribe_lock);

	spin_lock_irqsave(fh->lock, flags);
	found_mse = media_evbase_is_subscribed(fh, mse->evspec);
	if (!found_mse)
		list_add(&mse->list, &fh->subscribed);
	spin_unlock_irqrestore(fh->lock, flags);

	if (found_mse) {
		/* Already listening */
		mse->ops->release(mse);
	} else if (mse->ops && mse->ops->add) {
		unsigned int i;

		for (i = 0; i < elems; i++)
			media_evbase_ptr(mse, i)->mse = mse;

		ret = mse->ops->add(mse, elems);
		if (ret) {
			spin_lock_irqsave(fh->lock, flags);
			__media_evbase_unsubscribe(mse);
			spin_unlock_irqrestore(fh->lock, flags);
			mse->ops->release(mse);
		}
	}

	mutex_unlock(&fh->subscribe_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(media_evbase_subscribe);

void media_evbase_unsubscribe_all(struct media_evbase_fh *fh)
{
	struct media_subscribed_evbase *mse;

	mutex_lock(&fh->subscribe_lock);

	do {
		unsigned long flags;

		mse = NULL;

		spin_lock_irqsave(fh->lock, flags);

		if (!list_empty(&fh->subscribed))
			mse = list_first_entry(&fh->subscribed,
					       struct media_subscribed_evbase,
					       list);

		spin_unlock_irqrestore(fh->lock, flags);

		if (mse) {
			media_evbase_unsubscribe_one(mse);
			mse->ops->release(mse);
		}
	} while (mse);

	mutex_unlock(&fh->subscribe_lock);
}
EXPORT_SYMBOL_GPL(media_evbase_unsubscribe_all);

void media_evbase_unsubscribe(struct media_evbase_fh *fh, const void *evspec)
{
	struct media_subscribed_evbase *mse;
	unsigned long flags;

	mutex_lock(&fh->subscribe_lock);

	spin_lock_irqsave(fh->lock, flags);
	mse = media_evbase_is_subscribed(fh, evspec);
	spin_unlock_irqrestore(fh->lock, flags);

	if (mse)
		media_evbase_unsubscribe_one(mse);

	mutex_unlock(&fh->subscribe_lock);

	if (mse)
		mse->ops->release(mse);
}
EXPORT_SYMBOL_GPL(media_evbase_unsubscribe);

MODULE_AUTHOR("Sakari Ailus <sakari.ailus@linux.intel.com>");
MODULE_DESCRIPTION("Media controller event base framework");
MODULE_LICENSE("GPL");
