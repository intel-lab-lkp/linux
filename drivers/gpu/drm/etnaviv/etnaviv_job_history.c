// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Mecha Systems Pvt Ltd
 */

#include <linux/kref.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "etnaviv_drv.h"
#include "etnaviv_job_history.h"

#define ETNA_NR_JOB_RECORDS 256

struct etnaviv_job_history {
	struct kref refcount;

	/* protects seq and records, taken in the IRQ handler */
	spinlock_t lock;
	u64 seq;
	struct drm_etnaviv_job_record records[ETNA_NR_JOB_RECORDS];
};

struct etnaviv_job_history *
etnaviv_job_history_lookup(struct etnaviv_file_private *ctx, unsigned int pipe)
{
	/* pairs with the cmpxchg_release(..) in etnaviv_job_history_create(..) */
	return etnaviv_job_history_get(smp_load_acquire(&ctx->job_history[pipe]));
}

struct etnaviv_job_history *
etnaviv_job_history_get(struct etnaviv_job_history *history)
{
	if (history)
		kref_get(&history->refcount);

	return history;
}

static void etnaviv_job_history_release(struct kref *kref)
{
	struct etnaviv_job_history *history =
		container_of(kref, struct etnaviv_job_history, refcount);

	kfree(history);
}

void etnaviv_job_history_put(struct etnaviv_job_history *history)
{
	if (history)
		kref_put(&history->refcount, etnaviv_job_history_release);
}

void etnaviv_job_history_add(struct etnaviv_job_history *history,
			     struct drm_etnaviv_job_record *record)
{
	spin_lock(&history->lock);
	record->seq = ++history->seq;
	history->records[record->seq % ETNA_NR_JOB_RECORDS] = *record;
	spin_unlock(&history->lock);
}

/* the history of a file and pipe is allocated on the first read */
static struct etnaviv_job_history *
etnaviv_job_history_create(struct etnaviv_file_private *ctx, unsigned int pipe)
{
	struct etnaviv_job_history *history, *old;

	/* pairs with the cmpxchg_release(..) below */
	history = smp_load_acquire(&ctx->job_history[pipe]);
	if (history)
		return history;

	history = kzalloc_obj(*history);
	if (!history)
		return NULL;

	kref_init(&history->refcount);
	spin_lock_init(&history->lock);

	old = cmpxchg_release(&ctx->job_history[pipe], NULL, history);
	if (old) {
		etnaviv_job_history_put(history);
		return old;
	}

	return history;
}

static u64 etnaviv_job_history_oldest(u64 last)
{
	if (last > ETNA_NR_JOB_RECORDS)
		return last - ETNA_NR_JOB_RECORDS + 1;

	return 1;
}

int etnaviv_job_history_read(struct etnaviv_file_private *ctx,
			     struct drm_etnaviv_job_history *args)
{
	struct etnaviv_job_history *history;
	struct drm_etnaviv_job_record record;
	u64 last, start;
	u32 size, n = 0, i;

	if (args->flags)
		return -EINVAL;

	/* records can grow, a reader gets the part of each one it knows */
	if (args->record_size <
	    offsetofend(struct drm_etnaviv_job_record, reserved) ||
	    args->record_size > SZ_4K)
		return -EINVAL;
	size = min_t(u32, args->record_size,
		     sizeof(struct drm_etnaviv_job_record));

	history = etnaviv_job_history_create(ctx, args->pipe);
	if (!history)
		return -ENOMEM;

	spin_lock_irq(&history->lock);
	last = history->seq;
	if (args->since_seq < last) {
		start = max(args->since_seq + 1, etnaviv_job_history_oldest(last));
		n = min_t(u64, last - start + 1, args->count);
		/* the next record overwrites the oldest one, read it with seq */
		record = history->records[start % ETNA_NR_JOB_RECORDS];
	}
	spin_unlock_irq(&history->lock);

	for (i = 0; i < n; i++) {
		void __user *dst = u64_to_user_ptr(args->records +
						   (u64)i * args->record_size);

		if (i) {
			spin_lock_irq(&history->lock);
			record = history->records[(start + i) %
						  ETNA_NR_JOB_RECORDS];
			spin_unlock_irq(&history->lock);

			/* overwritten since seq was read */
			if (record.seq != start + i)
				break;
		}

		if (copy_struct_to_user(dst, args->record_size, &record,
					sizeof(record), NULL))
			return -EFAULT;
	}

	args->count = i;
	args->record_size = size;
	args->last_seq = last;

	return 0;
}
