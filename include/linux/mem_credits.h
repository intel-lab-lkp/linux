/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_MEM_CREDITS_H
#define _LINUX_MEM_CREDITS_H

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/spinlock_types.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>

/*
 * Credit-based admission for thin-provisioned, device-backed memory.
 * One credit is one 4K backing page.
 *
 * reconcile() resets spendable credits from actual device free space;
 * begin() books a grant and end() retires it without refunding.
 * Freed backing returns on the next reconcile().
 */

#define MEM_CREDIT_UNLIMITED	ULONG_MAX

/**
 * enum mem_credit_consumption_rate - rate used to charge a grant
 * @MEM_CREDIT_DEFAULT: use the pool's default rate.
 * @MEM_CREDIT_THIN: one credit per page.
 * @MEM_CREDIT_THICK: thick_cost credits per page.
 */
enum mem_credit_consumption_rate {
	MEM_CREDIT_DEFAULT,
	MEM_CREDIT_THIN,
	MEM_CREDIT_THICK,
};

/**
 * struct mem_credit_ops - device queries
 * @query_free_credits: free backing in credits; 0 means unknown or full
 *	and is treated as no free capacity.
 * @on_reconcile: optional callback after a budget change.
 */
struct mem_credit_ops {
	u64 (*query_free_credits)(void *private);
	void (*on_reconcile)(void *private);
};

/**
 * struct mem_credit_pool_state - pool counters and configuration
 * @credits: spendable budget, may go negative when over-committed
 * @held: outstanding grants
 * @initial: initial budget, for logs and tunables
 * @floor: minimum spendable credits; grants stop at this floor
 * @thick_cost: worst-case credits per page for THICK grants
 * @rate: default consumption rate
 * @closed: admission stopped
 */
struct mem_credit_pool_state {
	atomic_long_t			credits;
	atomic_long_t			held;
	unsigned long			initial;
	unsigned long			floor;
	unsigned long			thick_cost;
	enum mem_credit_consumption_rate	rate;
	bool				closed;
};

/**
 * struct mem_credit_pool - one thin-provisioned store's budget
 * @st: counters and configuration
 * @ops: device queries
 * @private: argument for @ops
 * @lock: serializes reconcile() calls
 * @replenish_lock: serializes query and apply
 * @replenish_work: periodic reconcile worker
 * @interval_ms: worker interval
 * @idle_passes: passes since the last budget change
 * @last_kick: jiffies of the last exhaustion kick
 * @replenish_stopped: worker has been stopped
 */
struct mem_credit_pool {
	struct mem_credit_pool_state	st;
	const struct mem_credit_ops	*ops;
	void				*private;
	spinlock_t			lock;	/* serialize reconcile */
	struct mutex			replenish_lock;	/* serialize replenish */
	struct delayed_work		replenish_work;
	unsigned long			interval_ms;
	unsigned long			idle_passes;	/* since last budget change */
	unsigned long			last_kick;
	bool				replenish_stopped;
};

/**
 * struct mem_credit_client_state - one consumer's state
 * @limit: cap on this consumer's credits
 * @held: credits currently held
 */
struct mem_credit_client_state {
	atomic_long_t		limit;
	atomic_long_t		held;
};

/**
 * struct mem_credit_client - one consumer's share of a pool
 * @st: this consumer's counters
 * @pool: owning pool
 *
 * Register before use and unregister after all call sites are idle.
 */
struct mem_credit_client {
	struct mem_credit_client_state	st;
	struct mem_credit_pool		*pool;
};

/** mem_credit_pool_closed() - has admission been stopped? */
static inline bool mem_credit_pool_closed(struct mem_credit_pool *pool)
{
	return READ_ONCE(pool->st.closed);
}

/**
 * mem_credit_has_budget() - non-consuming admission probe
 * @pool: the pool
 *
 * True when the pool is open and credits remain above the floor.
 */
static inline bool mem_credit_has_budget(struct mem_credit_pool *pool)
{
	return !mem_credit_pool_closed(pool) &&
	       atomic_long_read(&pool->st.credits) >
		       (long)READ_ONCE(pool->st.floor);
}

void mem_credit_pool_init(struct mem_credit_pool *pool,
			  enum mem_credit_consumption_rate rate,
			  unsigned long thick_cost,
			  const struct mem_credit_ops *ops, void *private);
void mem_credit_pool_destroy(struct mem_credit_pool *pool);

void mem_credit_client_register(struct mem_credit_pool *pool,
				struct mem_credit_client *client,
				unsigned long limit);
void mem_credit_client_unregister(struct mem_credit_client *client);
void mem_credit_set_limit(struct mem_credit_client *client,
			  unsigned long limit);

long mem_credit_begin(struct mem_credit_client *client,
		      enum mem_credit_consumption_rate rate,
		      unsigned long nr_pages);
void mem_credit_end(struct mem_credit_client *client,
		    enum mem_credit_consumption_rate rate,
		    unsigned long nr_pages);

/** mem_credit_begin_default() - begin() at the pool's default rate */
static inline long mem_credit_begin_default(struct mem_credit_client *client,
					    unsigned long nr_pages)
{
	return mem_credit_begin(client, MEM_CREDIT_DEFAULT, nr_pages);
}

long mem_credit_reconcile(struct mem_credit_pool *pool, u64 credits_available);
long mem_credit_replenish(struct mem_credit_pool *pool);
void mem_credit_close(struct mem_credit_pool *pool);

int mem_credit_replenish_start(struct mem_credit_pool *pool,
			       unsigned long interval_ms);
void mem_credit_replenish_stop(struct mem_credit_pool *pool);
void mem_credit_replenish_kick(struct mem_credit_pool *pool);

/* Diagnostic snapshots. */
void mem_credit_pool_read(struct mem_credit_pool *pool,
			  struct mem_credit_pool_state *st);
void mem_credit_client_read(struct mem_credit_client *client,
			    struct mem_credit_client_state *st);

#endif /* _LINUX_MEM_CREDITS_H */
