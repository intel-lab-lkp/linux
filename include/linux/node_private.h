/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_NODE_PRIVATE_H
#define _LINUX_NODE_PRIVATE_H

#include <linux/mm.h>
#include <linux/nodemask.h>

struct page;
struct list_head;
struct pglist_data;

/*
 * Per-node service opt-ins (node_private.caps).  A private node is isolated
 * from all general mm services by default; the registering driver sets these
 * to let specific services operate on its node.
 */
#define NODE_PRIVATE_CAP_RECLAIM	(1UL << 0)	/* allow mm reclaim */
#define NODE_PRIVATE_CAP_USER_NUMA	(1UL << 1)	/* allow mempolicy */
#define NODE_PRIVATE_CAP_HOTUNPLUG	(1UL << 2)	/* allow hot-unplug */
#define NODE_PRIVATE_CAP_DEMOTION	(1UL << 3)	/* allow tiering demotion */
#define NODE_PRIVATE_CAP_NUMA_BALANCING	(1UL << 4)	/* allow NUMA balancing */
#define NODE_PRIVATE_CAP_LTPIN		(1UL << 5)	/* allow GUP pins */

/* POLICY bits share caps; CAPs grow from the low end, POLICYs from here. */
/* anon base pages map read-only; a write must COW-promote off-node */
#define NODE_PRIVATE_POLICY_WRITE_FENCE	(1UL << (BITS_PER_LONG - 1))
/* the owner gates capacity, not the free list: pin zone watermarks to zero */
#define NODE_PRIVATE_POLICY_CREDIT_CAPACITY	(1UL << (BITS_PER_LONG - 2))

/**
 * struct node_private - Per-node container for N_MEMORY_PRIVATE nodes
 *
 * Allocated by the driver and passed to node_private_register().
 * The driver owns the memory and must ensure it remains valid until after
 * node_private_unregister() returns.
 *
 * @owner: Opaque driver identifier
 * @caps: NODE_PRIVATE_CAP_* service opt-ins for the node (zero by default;
 *	  individual capabilities are defined and consumed by later changes)
 * @demotion_open: optional non-consuming demotion probe
 * @allow_placement: optional batch admission for demotion
 * @placement_done: optional completion hook for @allow_placement
 * @wralloc_reserve: optional admission for CPU-writable placements
 * @wralloc_commit: optional commit hook for @wralloc_reserve
 * @wralloc_abort: optional abort hook for @wralloc_reserve
 */
struct node_private {
	void *owner;
	unsigned long caps;
	bool (*demotion_open)(struct node_private *np);
	unsigned long (*allow_placement)(struct node_private *np,
					 unsigned long nr_pages);
	void (*placement_done)(struct node_private *np,
			       unsigned long nr_granted,
			       unsigned long nr_succeeded);
	unsigned long (*wralloc_reserve)(struct node_private *np,
					 unsigned int order);
	void (*wralloc_commit)(struct node_private *np, unsigned int order,
			       struct page *page);
	void (*wralloc_abort)(struct node_private *np, unsigned int order);
};

#ifdef CONFIG_NUMA
#include <linux/mmzone.h>

static inline bool folio_is_private_node(struct folio *folio)
{
	return node_state(folio_nid(folio), N_MEMORY_PRIVATE);
}

static inline bool page_is_private_node(struct page *page)
{
	return node_state(page_to_nid(page), N_MEMORY_PRIVATE);
}

static inline bool node_is_private(int nid)
{
	return node_state(nid, N_MEMORY_PRIVATE);
}

/**
 * node_allows_reclaim - may the mm reclaim from this node?
 * @nid: the node to test
 *
 * Only a private node is ever excluded.  Every other node can safely
 * be operated on by reclaim.
 */
static inline bool node_allows_reclaim(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return true;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_CAP_RECLAIM);
	rcu_read_unlock();
	return ret;
}

/**
 * node_allows_user_numa - may userspace place or migrate memory here?
 * @nid: the node to test
 *
 * Gate all userspace-directed memory operations on a private node.
 *   - mbind()/set_mempolicy()
 *   - move_pages()/migrate_pages()
 *
 * return: true for N_MEMORY and N_MEMORY_PRIVATE with CAP_USER_NUMA.
 *         false for memoryless or opted-out private node.
 */
static inline bool node_allows_user_numa(int nid)
{
	struct node_private *np;
	bool ret;

	if (node_state(nid, N_MEMORY))
		return true;
	if (!node_state(nid, N_MEMORY_PRIVATE))
		return false;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_CAP_USER_NUMA);
	rcu_read_unlock();
	return ret;
}

/**
 * node_allows_hotunplug - may hot-unplug migrate this node's folios?
 * @nid: the node to test
 *
 * True for normal nodes and private nodes opted into CAP_HOTUNPLUG.
 */
static inline bool node_allows_hotunplug(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return true;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_CAP_HOTUNPLUG);
	rcu_read_unlock();
	return ret;
}

/**
 * node_allows_demotion - may kernel tiering demote to this node?
 * @nid: the node to test
 *
 * Governs whether a private node participates in the demotion hierarchy.
 * Demotion accumulates pages on the node, so CAP_DEMOTION requires CAP_RECLAIM
 * (enforced at registration) as a safety valve.
 *
 * return: true for normal nodes and private nodes opted into CAP_DEMOTION.
 */
static inline bool node_allows_demotion(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return true;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_CAP_DEMOTION);
	rcu_read_unlock();
	return ret;
}

/* Is a private node currently open to demotion? */
static inline bool node_demotion_open(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return true;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && np->demotion_open && np->demotion_open(np);
	rcu_read_unlock();
	return ret;
}

/* Finish an admitted demotion batch. */
static inline void node_private_placement_done(int nid,
					       unsigned long nr_granted,
					       unsigned long nr_succeeded)
{
	struct node_private *np;

	if (!nr_granted)
		return;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	if (np && np->placement_done)
		np->placement_done(np, nr_granted, nr_succeeded);
	rcu_read_unlock();
}

/*
 * Ask a private target's owner to admit a demotion batch.  A node
 * that is not private, or an owner without an admission hook, admits
 * everything; an owner without demotion capability refuses.
 */
static inline bool node_private_admit_demotion(int nid, unsigned long nr_pages,
					       unsigned long *granted)
{
	struct node_private *np;

	if (!node_state(nid, N_MEMORY_PRIVATE)) {
		*granted = nr_pages;
		return true;
	}

	np = rcu_dereference(NODE_DATA(nid)->node_private);
	if (!np || !(np->caps & NODE_PRIVATE_CAP_DEMOTION))
		return false;
	if (!np->allow_placement) {
		*granted = nr_pages;
		return true;
	}

	*granted = np->allow_placement(np, nr_pages);
	if (unlikely(*granted > nr_pages)) {
		WARN_ON_ONCE(1);
		*granted = nr_pages;
	}

	return *granted > 0;
}

/* Take a write-allocation reservation. */
static inline unsigned long node_wralloc_reserve(int nid, unsigned int order)
{
	struct node_private *np;
	unsigned long ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return ULONG_MAX;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && np->wralloc_reserve ? np->wralloc_reserve(np, order)
				       : ULONG_MAX;
	rcu_read_unlock();
	return ret;
}

/* Report the pages a wralloc reservation landed on. */
static inline void node_wralloc_commit(int nid, unsigned int order,
				       struct page *page)
{
	struct node_private *np;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	if (np && np->wralloc_commit)
		np->wralloc_commit(np, order, page);
	rcu_read_unlock();
}

/* Return a wralloc reservation that did not land. */
static inline void node_wralloc_abort(int nid, unsigned int order)
{
	struct node_private *np;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	if (np && np->wralloc_abort)
		np->wralloc_abort(np, order);
	rcu_read_unlock();
}

/**
 * node_allows_numa_balancing - may NUMA balancing scan/migrate this node?
 * @nid: the node to test
 *
 * Access-based promotion/migration.  Unlike demotion this is not reclaim-driven,
 * so CAP_NUMA_BALANCING stands alone (no CAP_RECLAIM dependency).
 *
 * return: true for normal nodes and private nodes opted into CAP_NUMA_BALANCING.
 */
static inline bool node_allows_numa_balancing(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return true;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_CAP_NUMA_BALANCING);
	rcu_read_unlock();
	return ret;
}

/**
 * node_allows_ltpin - may a folio on this node be long-term GUP-pinned?
 * @nid: the node to test
 *
 * Opted-out private nodes cause longterm pins to outright fail regardless
 * of ZONE placement (NORMAL would allow, MOVABLE would migrate first).
 *
 * Opted-in private nodes allow longterm pins to operate normally.
 */
static inline bool node_allows_ltpin(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return true;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_CAP_LTPIN);
	rcu_read_unlock();
	return ret;
}

/* Must a write to an anon base page COW-promote? */
static inline bool node_write_fenced(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return false;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_POLICY_WRITE_FENCE);
	rcu_read_unlock();
	return ret;
}

/* Check if the driver controls this node's capacity, not its free pages. */
static inline bool node_pins_watermark(int nid)
{
	struct node_private *np;
	bool ret;

	if (!node_state(nid, N_MEMORY_PRIVATE))
		return false;
	rcu_read_lock();
	np = rcu_dereference(NODE_DATA(nid)->node_private);
	ret = np && (np->caps & NODE_PRIVATE_POLICY_CREDIT_CAPACITY);
	rcu_read_unlock();
	return ret;
}

#else /* !CONFIG_NUMA */

static inline bool folio_is_private_node(struct folio *folio)
{
	return false;
}

static inline bool page_is_private_node(struct page *page)
{
	return false;
}

static inline bool node_is_private(int nid)
{
	return false;
}

static inline bool node_allows_reclaim(int nid)
{
	return true;
}

static inline bool node_allows_user_numa(int nid)
{
	return true;
}

static inline bool node_allows_hotunplug(int nid)
{
	return true;
}

static inline bool node_allows_demotion(int nid)
{
	return true;
}

static inline bool node_demotion_open(int nid)
{
	return true;
}

static inline void node_private_placement_done(int nid,
					       unsigned long nr_granted,
					       unsigned long nr_succeeded)
{
}

static inline unsigned long node_wralloc_reserve(int nid, unsigned int order)
{
	return ULONG_MAX;
}

static inline void node_wralloc_commit(int nid, unsigned int order,
				       struct page *page)
{
}

static inline void node_wralloc_abort(int nid, unsigned int order)
{
}

static inline bool node_allows_numa_balancing(int nid)
{
	return true;
}

static inline bool node_allows_ltpin(int nid)
{
	return true;
}

static inline bool node_write_fenced(int nid)
{
	return false;
}

static inline bool node_pins_watermark(int nid)
{
	return false;
}

#endif /* CONFIG_NUMA */

#if defined(CONFIG_NUMA) && defined(CONFIG_MEMORY_HOTPLUG)

int node_private_register(int nid, struct node_private *np);
int node_private_unregister(int nid);

#else /* !CONFIG_NUMA || !CONFIG_MEMORY_HOTPLUG */

static inline int node_private_register(int nid, struct node_private *np)
{
	return -ENODEV;
}

static inline int node_private_unregister(int nid)
{
	return 0;
}

#endif /* CONFIG_NUMA && CONFIG_MEMORY_HOTPLUG */

#endif /* _LINUX_NODE_PRIVATE_H */
