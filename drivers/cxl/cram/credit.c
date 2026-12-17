// SPDX-License-Identifier: GPL-2.0
/*
 * Credit-based admission policy for thin-provisioned memory.
 *
 * A credit-pool tracks memory writes on a device-backed thin-provisioned
 * memory node.
 *
 * Clients on this pool (Ex: demotion client) draw credits
 * when placing pages; the pool charges credits on clients based on
 * operation. A software-mediated write would involve THIN credit cost,
 * while a writeable mapping could cost THICK credit cost.
 * THIN cost is set at one credit per page; while THICK cost is set at
 * the worst-case cost for using the page (Ex: compression ratio in CRAM).
 */

#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/mem_credits.h>

/*
 * Take up to @nr credits from @v without going below zero.
 * Returns the credits taken.
 */
static unsigned long credit_take(atomic_long_t *v, unsigned long nr)
{
	long old = atomic_long_read(v);
	long take;

	if (!nr || old <= 0)
		return 0;

	if (nr > LONG_MAX)
		nr = LONG_MAX;

	take = min_t(long, old, (long)nr);
	while (!atomic_long_try_cmpxchg(v, &old, old - take)) {
		if (old <= 0)
			return 0;
		take = min_t(long, old, (long)nr);
	}
	return take;
}

/* Credits allowed by the client limit and the pool budget. */
static unsigned long client_avail(struct mem_credit_client *client,
				  unsigned long requested)
{
	long limit = atomic_long_read(&client->st.limit);
	long held = atomic_long_read(&client->st.held);
	unsigned long avail = 0;

	if (!requested)
		return 0;
	if (limit < 0)		/* MEM_CREDIT_UNLIMITED */
		return requested;
	if (held < limit)
		avail = (unsigned long)(limit - held);
	return min(avail, requested);
}

/* Record a credit grant against a client. */
static void client_update(struct mem_credit_client *client, unsigned long credits)
{
	atomic_long_add(credits, &client->st.held);
}

static unsigned long credits_per_page(struct mem_credit_pool *pool,
				      enum mem_credit_consumption_rate rate)
{
	if (rate == MEM_CREDIT_DEFAULT)
		rate = READ_ONCE(pool->st.rate);
	if (rate == MEM_CREDIT_THICK)
		return max_t(unsigned long, READ_ONCE(pool->st.thick_cost), 1);
	return 1;
}

static void mem_credit_replenish_work_fn(struct work_struct *work);

/**
 * mem_credit_pool_init() - set up a credit pool
 * @pool: pool to fill in
 * @rate: default consumption rate
 * @thick_cost: worst-case credits per page for THICK grants; 0 means 1
 * @ops: device query callbacks
 * @private: argument for @ops
 *
 * The budget starts from the device's current free capacity and is
 * reconciled from there.
 */
void mem_credit_pool_init(struct mem_credit_pool *pool,
			  enum mem_credit_consumption_rate rate,
			  unsigned long thick_cost,
			  const struct mem_credit_ops *ops, void *private)
{
	unsigned long initial;

	if (!thick_cost)
		thick_cost = 1;

	/* Seed the budget at the device's present free media capacity. */
	initial = ops && ops->query_free_credits ?
		(unsigned long)ops->query_free_credits(private) : 0;

	atomic_long_set(&pool->st.credits, (long)initial);
	atomic_long_set(&pool->st.held, 0);
	WRITE_ONCE(pool->st.initial, initial);
	WRITE_ONCE(pool->st.floor, 0); /* Default floor: none. */
	WRITE_ONCE(pool->st.thick_cost, thick_cost);
	WRITE_ONCE(pool->st.rate, rate);
	WRITE_ONCE(pool->st.closed, false);
	pool->ops = ops;
	pool->private = private;
	spin_lock_init(&pool->lock);
	mutex_init(&pool->replenish_lock);

	INIT_DELAYED_WORK(&pool->replenish_work, mem_credit_replenish_work_fn);
	WRITE_ONCE(pool->interval_ms, 0);
	WRITE_ONCE(pool->idle_passes, 0);
	pool->last_kick = 0;
	WRITE_ONCE(pool->replenish_stopped, true);
}
EXPORT_SYMBOL_GPL(mem_credit_pool_init);

void mem_credit_pool_destroy(struct mem_credit_pool *pool)
{
	if (!mem_credit_pool_closed(pool))
		WARN(1, "mem_credit: pool destroyed without close()\n");
	if (!READ_ONCE(pool->replenish_stopped))
		WARN(1, "mem_credit: pool destroyed with the replenish worker running\n");
	mutex_destroy(&pool->replenish_lock);
}
EXPORT_SYMBOL_GPL(mem_credit_pool_destroy);

/**
 * mem_credit_client_register() - attach a consumer to a pool
 * @pool: owning pool
 * @client: the client
 * @limit: maximum credits the client may hold
 */
void mem_credit_client_register(struct mem_credit_pool *pool,
				struct mem_credit_client *client,
				unsigned long limit)
{
	client->pool = pool;
	atomic_long_set(&client->st.limit, (long)limit);
	atomic_long_set(&client->st.held, 0);
}
EXPORT_SYMBOL_GPL(mem_credit_client_register);

void mem_credit_client_unregister(struct mem_credit_client *client)
{
	WARN_ONCE(atomic_long_read(&client->st.held),
		  "mem_credit: client unregistered with credits held\n");
	client->pool = NULL;
}
EXPORT_SYMBOL_GPL(mem_credit_client_unregister);

/* mem_credit_set_limit() - change a client's cap at run time */
void mem_credit_set_limit(struct mem_credit_client *client, unsigned long limit)
{
	atomic_long_set(&client->st.limit, (long)limit);
}
EXPORT_SYMBOL_GPL(mem_credit_set_limit);

/**
 * mem_credit_begin() - grant credits for a consumption operation
 * @client: consuming client
 * @rate: THIN, THICK, or the pool default
 * @nr_pages: pages the caller wants to place
 *
 * Grants up to @nr_pages at @rate and keeps the grant in the pool's
 * held counter until mem_credit_end().
 *
 * Return: pages granted, or 0 if admission is closed or the client is
 * at its limit.  A partial grant is fine.
 */
long mem_credit_begin(struct mem_credit_client *client,
		      enum mem_credit_consumption_rate rate,
		      unsigned long nr_pages)
{
	struct mem_credit_pool *pool = client->pool;
	unsigned long page_cost = credits_per_page(pool, rate);
	long spendable;
	unsigned long avail, took, granted;

	if (!nr_pages)
		return 0;
	if (mem_credit_pool_closed(pool))
		return 0;
	if (nr_pages > ULONG_MAX / page_cost)
		nr_pages = ULONG_MAX / page_cost;

	/*
	 * Check the pool's spendable budget above the floor,
	 * and how much of the client's allowance this grant may take.
	 */
	spendable = atomic_long_read(&pool->st.credits) -
		    (long)READ_ONCE(pool->st.floor);
	if (spendable <= 0) {
		mem_credit_replenish_kick(pool);
		return 0;
	}

	avail = client_avail(client, min_t(unsigned long, spendable,
					   nr_pages * page_cost));
	if (unlikely(!avail))
		return 0;

	/* book the credits and keep in held mode. */
	atomic_long_add(avail, &pool->st.held);

	took = credit_take(&pool->st.credits, avail);
	if (unlikely(!took)) {
		atomic_long_sub(avail, &pool->st.held);
		mem_credit_replenish_kick(pool);
		return 0;
	}

	/* whole pages only */
	granted = took - (took % page_cost);
	if (granted != took)
		/* put back the remainder a partial page could not use */
		atomic_long_add(took - granted, &pool->st.credits);
	if (granted != avail)
		atomic_long_sub(avail - granted, &pool->st.held);

	if (unlikely(!granted))
		return 0;

	client_update(client, granted);
	return granted / page_cost;
}
EXPORT_SYMBOL_GPL(mem_credit_begin);

/**
 * mem_credit_end() - retire credits when the operation is over
 * @client: consuming client
 * @rate: rate used by the grant being retired
 * @nr_pages: pages the operation is done with, landed or aborted
 *
 * Removes the grant from the client and the pool's held counter.  The
 * next reconcile() settles actual credit availability.
 */
void mem_credit_end(struct mem_credit_client *client,
		    enum mem_credit_consumption_rate rate,
		    unsigned long nr_pages)
{
	struct mem_credit_pool *pool = client->pool;
	unsigned long page_cost = credits_per_page(pool, rate);
	unsigned long nr, done;

	if (!nr_pages)
		return;
	if (nr_pages > ULONG_MAX / page_cost)
		nr_pages = ULONG_MAX / page_cost;
	nr = nr_pages * page_cost;

	done = credit_take(&client->st.held, nr);
	if (done != nr)
		WARN_ONCE(1, "mem_credit: retired %lu credits, client had only %lu\n",
			  nr, done);
	if (done)
		atomic_long_sub(done, &pool->st.held);
}
EXPORT_SYMBOL_GPL(mem_credit_end);

/**
 * mem_credit_reconcile() - realign the pool with device media free space
 * @pool: the pool
 * @credits_available: device free space, in credits
 *
 * Sets spendable credits to @credits_available - @held.
 *
 * Return: the applied delta, or 0 on a closed pool.
 */
long mem_credit_reconcile(struct mem_credit_pool *pool, u64 credits_available)
{
	long credits_now, held, target, delta;
	long ret = 0;

	spin_lock(&pool->lock);
	if (mem_credit_pool_closed(pool)) {
		spin_unlock(&pool->lock);
		return 0;
	}

	/*
	 * Read credits before held: a grant op books held first, so held
	 * never trails the credits spent against it.  Doing it the other
	 * way round could admit against space a grant already took.
	 */
	credits_now = atomic_long_read(&pool->st.credits);
	held = atomic_long_read(&pool->st.held);
	target = (long)credits_available - held;
	delta = target - credits_now;

	if (delta > 0)
		atomic_long_add(delta, &pool->st.credits);
	else if (delta < 0)
		atomic_long_sub(-delta, &pool->st.credits);
	ret = delta;
	spin_unlock(&pool->lock);

	if (ret && pool->ops && pool->ops->on_reconcile)
		pool->ops->on_reconcile(pool->private);

	return ret;
}
EXPORT_SYMBOL_GPL(mem_credit_reconcile);

/**
 * mem_credit_replenish() - Check the actual device capacity, then reconcile
 * @pool: the pool to refresh
 *
 * A query result of 0 means unknown or full; behave the same as full.
 *
 * Return: the reconcile() delta.
 */
long mem_credit_replenish(struct mem_credit_pool *pool)
{
	u64 credits_available;
	long delta;

	if (!pool->ops || !pool->ops->query_free_credits)
		return 0;

	mutex_lock(&pool->replenish_lock);
	credits_available = pool->ops->query_free_credits(pool->private);
	delta = mem_credit_reconcile(pool, credits_available);
	mutex_unlock(&pool->replenish_lock);
	return delta;
}
EXPORT_SYMBOL_GPL(mem_credit_replenish);

/**
 * mem_credit_close() - stop admission
 * @pool: the pool to close
 *
 * Grants already handed out are still retired by end().
 */
void mem_credit_close(struct mem_credit_pool *pool)
{
	WRITE_ONCE(pool->st.closed, true);
	atomic_long_set(&pool->st.credits, 0);
}
EXPORT_SYMBOL_GPL(mem_credit_close);

#define MEM_CREDIT_REPLENISH_MAX_BACKOFF	3

/* Periodic reconcile worker. */
static void mem_credit_replenish_work_fn(struct work_struct *work)
{
	struct mem_credit_pool *pool =
		container_of(work, struct mem_credit_pool, replenish_work.work);
	unsigned long interval, backoff;

	if (READ_ONCE(pool->replenish_stopped))
		return;

	if (mem_credit_replenish(pool))
		WRITE_ONCE(pool->idle_passes, 0);
	else
		WRITE_ONCE(pool->idle_passes,
			   READ_ONCE(pool->idle_passes) + 1);

	/*
	 * replenish_stopped is set before cancel/destroy by remove; a
	 * pass already running when it was set exits without re-arming.
	 */
	interval = READ_ONCE(pool->interval_ms);
	backoff = min_t(unsigned long,
			READ_ONCE(pool->idle_passes),
			MEM_CREDIT_REPLENISH_MAX_BACKOFF);
	interval <<= backoff;
	if (READ_ONCE(pool->replenish_stopped))
		return;
	queue_delayed_work(system_wq, &pool->replenish_work,
			   msecs_to_jiffies(interval));
}

/**
 * mem_credit_replenish_start() - start the replenish worker
 * @pool: the pool
 * @interval_ms: reconcile cadence
 */
int mem_credit_replenish_start(struct mem_credit_pool *pool,
			       unsigned long interval_ms)
{
	if (!interval_ms)
		return -EINVAL;
	if (!pool->ops || !pool->ops->query_free_credits)
		return -EINVAL;

	WRITE_ONCE(pool->interval_ms, interval_ms);
	WRITE_ONCE(pool->idle_passes, 0);
	WRITE_ONCE(pool->replenish_stopped, false);
	queue_delayed_work(system_wq, &pool->replenish_work, 0);
	return 0;
}
EXPORT_SYMBOL_GPL(mem_credit_replenish_start);

/**
 * mem_credit_replenish_stop() - stop the worker and wait for it
 * @pool: the pool whose worker to stop
 */
void mem_credit_replenish_stop(struct mem_credit_pool *pool)
{
	spin_lock(&pool->lock);
	WRITE_ONCE(pool->replenish_stopped, true);
	spin_unlock(&pool->lock);
	cancel_delayed_work_sync(&pool->replenish_work);
}
EXPORT_SYMBOL_GPL(mem_credit_replenish_stop);

/**
 * mem_credit_replenish_kick() - wake the replenish worker early
 * @pool: the pool
 *
 * Rate-limited to one kick per half-interval.  Safe in atomic/RCU
 * context.
 */
void mem_credit_replenish_kick(struct mem_credit_pool *pool)
{
	unsigned long interval, half, now;

	spin_lock(&pool->lock);
	if (READ_ONCE(pool->replenish_stopped))
		goto out;

	interval = READ_ONCE(pool->interval_ms);
	if (!interval)
		goto out;

	half = max_t(unsigned long, msecs_to_jiffies(interval) / 2, 1);
	now = jiffies;
	if (pool->last_kick &&
	    time_before(now, pool->last_kick + half))
		goto out;

	pool->last_kick = now;
	mod_delayed_work(system_wq, &pool->replenish_work, 0);
out:
	spin_unlock(&pool->lock);
}
EXPORT_SYMBOL_GPL(mem_credit_replenish_kick);

/**
 * mem_credit_pool_read() - copy the pool counters for diagnostics
 * @pool: the pool to snapshot
 * @st: destination snapshot
 */
void mem_credit_pool_read(struct mem_credit_pool *pool,
			  struct mem_credit_pool_state *st)
{
	atomic_long_set(&st->credits, atomic_long_read(&pool->st.credits));
	atomic_long_set(&st->held, atomic_long_read(&pool->st.held));
	st->initial = READ_ONCE(pool->st.initial);
	st->thick_cost = READ_ONCE(pool->st.thick_cost);
	st->rate = READ_ONCE(pool->st.rate);
	st->closed = mem_credit_pool_closed(pool);
}
EXPORT_SYMBOL_GPL(mem_credit_pool_read);

/** mem_credit_client_read() - copy a client's counters for diagnostics */
void mem_credit_client_read(struct mem_credit_client *client,
			    struct mem_credit_client_state *st)
{
	atomic_long_set(&st->limit, atomic_long_read(&client->st.limit));
	atomic_long_set(&st->held, atomic_long_read(&client->st.held));
}
EXPORT_SYMBOL_GPL(mem_credit_client_read);
