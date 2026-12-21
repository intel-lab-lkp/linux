// SPDX-License-Identifier: GPL-2.0-or-later
/* Key garbage collector
 *
 * Copyright (C) 2009-2011 Red Hat, Inc. All Rights Reserved.
 * Written by David Howells (dhowells@redhat.com)
 */

#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/security.h>
#include <keys/keyring-type.h>
#include "internal.h"

#define KEY_GC_CHUNK_SIZE 64

/*
 * Reaper for unused keys.
 */
static void key_garbage_collector(struct work_struct *work);

struct workqueue_struct *key_gc_wq __ro_after_init;
struct workqueue_struct *keyring_index_wq __ro_after_init;

static struct {
	time64_t start;			/* expiry range start */
	time64_t end;			/* expiry range end */
	struct rb_node *cursor;		/* serial tree position */
	u8 state;			/* state flags */
	struct work_struct work ____cacheline_aligned_in_smp;
	unsigned long flags ____cacheline_aligned_in_smp;
} key_gc_work = {
	.work = __WORK_INITIALIZER(key_gc_work.work, key_garbage_collector),
};

static LIST_HEAD(key_gc_graveyard);
static DEFINE_MUTEX(key_gc_lock);

/*
 * Delay between key revocation/expiry in seconds
 */
unsigned int key_gc_delay = 5 * 60;

/*
 * Reaper for links from keyrings to dead keys.
 */
static void key_gc_timer_func(struct timer_list *);
static DEFINE_TIMER(key_gc_timer, key_gc_timer_func);

static time64_t key_gc_next_run = TIME64_MAX;

#define KEY_GC_KEY_EXPIRED	0	/* A key expired and needs unlinking */
#define KEY_GC_REAP_REQUESTED	1	/* Another complete pass was requested */

/*
 * Schedule a new GC pass or re-schedule an ongoing GC pass.
 */
void key_schedule_gc_work(bool expired)
{
	unsigned long flags = BIT(KEY_GC_REAP_REQUESTED);

	if (expired)
		flags |= BIT(KEY_GC_KEY_EXPIRED);

	smp_mb(); /* Publish the final put before testing for a pending pass. */
	if ((READ_ONCE(key_gc_work.flags) & flags) == flags)
		return;
	flags = set_mask_bits(&key_gc_work.flags, 0, flags);
	if (!(flags & BIT(KEY_GC_REAP_REQUESTED)))
		queue_work(key_gc_wq, &key_gc_work.work);
}

/*
 * Schedule a garbage collection run.
 * - time precision isn't particularly important
 */
void key_schedule_gc(time64_t gc_at)
{
	unsigned long expires;
	time64_t now = ktime_get_real_seconds();

	kenter("%lld", gc_at - now);

	if (gc_at <= now) {
		kdebug("IMMEDIATE");
		/* Catch expirations that became due during the scan. */
		key_schedule_gc_work(true);
	} else if (gc_at < key_gc_next_run) {
		kdebug("DEFERRED");
		key_gc_next_run = gc_at;
		expires = jiffies + (gc_at - now) * HZ;
		mod_timer(&key_gc_timer, expires);
	}
}

/*
 * Set the expiration time on a key.
 */
void key_set_expiry(struct key *key, time64_t expiry)
{
	key->expiry = expiry;
	if (expiry != TIME64_MAX) {
		if (!(key->type->flags & KEY_TYPE_INSTANT_REAP))
			expiry += key_gc_delay;
		key_schedule_gc(expiry);
	}
}

/*
 * Some key's cleanup time was met after it expired, so we need to get the
 * reaper to go through a cycle finding expired keys.
 */
static void key_gc_timer_func(struct timer_list *unused)
{
	kenter("");
	key_gc_next_run = TIME64_MAX;
	key_schedule_gc_work(true);
}

/*
 * Garbage collect a list of unreferenced, detached keys
 */
static noinline void key_gc_unused_keys(struct list_head *keys)
{
	unsigned int chunk = KEY_GC_CHUNK_SIZE;
	unsigned int batch = 0;

	while (!list_empty(keys) && chunk--) {
		struct key *key =
			list_entry(keys->next, struct key, graveyard_link);
		struct key_type *type = key->type;
		struct module *owner = type->owner;
		struct key_type *restrict_type =
			key->restrict_link ? key->restrict_link->keytype : NULL;
		struct module *restrict_owner =
			restrict_type ? restrict_type->owner : NULL;
		short state = key->state;

		list_del(&key->graveyard_link);

		kdebug("- %u", key->serial);
		key_check(key);

#ifdef CONFIG_KEY_NOTIFICATIONS
		remove_watch_list(key->watchers, key->serial);
		key->watchers = NULL;
#endif

		/* Throw away the key data if the key is instantiated */
		if (state == KEY_IS_POSITIVE) {
			if (type->destroy)
				type->destroy(key);
		} else if (key->restrict_link) {
			key_put(key->restrict_link->key);
			kfree(key->restrict_link);
		}

		security_key_free(key);

		atomic_dec(&key->user->nkeys);
		if (state != KEY_IS_UNINSTANTIATED)
			atomic_dec(&key->user->nikeys);

		key_user_put(key->user);
		key_put_tag(key->domain_tag);
		kfree(key->description);

		memzero_explicit(key, sizeof(*key));
		kmem_cache_free(key_jar, key);

		/* Keep types mapped across free_module()'s synchronize_rcu(). */
		rcu_read_lock();
		if (restrict_type) {
			module_put(restrict_owner);
			atomic_dec_return_release(&restrict_type->nr_keys);
		}
		module_put(owner);

		/* The next key keeps the type alive across the batch. */
		batch++;
		if (!chunk || list_empty(keys) ||
		    list_first_entry(keys, struct key, graveyard_link)->type != type) {
			atomic_sub_return_release(batch, &type->gc_pending);
			atomic_sub_return_release(batch, &type->nr_keys);
			batch = 0;
		}
		rcu_read_unlock();
	}
}

/* Match the first key at or above the saved serial number. */
static int key_gc_cmp_serial(const void *data, const struct rb_node *node)
{
	const key_serial_t *serial = data;
	const struct key *key = rb_entry(node, struct key, serial_node);

	return key->serial < *serial;
}

static void key_gc_reap(struct key_type *type)
{
	unsigned int chunk = KEY_GC_CHUNK_SIZE;
	struct key *key, *tmp;
	struct rb_node *cursor;
	int detached = 0;
	LIST_HEAD(graveyard);

	if (!atomic_read_acquire(&type->gc_pending))
		return;

	wait_on_bit_lock(&type->gc_busy, 0, TASK_UNINTERRUPTIBLE);
	if (!atomic_read_acquire(&type->gc_pending))
		goto out;
	mutex_lock(&key_gc_lock);
	spin_lock(&key_serial_lock);
	cursor = rb_first(&key_serial_tree);
	while (cursor) {
		key = rb_entry(cursor, struct key, serial_node);
		cursor = rb_next(cursor);

		if (key->type == type &&
		    !test_bit_acquire(KEY_FLAG_USER_ALIVE, &key->flags)) {
			if (key_gc_work.cursor == &key->serial_node)
				key_gc_work.cursor = cursor;
			rb_erase(&key->serial_node, &key_serial_tree);
			list_add_tail(&key->graveyard_link, &graveyard);
			detached++;
			if (detached == atomic_read_acquire(&type->gc_pending))
				break;
		}

		if (cursor && (!--chunk || spin_is_contended(&key_serial_lock) ||
			       need_resched())) {
			key_serial_t next;

			next = rb_entry(cursor, struct key, serial_node)->serial;

			spin_unlock(&key_serial_lock);
			mutex_unlock(&key_gc_lock);
			cond_resched();
			mutex_lock(&key_gc_lock);
			spin_lock(&key_serial_lock);
			cursor = rb_find_first(&next, &key_serial_tree,
					       key_gc_cmp_serial);
			chunk = KEY_GC_CHUNK_SIZE;
		}
	}
	spin_unlock(&key_serial_lock);

	/* The worker may have detached keys while we dropped the locks. */
	if (detached < atomic_read_acquire(&type->gc_pending)) {
		list_for_each_entry_safe(key, tmp, &key_gc_graveyard, graveyard_link) {
			if (key->type == type)
				list_move_tail(&key->graveyard_link, &graveyard);
		}
	}
	mutex_unlock(&key_gc_lock);

	if (!list_empty(&graveyard)) {
		synchronize_rcu();
		while (!list_empty(&graveyard)) {
			key_gc_unused_keys(&graveyard);
			cond_resched();
		}
	}
out:
	clear_and_wake_up_bit(0, &type->gc_busy);
}

static bool key_gc_needed(struct key_type * const *types)
{
	for (; *types; types++)
		if (key_type_in_use(*types))
			return true;
	return false;
}

static void key_gc_reap_keys(struct key_type * const *types)
{
	struct key_type * const *p;
	unsigned int depth;

	/* Try the requested types first. Most cache clears need no more.
	 * Then allow one pass per searchable keyring level, plus the root.
	 */
	for (depth = 0; ; depth++) {
		bool pending = atomic_read_acquire(&key_type_keyring.gc_pending);

		for (p = types; *p; p++)
			key_gc_reap(*p);
		if (!pending || depth > KEYRING_SEARCH_MAX_DEPTH ||
		    !key_gc_needed(types))
			break;
		key_gc_reap(&key_type_keyring);
	}
}

/**
 * __key_gc_flush - Drain deferred keyring releases and collect unused keys
 * @types: NULL-terminated array of key types to collect
 *
 * Live references are not waited on. May sleep.
 */
void __key_gc_flush(struct key_type * const *types)
{
	if (!key_gc_needed(types))
		return;

	rcu_barrier();
	flush_workqueue(keyring_index_wq);
	key_gc_reap_keys(types);
	if (!key_gc_needed(types))
		return;

	/* A failed upcall leaves the auth key in its session keyring.
	 * Its RCU callback drops the target and may queue put_cred_rcu(),
	 * which can in turn release the requester's keyrings.
	 */
	key_gc_reap(&key_type_request_key_auth);
	rcu_barrier();
	rcu_barrier();
	key_gc_reap_keys(types);
}
EXPORT_SYMBOL_GPL(__key_gc_flush);

/*
 * Garbage collector for unused keys.
 *
 * This is done in process context so that we don't have to disable interrupts
 * all over the place.  key_put() schedules this rather than trying to do the
 * cleanup itself, which means key_put() doesn't have to sleep.
 */
static void key_garbage_collector(struct work_struct *work)
{
	typeof(key_gc_work) *gc = &key_gc_work;
#define KEY_GC_REAP_AGAIN	0x01	/* - Need another cycle */
#define KEY_GC_REAPING_LINKS	0x02	/* - We need to reap links */
#define KEY_GC_DESTROYING	0x04	/* - We need to destroy keys */
#define KEY_GC_SCANNING		0x08	/* - Scan in progress */

	unsigned int chunk = KEY_GC_CHUNK_SIZE;
	unsigned long flags;
	struct key *key;
	time64_t expiry;

	kenter("[%lx,%x]", gc->flags, gc->state);

	mutex_lock(&key_gc_lock);

	if (gc->state & KEY_GC_DESTROYING)
		goto destroy_keys;
	if (gc->state & KEY_GC_SCANNING) {
		spin_lock(&key_serial_lock);
		goto continue_scanning;
	}

	flags = xchg(&gc->flags, 0);
	gc->start = ktime_get_real_seconds();
	gc->state = 0;
	if (flags & BIT(KEY_GC_KEY_EXPIRED))
		gc->state |= KEY_GC_REAPING_LINKS;
	kdebug("new pass %x", gc->state);

	gc->end = TIME64_MAX;

	/* Only holders of key_gc_lock remove entries from key_serial_tree,
	 * so a non-NULL cursor remains valid when key_serial_lock is dropped.
	 */
	spin_lock(&key_serial_lock);
	gc->cursor = rb_first(&key_serial_tree);
	if (gc->cursor)
		gc->state |= KEY_GC_SCANNING;

continue_scanning:
	while (gc->cursor && chunk) {
		key = rb_entry(gc->cursor, struct key, serial_node);
		gc->cursor = rb_next(gc->cursor);
		if (!gc->cursor)
			gc->state &= ~KEY_GC_SCANNING;
		chunk--;

		if (!test_bit_acquire(KEY_FLAG_USER_ALIVE, &key->flags)) {
			/* Clobber key->user after final put seen. */
			goto found_unreferenced_key;
		}

		expiry = key->expiry;
		if (expiry != TIME64_MAX) {
			if (!(key->type->flags & KEY_TYPE_INSTANT_REAP))
				expiry += key_gc_delay;
			if (expiry > gc->start && expiry < gc->end) {
				kdebug("will expire %x in %lld",
				       key_serial(key), expiry - gc->start);
				gc->end = expiry;
			}
		}

		if ((gc->state & KEY_GC_REAPING_LINKS) &&
		    key->type == &key_type_keyring)
			goto found_keyring;

		if (spin_is_contended(&key_serial_lock) || need_resched())
			goto contended;
	}

contended:
	if (!gc->cursor)
		gc->state &= ~KEY_GC_SCANNING;
	spin_unlock(&key_serial_lock);

maybe_resched:
	if (gc->state & KEY_GC_SCANNING) {
		if (!chunk) {
			queue_work(key_gc_wq, &key_gc_work.work);
			goto out;
		}
		cond_resched();
		spin_lock(&key_serial_lock);
		goto continue_scanning;
	}

	/* We've completed the pass.  Set the timer if we need to and queue a
	 * new cycle if necessary.  We keep executing cycles until we find one
	 * where we didn't reap any keys.
	 */
	kdebug("pass complete");

	if (gc->end != TIME64_MAX)
		key_schedule_gc(gc->end);

	if (!list_empty(&key_gc_graveyard)) {
		/* Make sure that all pending keyring payload destructions are
		 * fulfilled and that people aren't now looking at dead or
		 * dying keys that they don't have a reference upon or a link
		 * to.
		 */
		kdebug("gc sync");
		mutex_unlock(&key_gc_lock);
		synchronize_rcu();
		mutex_lock(&key_gc_lock);
	}

	gc->state |= KEY_GC_DESTROYING;

destroy_keys:
	if (!list_empty(&key_gc_graveyard)) {
		kdebug("gc keys");
		key_gc_unused_keys(&key_gc_graveyard);
		if (!list_empty(&key_gc_graveyard)) {
			queue_work(key_gc_wq, &key_gc_work.work);
			goto out;
		}
	}
	gc->state &= ~KEY_GC_DESTROYING;

	if ((gc->state & KEY_GC_REAP_AGAIN) ||
	    test_bit(KEY_GC_REAP_REQUESTED, &gc->flags))
		queue_work(key_gc_wq, &key_gc_work.work);
out:
	mutex_unlock(&key_gc_lock);
	kleave(" [end %x]", gc->state);
	return;

	/* We found an unreferenced key - once we've removed it from the tree,
	 * we can safely drop the lock.
	 */
found_unreferenced_key:
	kdebug("unrefd key %d", key->serial);
	rb_erase(&key->serial_node, &key_serial_tree);
	spin_unlock(&key_serial_lock);

	list_add_tail(&key->graveyard_link, &key_gc_graveyard);
	gc->state |= KEY_GC_REAP_AGAIN;
	goto maybe_resched;

	/* We found a keyring and we need to check the payload for links to
	 * expired or invalidated keys.  We don't flag another reap immediately
	 * as we have to wait for the old payload to be destroyed by RCU before
	 * we can reap the keys to which it refers.
	 */
found_keyring:
	spin_unlock(&key_serial_lock);
	keyring_gc(key, gc->start);
	goto maybe_resched;
}
