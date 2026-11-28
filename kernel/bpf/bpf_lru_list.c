// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2016 Facebook
 */
#include <linux/cpumask.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/percpu.h>

#include "bpf_lru_list.h"

#define LOCAL_FREE_TARGET		(128)
#define LOCAL_NR_SCANS			LOCAL_FREE_TARGET

#define PERCPU_FREE_TARGET		(4)
#define PERCPU_NR_SCANS			PERCPU_FREE_TARGET

#define IS_LOCAL_LIST_TYPE(t)	((t) >= BPF_LOCAL_LIST_T_OFFSET)

/* bpf_lru_node helpers */
static bool bpf_lru_node_is_ref(const struct bpf_lru_node *node)
{
	return READ_ONCE(node->ref);
}

static void bpf_lru_node_clear_ref(struct bpf_lru_node *node)
{
	WRITE_ONCE(node->ref, 0);
}

static u8 bpf_lru_node_pending_free(const struct bpf_lru_node *node)
{
	/* Pair with the release store after the RCU grace period. */
	return smp_load_acquire(&node->pending_free);
}

static void bpf_lru_node_set_free_ready(struct bpf_lru_node *node)
{
	/* Publish readiness only after the RCU grace period has elapsed. */
	smp_store_release(&node->pending_free, BPF_LRU_FREE_READY);
}

static void bpf_lru_rcu_done(struct rcu_head *rcu)
{
	struct bpf_lru *lru = container_of(rcu, struct bpf_lru, rcu);
	struct llist_node *node, *next;

	node = llist_del_all(&lru->rcu_waiting);
	while (node) {
		struct bpf_lru_node *lru_node;

		next = node->next;
		lru_node = container_of(node, struct bpf_lru_node, rcu_node);
		bpf_lru_node_set_free_ready(lru_node);
		node = next;
	}

	atomic_set(&lru->rcu_in_progress, 0);
	wake_up_all(&lru->rcu_wait);
	if (!llist_empty(&lru->rcu_pending))
		irq_work_queue(&lru->rcu_work);
}

static void bpf_lru_rcu_work(struct irq_work *work)
{
	struct bpf_lru *lru = container_of(work, struct bpf_lru, rcu_work);
	struct llist_node *node, *next;

	if (atomic_xchg(&lru->rcu_in_progress, 1))
		return;

	node = llist_del_all(&lru->rcu_pending);
	if (!node) {
		atomic_set(&lru->rcu_in_progress, 0);
		wake_up_all(&lru->rcu_wait);
		return;
	}

	next = node->next;
	while (node) {
		struct llist_node *current_node = node;

		node = next;
		next = node ? node->next : NULL;
		llist_add(current_node, &lru->rcu_waiting);
	}

	call_rcu_hurry(&lru->rcu, bpf_lru_rcu_done);
}

static void bpf_lru_node_defer_free(struct bpf_lru *lru,
				    struct bpf_lru_node *node)
{
	if (cmpxchg(&node->pending_free, BPF_LRU_FREE_NONE,
		    BPF_LRU_FREE_PENDING) != BPF_LRU_FREE_NONE)
		return;

	llist_add(&node->rcu_node, &lru->rcu_pending);
	irq_work_queue(&lru->rcu_work);
}

static void bpf_lru_list_count_inc(struct bpf_lru_list *l,
				   enum bpf_lru_list_type type)
{
	if (type < NR_BPF_LRU_LIST_COUNT)
		l->counts[type]++;
}

static void bpf_lru_list_count_dec(struct bpf_lru_list *l,
				   enum bpf_lru_list_type type)
{
	if (type < NR_BPF_LRU_LIST_COUNT)
		l->counts[type]--;
}

static void __bpf_lru_node_move_to_free(struct bpf_lru_list *l,
					struct bpf_lru_node *node,
					struct list_head *free_list,
					enum bpf_lru_list_type tgt_free_type)
{
	if (WARN_ON_ONCE(IS_LOCAL_LIST_TYPE(node->type)))
		return;

	/* If the removing node is the next_inactive_rotation candidate,
	 * move the next_inactive_rotation pointer also.
	 */
	if (&node->list == l->next_inactive_rotation)
		l->next_inactive_rotation = l->next_inactive_rotation->prev;

	bpf_lru_list_count_dec(l, node->type);

	node->type = tgt_free_type;
	WRITE_ONCE(node->pending_free, BPF_LRU_FREE_NONE);
	list_move(&node->list, free_list);
}

/* Move nodes from local list to the LRU list */
static void __bpf_lru_node_move_in(struct bpf_lru_list *l,
				   struct bpf_lru_node *node,
				   enum bpf_lru_list_type tgt_type)
{
	if (WARN_ON_ONCE(!IS_LOCAL_LIST_TYPE(node->type)) ||
	    WARN_ON_ONCE(IS_LOCAL_LIST_TYPE(tgt_type)))
		return;

	bpf_lru_list_count_inc(l, tgt_type);
	WRITE_ONCE(node->type, tgt_type);
	bpf_lru_node_clear_ref(node);
	/* Reset pending_free only when moving to the free list */
	if (tgt_type == BPF_LRU_LIST_T_FREE)
		WRITE_ONCE(node->pending_free, BPF_LRU_FREE_NONE);
	list_move(&node->list, &l->lists[tgt_type]);
}

/* Move nodes between or within active and inactive list (like
 * active to inactive, inactive to active or tail of active back to
 * the head of active).
 */
static void __bpf_lru_node_move(struct bpf_lru_list *l,
				struct bpf_lru_node *node,
				enum bpf_lru_list_type tgt_type)
{
	if (WARN_ON_ONCE(IS_LOCAL_LIST_TYPE(node->type)) ||
	    WARN_ON_ONCE(IS_LOCAL_LIST_TYPE(tgt_type)))
		return;

	if (node->type != tgt_type) {
		bpf_lru_list_count_dec(l, node->type);
		bpf_lru_list_count_inc(l, tgt_type);
		WRITE_ONCE(node->type, tgt_type);
	}
	bpf_lru_node_clear_ref(node);

	/* If the moving node is the next_inactive_rotation candidate,
	 * move the next_inactive_rotation pointer also.
	 */
	if (&node->list == l->next_inactive_rotation)
		l->next_inactive_rotation = l->next_inactive_rotation->prev;

	list_move(&node->list, &l->lists[tgt_type]);
}

static unsigned int
__bpf_lru_list_reclaim_ready(struct bpf_lru_list *l,
			     unsigned int tgt_nshrink,
			     struct list_head *free_list,
			     enum bpf_lru_list_type tgt_free_type,
			     bool *has_pending)
{
	struct bpf_lru_node *node, *tmp_node;
	unsigned int nshrinked = 0;
	int type;

	*has_pending = false;
	for (type = BPF_LRU_LIST_T_ACTIVE; type <= BPF_LRU_LIST_T_INACTIVE;
	     type++) {
		list_for_each_entry_safe_reverse(node, tmp_node,
						 &l->lists[type], list) {
			u8 pending_free = bpf_lru_node_pending_free(node);

			if (pending_free != BPF_LRU_FREE_READY)
				continue;

			__bpf_lru_node_move_to_free(l, node, free_list,
						    tgt_free_type);
			if (++nshrinked == tgt_nshrink)
				return nshrinked;
		}
	}

	if (!nshrinked) {
		for (type = BPF_LRU_LIST_T_ACTIVE;
		     type <= BPF_LRU_LIST_T_INACTIVE; type++) {
			list_for_each_entry(node, &l->lists[type], list) {
				if (bpf_lru_node_pending_free(node) ==
				    BPF_LRU_FREE_PENDING) {
					*has_pending = true;
					return 0;
				}
			}
		}
	}

	return nshrinked;
}

static bool bpf_lru_list_inactive_low(const struct bpf_lru_list *l)
{
	return l->counts[BPF_LRU_LIST_T_INACTIVE] <
		l->counts[BPF_LRU_LIST_T_ACTIVE];
}

/* Rotate the active list:
 * 1. Start from tail
 * 2. If the node has the ref bit set, it will be rotated
 *    back to the head of active list with the ref bit cleared.
 *    Give this node one more chance to survive in the active list.
 * 3. If the ref bit is not set, move it to the head of the
 *    inactive list.
 * 4. It will at most scan nr_scans nodes
 */
static void __bpf_lru_list_rotate_active(struct bpf_lru *lru,
					 struct bpf_lru_list *l)
{
	struct list_head *active = &l->lists[BPF_LRU_LIST_T_ACTIVE];
	struct bpf_lru_node *node, *tmp_node, *first_node;
	unsigned int i = 0;

	first_node = list_first_entry(active, struct bpf_lru_node, list);
	list_for_each_entry_safe_reverse(node, tmp_node, active, list) {
		if (bpf_lru_node_is_ref(node))
			__bpf_lru_node_move(l, node, BPF_LRU_LIST_T_ACTIVE);
		else
			__bpf_lru_node_move(l, node, BPF_LRU_LIST_T_INACTIVE);

		if (++i == lru->nr_scans || node == first_node)
			break;
	}
}

/* Rotate the inactive list.  It starts from the next_inactive_rotation
 * 1. If the node has ref bit set, it will be moved to the head
 *    of active list with the ref bit cleared.
 * 2. If the node does not have ref bit set, it will leave it
 *    at its current location (i.e. do nothing) so that it can
 *    be considered during the next inactive_shrink.
 * 3. It will at most scan nr_scans nodes
 */
static void __bpf_lru_list_rotate_inactive(struct bpf_lru *lru,
					   struct bpf_lru_list *l)
{
	struct list_head *inactive = &l->lists[BPF_LRU_LIST_T_INACTIVE];
	struct list_head *cur, *last, *next = inactive;
	struct bpf_lru_node *node;
	unsigned int i = 0;

	if (list_empty(inactive))
		return;

	last = l->next_inactive_rotation->next;
	if (last == inactive)
		last = last->next;

	cur = l->next_inactive_rotation;
	while (i < lru->nr_scans) {
		if (cur == inactive) {
			cur = cur->prev;
			continue;
		}

		node = list_entry(cur, struct bpf_lru_node, list);
		next = cur->prev;
		if (bpf_lru_node_is_ref(node))
			__bpf_lru_node_move(l, node, BPF_LRU_LIST_T_ACTIVE);
		if (cur == last)
			break;
		cur = next;
		i++;
	}

	l->next_inactive_rotation = next;
}

/* Shrink the inactive list.  It starts from the tail of the
 * inactive list and only move the nodes without the ref bit
 * set to the designated free list.
 */
static unsigned int
__bpf_lru_list_shrink_inactive(struct bpf_lru *lru,
			       struct bpf_lru_list *l,
			       unsigned int tgt_nshrink,
			       struct list_head *free_list,
			       enum bpf_lru_list_type tgt_free_type)
{
	struct list_head *inactive = &l->lists[BPF_LRU_LIST_T_INACTIVE];
	struct bpf_lru_node *node, *tmp_node;
	unsigned int nshrinked = 0;
	unsigned int i = 0;

	list_for_each_entry_safe_reverse(node, tmp_node, inactive, list) {
		u8 pending_free = bpf_lru_node_pending_free(node);

		if (pending_free == BPF_LRU_FREE_PENDING) {
			return nshrinked + 1;
		} else if (pending_free == BPF_LRU_FREE_READY) {
			__bpf_lru_node_move_to_free(l, node, free_list,
						    tgt_free_type);
			if (++nshrinked == tgt_nshrink)
				break;
		} else if (bpf_lru_node_is_ref(node)) {
			__bpf_lru_node_move(l, node, BPF_LRU_LIST_T_ACTIVE);
		} else if (lru->del_from_htab(lru->del_arg, node)) {
			bpf_lru_node_defer_free(lru, node);
			if (++nshrinked == tgt_nshrink)
				break;
		}

		if (++i == lru->nr_scans)
			break;
	}

	return nshrinked;
}

/* 1. Rotate the active list (if needed)
 * 2. Always rotate the inactive list
 */
static void __bpf_lru_list_rotate(struct bpf_lru *lru, struct bpf_lru_list *l)
{
	if (bpf_lru_list_inactive_low(l))
		__bpf_lru_list_rotate_active(lru, l);

	__bpf_lru_list_rotate_inactive(lru, l);
}

/* Calls __bpf_lru_list_shrink_inactive() to shrink some
 * ref-bit-cleared nodes and move them to the designated
 * free list.
 *
 * If it cannot get a free node after calling
 * __bpf_lru_list_shrink_inactive().  It will just remove
 * one node from either inactive or active list without
 * honoring the ref-bit.  It prefers inactive list to active
 * list in this situation.
 */
static unsigned int __bpf_lru_list_shrink(struct bpf_lru *lru,
					  struct bpf_lru_list *l,
					  unsigned int tgt_nshrink,
					  struct list_head *free_list,
					  enum bpf_lru_list_type tgt_free_type)

{
	struct bpf_lru_node *node, *tmp_node;
	struct list_head *force_shrink_list;
	unsigned int nshrinked;
	bool has_pending;

	nshrinked = __bpf_lru_list_reclaim_ready(l, tgt_nshrink, free_list,
						 tgt_free_type, &has_pending);
	if (nshrinked || has_pending)
		return nshrinked ? nshrinked : 1;

	nshrinked = __bpf_lru_list_shrink_inactive(lru, l, tgt_nshrink,
						   free_list, tgt_free_type);
	if (nshrinked)
		return nshrinked;

	/* Do a force shrink by ignoring the reference bit */
	if (!list_empty(&l->lists[BPF_LRU_LIST_T_INACTIVE]))
		force_shrink_list = &l->lists[BPF_LRU_LIST_T_INACTIVE];
	else
		force_shrink_list = &l->lists[BPF_LRU_LIST_T_ACTIVE];

	list_for_each_entry_safe_reverse(node, tmp_node, force_shrink_list,
					 list) {
		u8 pending_free = bpf_lru_node_pending_free(node);

		if (pending_free == BPF_LRU_FREE_PENDING) {
			return 1;
		} else if (pending_free == BPF_LRU_FREE_READY) {
			__bpf_lru_node_move_to_free(l, node, free_list,
						    tgt_free_type);
			return 1;
		} else if (lru->del_from_htab(lru->del_arg, node)) {
			bpf_lru_node_defer_free(lru, node);
			return 1;
		}
	}

	return 0;
}

/* Flush the nodes from the local pending list to the LRU list */
static void __local_list_flush(struct bpf_lru_list *l,
			       struct bpf_lru_locallist *loc_l)
{
	struct bpf_lru_node *node, *tmp_node;

	list_for_each_entry_safe_reverse(node, tmp_node,
					 &loc_l->pending_list, list) {
		if (bpf_lru_node_pending_free(node) == BPF_LRU_FREE_PENDING)
			continue;
		else if (bpf_lru_node_pending_free(node) == BPF_LRU_FREE_READY)
			__bpf_lru_node_move_in(l, node, BPF_LRU_LIST_T_FREE);
		else if (bpf_lru_node_is_ref(node))
			__bpf_lru_node_move_in(l, node, BPF_LRU_LIST_T_ACTIVE);
		else
			__bpf_lru_node_move_in(l, node,
					       BPF_LRU_LIST_T_INACTIVE);
	}
}

static void bpf_lru_list_pop_free_to_local(struct bpf_lru *lru,
					   struct bpf_lru_locallist *loc_l)
{
	struct bpf_lru_list *l = &lru->common_lru.lru_list;
	struct bpf_lru_node *node, *tmp_node;
	unsigned int nfree = 0;
	LIST_HEAD(tmp_free);

	if (raw_res_spin_lock(&l->lock))
		return;

	__local_list_flush(l, loc_l);

	__bpf_lru_list_rotate(lru, l);

	list_for_each_entry_safe(node, tmp_node, &l->lists[BPF_LRU_LIST_T_FREE],
				 list) {
		__bpf_lru_node_move_to_free(l, node, &tmp_free,
					    BPF_LRU_LOCAL_LIST_T_FREE);
		if (++nfree == lru->target_free)
			break;
	}

	if (nfree < lru->target_free)
		__bpf_lru_list_shrink(lru, l, lru->target_free - nfree,
				      &tmp_free,
				      BPF_LRU_LOCAL_LIST_T_FREE);

	raw_res_spin_unlock(&l->lock);

	/*
	 * Transfer the harvested nodes from the temporary list_head into
	 * the lockless per-CPU free llist.
	 */
	list_for_each_entry_safe(node, tmp_node, &tmp_free, list) {
		list_del(&node->list);
		llist_add(&node->llist, &loc_l->free_llist);
	}
}

static void __local_list_add_pending(struct bpf_lru *lru,
				     struct bpf_lru_locallist *loc_l,
				     int cpu,
				     struct bpf_lru_node *node,
				     u32 hash)
{
	*(u32 *)((void *)node + lru->hash_offset) = hash;
	node->cpu = cpu;
	node->type = BPF_LRU_LOCAL_LIST_T_PENDING;
	WRITE_ONCE(node->pending_free, BPF_LRU_FREE_NONE);
	bpf_lru_node_clear_ref(node);
	list_add(&node->list, &loc_l->pending_list);
}

static struct bpf_lru_node *
__local_list_pop_free(struct bpf_lru_locallist *loc_l)
{
	struct llist_node *llnode;

	llnode = llist_del_first(&loc_l->free_llist);
	if (!llnode)
		return NULL;

	return container_of(llnode, struct bpf_lru_node, llist);
}

static struct bpf_lru_node *
__local_list_pop_pending(struct bpf_lru *lru, struct bpf_lru_locallist *loc_l)
{
	struct bpf_lru_node *node;
	bool force = false;

ignore_ref:
	/* Get from the tail (i.e. older element) of the pending list. */
	list_for_each_entry_reverse(node, &loc_l->pending_list, list) {
		if (bpf_lru_node_pending_free(node) == BPF_LRU_FREE_PENDING)
			continue;

		if ((!bpf_lru_node_is_ref(node) || force) &&
		    bpf_lru_node_pending_free(node) == BPF_LRU_FREE_READY) {
			list_del(&node->list);
			return node;
		}

		if ((!bpf_lru_node_is_ref(node) || force) &&
		    lru->del_from_htab(lru->del_arg, node)) {
			bpf_lru_node_defer_free(lru, node);
			return NULL;
		}
	}

	if (!force) {
		force = true;
		goto ignore_ref;
	}

	return NULL;
}

static struct bpf_lru_node *bpf_percpu_lru_pop_free(struct bpf_lru *lru,
						    u32 hash)
{
	struct list_head *free_list;
	struct bpf_lru_node *node = NULL;
	struct bpf_lru_list *l;
	unsigned long flags;
	int cpu = raw_smp_processor_id();

	l = per_cpu_ptr(lru->percpu_lru, cpu);

	if (raw_res_spin_lock_irqsave(&l->lock, flags))
		return NULL;

	__bpf_lru_list_rotate(lru, l);

	free_list = &l->lists[BPF_LRU_LIST_T_FREE];
	if (list_empty(free_list))
		__bpf_lru_list_shrink(lru, l, PERCPU_FREE_TARGET, free_list,
				      BPF_LRU_LIST_T_FREE);

	if (!list_empty(free_list)) {
		node = list_first_entry(free_list, struct bpf_lru_node, list);
		*(u32 *)((void *)node + lru->hash_offset) = hash;
		bpf_lru_node_clear_ref(node);
		__bpf_lru_node_move(l, node, BPF_LRU_LIST_T_INACTIVE);
	}

	raw_res_spin_unlock_irqrestore(&l->lock, flags);

	return node;
}

static struct bpf_lru_node *bpf_common_lru_pop_free(struct bpf_lru *lru,
						    u32 hash)
{
	struct bpf_lru_locallist *loc_l, *steal_loc_l;
	struct bpf_common_lru *clru = &lru->common_lru;
	struct bpf_lru_node *node;
	int steal, first_steal;
	unsigned long flags;
	int cpu = raw_smp_processor_id();

	loc_l = per_cpu_ptr(clru->local_list, cpu);

	if (raw_res_spin_lock_irqsave(&loc_l->lock, flags))
		return NULL;

	node = __local_list_pop_free(loc_l);
	if (!node) {
		bpf_lru_list_pop_free_to_local(lru, loc_l);
		node = __local_list_pop_free(loc_l);
	}

	if (node)
		__local_list_add_pending(lru, loc_l, cpu, node, hash);

	raw_res_spin_unlock_irqrestore(&loc_l->lock, flags);

	if (node)
		return node;

	/*
	 * No free nodes found from the local free list and
	 * the global LRU list.
	 *
	 * Steal from the local free/pending list of the
	 * current CPU and remote CPU in RR.  It starts
	 * with the loc_l->next_steal CPU.
	 *
	 * Acquire the victim's lock before touching either list. On
	 * acquisition failure (rqspinlock AA or timeout) skip the victim
	 * and try the next CPU.
	 */

	first_steal = loc_l->next_steal;
	steal = first_steal;
	do {
		steal_loc_l = per_cpu_ptr(clru->local_list, steal);

		if (!raw_res_spin_lock_irqsave(&steal_loc_l->lock, flags)) {
			node = __local_list_pop_free(steal_loc_l);
			if (!node)
				node = __local_list_pop_pending(lru, steal_loc_l);
			raw_res_spin_unlock_irqrestore(&steal_loc_l->lock, flags);
		}

		steal = cpumask_next_wrap(steal, cpu_possible_mask);
	} while (!node && steal != first_steal);

	loc_l->next_steal = steal;

	if (!node)
		return NULL;

	if (raw_res_spin_lock_irqsave(&loc_l->lock, flags)) {
		/*
		 * The local pending lock can't be acquired (rqspinlock AA
		 * or timeout). Return the stolen node to the per-CPU
		 * free_llist instead of orphaning it; the next pop_free on
		 * this CPU will pick it up.
		 */
		node->type = BPF_LRU_LOCAL_LIST_T_FREE;
		bpf_lru_node_clear_ref(node);
		WRITE_ONCE(node->pending_free, BPF_LRU_FREE_NONE);
		llist_add(&node->llist, &loc_l->free_llist);
		return NULL;
	}
	__local_list_add_pending(lru, loc_l, cpu, node, hash);
	raw_res_spin_unlock_irqrestore(&loc_l->lock, flags);

	return node;
}

struct bpf_lru_node *bpf_lru_pop_free(struct bpf_lru *lru, u32 hash)
{
	if (lru->percpu)
		return bpf_percpu_lru_pop_free(lru, hash);
	else
		return bpf_common_lru_pop_free(lru, hash);
}

static void bpf_common_lru_push_free(struct bpf_lru *lru,
				     struct bpf_lru_node *node)
{
	u8 node_type = READ_ONCE(node->type);
	unsigned long flags;

	if (WARN_ON_ONCE(node_type == BPF_LRU_LIST_T_FREE) ||
	    WARN_ON_ONCE(node_type == BPF_LRU_LOCAL_LIST_T_FREE))
		return;

	if (node_type == BPF_LRU_LOCAL_LIST_T_PENDING) {
		struct bpf_lru_locallist *loc_l;

		loc_l = per_cpu_ptr(lru->common_lru.local_list, node->cpu);
		if (raw_res_spin_lock_irqsave(&loc_l->lock, flags)) {
			WRITE_ONCE(node->pending_free, BPF_LRU_FREE_READY);
			return;
		}
		if (unlikely(READ_ONCE(node->type) != BPF_LRU_LOCAL_LIST_T_PENDING)) {
			raw_res_spin_unlock_irqrestore(&loc_l->lock, flags);
			goto check_lru_list;
		}
		node->type = BPF_LRU_LOCAL_LIST_T_FREE;
		bpf_lru_node_clear_ref(node);
		list_del(&node->list);
		raw_res_spin_unlock_irqrestore(&loc_l->lock, flags);
		llist_add(&node->llist, &loc_l->free_llist);
		return;
	}

check_lru_list:
	if (raw_res_spin_lock_irqsave(&lru->common_lru.lru_list.lock, flags)) {
		WRITE_ONCE(node->pending_free, BPF_LRU_FREE_READY);
		return;
	}
	__bpf_lru_node_move(&lru->common_lru.lru_list, node,
			    BPF_LRU_LIST_T_FREE);
	raw_res_spin_unlock_irqrestore(&lru->common_lru.lru_list.lock, flags);
}

static void bpf_percpu_lru_push_free(struct bpf_lru *lru,
				     struct bpf_lru_node *node)
{
	struct bpf_lru_list *l;
	unsigned long flags;

	l = per_cpu_ptr(lru->percpu_lru, node->cpu);
	if (raw_res_spin_lock_irqsave(&l->lock, flags)) {
		WRITE_ONCE(node->pending_free, BPF_LRU_FREE_READY);
		return;
	}
	__bpf_lru_node_move(l, node, BPF_LRU_LIST_T_FREE);
	raw_res_spin_unlock_irqrestore(&l->lock, flags);
}

void bpf_lru_push_free(struct bpf_lru *lru, struct bpf_lru_node *node)
{
	if (lru->percpu)
		bpf_percpu_lru_push_free(lru, node);
	else
		bpf_common_lru_push_free(lru, node);
}

void bpf_lru_defer_free(struct bpf_lru *lru, struct bpf_lru_node *node)
{
	bpf_lru_node_defer_free(lru, node);
}

bool bpf_lru_wait_for_rcu(struct bpf_lru *lru)
{
	if (!atomic_read(&lru->rcu_in_progress) &&
	    llist_empty(&lru->rcu_pending) &&
	    llist_empty(&lru->rcu_waiting))
		return false;

	wait_event(lru->rcu_wait,
		   !atomic_read(&lru->rcu_in_progress) &&
		   llist_empty(&lru->rcu_pending) &&
		   llist_empty(&lru->rcu_waiting));
	return true;
}

static void bpf_common_lru_populate(struct bpf_lru *lru, void *buf,
				    u32 node_offset, u32 elem_size,
				    u32 nr_elems)
{
	struct bpf_lru_list *l = &lru->common_lru.lru_list;
	u32 i;

	for (i = 0; i < nr_elems; i++) {
		struct bpf_lru_node *node;

		node = (struct bpf_lru_node *)(buf + node_offset);
		node->type = BPF_LRU_LIST_T_FREE;
		node->pending_free = BPF_LRU_FREE_NONE;
		bpf_lru_node_clear_ref(node);
		list_add(&node->list, &l->lists[BPF_LRU_LIST_T_FREE]);
		buf += elem_size;
	}

	lru->target_free = clamp((nr_elems / num_possible_cpus()) / 2,
				 1, LOCAL_FREE_TARGET);
}

static void bpf_percpu_lru_populate(struct bpf_lru *lru, void *buf,
				    u32 node_offset, u32 elem_size,
				    u32 nr_elems)
{
	u32 i, pcpu_entries;
	int cpu;
	struct bpf_lru_list *l;

	pcpu_entries = nr_elems / num_possible_cpus();

	i = 0;

	for_each_possible_cpu(cpu) {
		struct bpf_lru_node *node;

		l = per_cpu_ptr(lru->percpu_lru, cpu);
again:
		node = (struct bpf_lru_node *)(buf + node_offset);
		node->cpu = cpu;
		node->type = BPF_LRU_LIST_T_FREE;
		node->pending_free = BPF_LRU_FREE_NONE;
		bpf_lru_node_clear_ref(node);
		list_add(&node->list, &l->lists[BPF_LRU_LIST_T_FREE]);
		i++;
		buf += elem_size;
		if (i == nr_elems)
			break;
		if (i % pcpu_entries)
			goto again;
	}
}

void bpf_lru_populate(struct bpf_lru *lru, void *buf, u32 node_offset,
		      u32 elem_size, u32 nr_elems)
{
	if (lru->percpu)
		bpf_percpu_lru_populate(lru, buf, node_offset, elem_size,
					nr_elems);
	else
		bpf_common_lru_populate(lru, buf, node_offset, elem_size,
					nr_elems);
}

static void bpf_lru_locallist_init(struct bpf_lru_locallist *loc_l, int cpu)
{
	INIT_LIST_HEAD(&loc_l->pending_list);
	init_llist_head(&loc_l->free_llist);

	loc_l->next_steal = cpu;

	raw_res_spin_lock_init(&loc_l->lock);
}

static void bpf_lru_list_init(struct bpf_lru_list *l)
{
	int i;

	for (i = 0; i < NR_BPF_LRU_LIST_T; i++)
		INIT_LIST_HEAD(&l->lists[i]);

	for (i = 0; i < NR_BPF_LRU_LIST_COUNT; i++)
		l->counts[i] = 0;

	l->next_inactive_rotation = &l->lists[BPF_LRU_LIST_T_INACTIVE];

	raw_res_spin_lock_init(&l->lock);
}

int bpf_lru_init(struct bpf_lru *lru, bool percpu, u32 hash_offset,
		 del_from_htab_func del_from_htab, void *del_arg)
{
	int cpu;

	init_llist_head(&lru->rcu_pending);
	init_llist_head(&lru->rcu_waiting);
	init_irq_work(&lru->rcu_work, bpf_lru_rcu_work);
	atomic_set(&lru->rcu_in_progress, 0);
	init_waitqueue_head(&lru->rcu_wait);

	if (percpu) {
		lru->percpu_lru = alloc_percpu(struct bpf_lru_list);
		if (!lru->percpu_lru)
			return -ENOMEM;

		for_each_possible_cpu(cpu) {
			struct bpf_lru_list *l;

			l = per_cpu_ptr(lru->percpu_lru, cpu);
			bpf_lru_list_init(l);
		}
		lru->nr_scans = PERCPU_NR_SCANS;
	} else {
		struct bpf_common_lru *clru = &lru->common_lru;

		clru->local_list = alloc_percpu(struct bpf_lru_locallist);
		if (!clru->local_list)
			return -ENOMEM;

		for_each_possible_cpu(cpu) {
			struct bpf_lru_locallist *loc_l;

			loc_l = per_cpu_ptr(clru->local_list, cpu);
			bpf_lru_locallist_init(loc_l, cpu);
		}

		bpf_lru_list_init(&clru->lru_list);
		lru->nr_scans = LOCAL_NR_SCANS;
	}

	lru->percpu = percpu;
	lru->del_from_htab = del_from_htab;
	lru->del_arg = del_arg;
	lru->hash_offset = hash_offset;

	return 0;
}

void bpf_lru_destroy(struct bpf_lru *lru)
{
	do {
		irq_work_sync(&lru->rcu_work);
		rcu_barrier();
		irq_work_sync(&lru->rcu_work);
	} while (atomic_read(&lru->rcu_in_progress) ||
		 !llist_empty(&lru->rcu_pending) ||
		 !llist_empty(&lru->rcu_waiting));

	if (lru->percpu)
		free_percpu(lru->percpu_lru);
	else
		free_percpu(lru->common_lru.local_list);
}
