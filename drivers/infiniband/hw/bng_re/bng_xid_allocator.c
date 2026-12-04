// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include "xid_allocator.h"
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/stddef.h>

static void bng_re_xm_consolidate_ranges(struct xid_manager *xm,
					 struct xid_node_info *prev,
					 struct rb_root *tree
);

static int bng_re_xm_trans_range_by_pointer(struct xid_manager *xm, struct xid_node_info *nd);

/**
 * bng_re_xm_rb_insert - common fn for inserting range into rb tree
 *
 *	@param	root - root of rb tree to insert into
 *	@param	data - range to insert
 *	@param	fn - function for compare
 *	@param	return - true for success, false for an issue (duplicate key)
 */
static int bng_re_xm_rb_insert(struct rb_root *root, struct xid_node_info *data,
			       rb_compare_fn_t fn)
{
	struct rb_node **new = &root->rb_node, *parent = NULL;

	/* Figure out where to put new node */
	while (*new) {
		struct xid_node_info *this = container_of(*new, struct xid_node_info, node);
		int result = fn(data, this);

		parent = *new;
		if (result < 0)
			new = &((*new)->rb_left);
		else if (result > 0)
			new = &((*new)->rb_right);
		else
			return false;
	}

	/* Add new node and rebalance tree. */
	rb_link_node(&data->node, parent, new);
	rb_insert_color(&data->node, root);

	return true;
}

static int bng_re_xi_free_compare(void *left, void *right)
{
	struct xid_node_info *lp = (struct xid_node_info *)left;
	struct xid_node_info *rp = (struct xid_node_info *)right;

	if (lp->xi_num_ids != rp->xi_num_ids)
		return lp->xi_num_ids - rp->xi_num_ids;

	return lp->xi_starting_id - rp->xi_starting_id;
}

static int bng_re_xi_alloced_compare(void *left, void *right)
{
	struct xid_node_info *lp = (struct xid_node_info *)left;
	struct xid_node_info *rp = (struct xid_node_info *)right;

	return lp->xi_starting_id - rp->xi_starting_id;
}

/**************************************************
 * util fns for the id based tree				  *
 **************************************************/

/**
 * bng_re_xm_insert_by_id -  insert info into xid based tree.	Info is a range
 *of available ids
 *
 *	@param	root - root of rb tree to insert into
 *	@param	data - range to insert
 *	@param	return - 0 for success, -1 for error
 */
static int bng_re_xm_insert_by_id(struct rb_root *root,
				  struct xid_node_info *data)
{
	return bng_re_xm_rb_insert(root, data, bng_re_xi_alloced_compare);
}

/**
 * bng_re_xm_search_by_id -  search xid based tree.
 *
 *	@param	root - root of rb tree to search
 *	@param	xid - xid to search
 *	@param	return - range which was found; or NULL
 */
static struct xid_node_info *bng_re_xm_search_by_id(struct rb_root *root, int xid)
{
	struct rb_node *node = root->rb_node;

	while (node) {
		struct xid_node_info *data = container_of(node, struct xid_node_info, node);
		int result;

		result = xid - data->xi_starting_id;

		if (result < 0)
			node = node->rb_left;
		else if (result > 0)
			node = node->rb_right;
		else
			return data;
	}
	return NULL;
}

/**************************************************
 * util fns for the free range based tree		  *
 **************************************************/

/**
 * bng_re_xm_insert_by_free_range -  insert info into range based tree.
 *							  Info is a range of ids. Order by
 *range size.
 *
 *	@param	root - root of rb tree to insert into
 *	@param	data - range to insert
 *	@return      - 0 for success, -1 for error
 */
static int bng_re_xm_insert_by_free_range(struct rb_root *root,
					  struct xid_node_info *data)
{
	return bng_re_xm_rb_insert(root, data, bng_re_xi_free_compare);
}

/**
 * bng_re_xm_search_best_free -  look for best range for requested number of
 *   ids.
 *
 *	@param	root - root of rb tree to insert into
 *	@param	ids_required - number of ids needed
 *	@return	         - best matching range
 */
static struct xid_node_info *bng_re_xm_search_best_free(struct rb_root *root,
							int ids_required)
{
	struct rb_node *node = root->rb_node;
	struct xid_node_info *best = NULL;

	while (node) {
		struct xid_node_info *data = container_of(node, struct xid_node_info, node);

		if (data->xi_num_ids == ids_required) {
			best = data;
			break;
		} else if (data->xi_num_ids > ids_required) {
			best = data;
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	return best;
}

/**
 * bng_re_xm_reset_pending_ranges -
 *
 *	@param	root - root of rb tree to insert into
 */
static	int bng_re_xm_reset_pending_ranges(struct xid_manager *xm)
{
	struct rb_root *root = &xm->xm_pending_tree;
	struct rb_node *node = root->rb_node;
	struct xid_node_info *data = NULL;
	int num_resets = 0;
	/* pending => free tree */
	while (node) {
		data = container_of(node, struct xid_node_info, node);
		num_resets++;
		bng_re_xm_trans_range_by_pointer(xm, data);
		node = root->rb_node;
	}
	return num_resets;
}

/**
 * bng_re_xm_search_best_free_wrapper -  look for best range for requested number of
 *ids.
 *
 *	@param	root - root of rb tree to insert into
 *	@param	ids_required - number of ids needed
 *	@param	best range or NULL
 */
static struct xid_node_info *bng_re_xm_search_best_free_wrapper(struct xid_manager *xm,
								int ids_required)
{
	struct xid_node_info *best = NULL;
	int num_resets;

	best = bng_re_xm_search_best_free(&xm->xm_free_tree, ids_required);
	if (!best) {
		num_resets = bng_re_xm_reset_pending_ranges(xm);
		if (num_resets > 0)
			best = bng_re_xm_search_best_free(&xm->xm_free_tree, ids_required);
	}
	return best;
}

/* for all trees - common removal function */
static void bng_re_xm_del_from_tree(struct rb_root *root,
				    struct xid_node_info *data)
{
	if (data)
		rb_erase(&data->node, root);
}

/**************************************************
 * util fns for the xid_node_info				  *
 **************************************************/

static struct xid_node_info *bng_re_xm_tree_info_alloc(gfp_t gfp)
{
	return kzalloc_obj(struct xid_node_info, gfp);
}

static void bng_re_xm_tree_info_del(struct xid_node_info *xi)
{
	kfree(xi);
}

/**
 *	bng_re_xm_init - initialize xid manager structure
 *
 *	@param	start_id - starting id
 *	@param	max_ids - size of id pool
 *	@param	max_active_ids - cap on active IDs (caller passes e.g. max_ids for AH/IQM)
 *	@param	avoid_reuse - whether or not to avoid immediate xid reuse
 *
 *	@return - xid manager, or NULL on failure (e.g. max_active_ids > max_ids)
 */
struct xid_manager *bng_re_xm_init(int start_id, int max_ids, int max_active_ids,
				   bool avoid_reuse)
{
	struct xid_manager *p = kzalloc(sizeof(*p), GFP_KERNEL);
	struct xid_node_info *xi = NULL;

	if (!p)
		return NULL;
	if (max_active_ids > max_ids)
		goto err;
	spin_lock_init(&p->xm_lock);
	p->xm_free_tree = RB_ROOT;
	p->xm_allocated_tree = RB_ROOT;
	p->xm_pending_tree = RB_ROOT;
	p->xm_num_ids = max_ids;
	p->xm_starting_id = start_id;
	p->xm_max_active_ids = max_active_ids;
	p->xm_curr_active_ids = 0;
	/* Add initial range to the free tree */
	xi = bng_re_xm_tree_info_alloc(GFP_KERNEL);
	if (!xi)
		goto err;
	xi->xi_starting_id = start_id;
	xi->xi_num_ids = max_ids;
	xi->xi_state = X_FREED;
	bng_re_xm_insert_by_free_range(&p->xm_free_tree, xi);
	p->xm_head = xi;
	p->xm_avoid_reuse = avoid_reuse;
	/* Initialize current counters - start with all IDs in free state */
	p->xm_stats.xs_current_free_ids = max_ids;
	p->xm_stats.xs_current_alloc_ids = 0;
	p->xm_stats.xs_current_pending_free_ids = 0;
	p->xm_stats.xs_max_alloc_ids = 0;
	return p;
err:
	kfree(p);
	return NULL;
}

static struct xid_node_info *bng_re_xm_find_best_free_range(struct xid_manager *xm,
							    int num_ids)
{
	struct xid_node_info *best = NULL;

	best = bng_re_xm_search_best_free_wrapper(xm, num_ids);

	return best;
}

/**
 *	bng_re_xm_alloc_range - Allocate a range from the free pool
 *
 *	@param	xm -
 *	@param	num_ids - number of ids required
 *	@param	tag - tag for the allocation
 *
 *	@return - starting id for the range, or negative on failure
 */
int bng_re_xm_alloc_range(struct xid_manager *xm, int num_ids, int tag)
{
	struct xid_node_info *xi_alloced;
	struct xid_node_info *xi_free;
	int starting_id = -1;
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);
	if (xm->xm_curr_active_ids >= xm->xm_max_active_ids) {
		xm->xm_stats.xs_alloc_err_active_limit_ctr++;
		goto exit;
	}
	xi_free = bng_re_xm_find_best_free_range(xm, num_ids);

	if (!xi_free) {
		/* couldnt find that joint */
		xm->xm_stats.xs_alloc_err_ctr++;
		goto exit;
	}

	/*remove it from the tree because; after we change the num ids
	 * it has to be reinserted into the optimal position
	 */
	bng_re_xm_del_from_tree(&xm->xm_free_tree, xi_free);

	if (num_ids == xi_free->xi_num_ids) {
		/* an exact fit.	 Just move it to the allocated tree */
		xi_free->xi_state = X_ALLOCED;
		bng_re_xm_insert_by_id(&xm->xm_allocated_tree, xi_free);
		starting_id = xi_free->xi_starting_id;
		xi_free->xi_tag = tag;
		goto count_exit;
	}
	/* not exact match. need a range split */
	xi_alloced = bng_re_xm_tree_info_alloc(GFP_ATOMIC);
	if (!xi_alloced) {
		/* put the range back; we removed it from the free tree above */
		bng_re_xm_insert_by_free_range(&xm->xm_free_tree, xi_free);
		xm->xm_stats.xs_alloc_err_ctr++;
		goto exit;
	}
	*xi_alloced = *xi_free;
	xi_alloced->xi_next = xi_free;
	xi_alloced->xi_num_ids = num_ids;
	xi_alloced->xi_state = X_ALLOCED;
	xi_alloced->xi_tag = tag;
	if (xi_free->xi_prev)
		xi_free->xi_prev->xi_next = xi_alloced;
	/* We copied over the other fields already : starting id, prev ptr */
	bng_re_xm_insert_by_id(&xm->xm_allocated_tree, xi_alloced);

	/* adjust the range of the free entries */
	xi_free->xi_prev = xi_alloced;
	xi_free->xi_starting_id += num_ids;
	xi_free->xi_num_ids -= num_ids;
	/* Now reinsert into the free tree */
	bng_re_xm_insert_by_free_range(&xm->xm_free_tree, xi_free);
	if (xm->xm_head == xi_free) {
		/*newly alloced entry may be the first one */
		xm->xm_head = xi_alloced;
	}
	starting_id = xi_alloced->xi_starting_id;
count_exit:
	/* Update current counters: move IDs to allocated tree */
	xm->xm_stats.xs_current_free_ids -= num_ids;
	xm->xm_stats.xs_current_alloc_ids += num_ids;
	xm->xm_curr_active_ids++;
	/* Update maximum allocated IDs if we reached a new high */
	if (xm->xm_stats.xs_current_alloc_ids > xm->xm_stats.xs_max_alloc_ids)
		xm->xm_stats.xs_max_alloc_ids = xm->xm_stats.xs_current_alloc_ids;
	xm->xm_stats.xs_alloc_op_ctr++;
	xm->xm_stats.xs_alloc_count_ctr += num_ids;
exit:
	spin_unlock_irqrestore(&xm->xm_lock, flags);
	return starting_id;
}

/**
 *	bng_re_xm_free_range - find a range by id and free it, optionally
 *	decrementing the active-id count.
 *
 *	@param	xm - xid manager
 *	@param	id - id of range to free, or BNG_RE_XID_DECR_ONLY for decr only
 *	@param	decr_active - if true, decrement curr_active_ids; for normal id
 *		also remove from tree. For BNG_RE_XID_DECR_ONLY must be true.
 *	@return - 0 for success, negative on error
 */
int bng_re_xm_free_range(struct xid_manager *xm, int id, bool decr_active)
{
	struct xid_node_info *xi_alloced;
	unsigned long flags;
	int rc = -1;
	int num_ids;

	spin_lock_irqsave(&xm->xm_lock, flags);

	/*	dump_stack(); */
	if (id == BNG_RE_XID_DECR_ONLY) {
		if (!decr_active) {
			/* spec: log error */
			goto exit;
		}
		xm->xm_curr_active_ids--;
		xm->xm_stats.xs_free_decr_only++;
		rc = 0;
		goto exit;
	}

	xi_alloced = bng_re_xm_search_by_id(&xm->xm_allocated_tree, id);
	if (!xi_alloced) {
		xm->xm_stats.xs_free_err_ctr++;
		goto exit;
	}
	num_ids = xi_alloced->xi_num_ids;
	bng_re_xm_trans_range_by_pointer(xm, xi_alloced);
	xm->xm_stats.xs_free_op_ctr++;
	xm->xm_stats.xs_free_count_ctr += num_ids;
	if (decr_active) {
		xm->xm_curr_active_ids--;
		xm->xm_stats.xs_free_decr_and_remove++;
	} else {
		xm->xm_stats.xs_free_remove_only++;
	}
	rc = 0;
exit:
	spin_unlock_irqrestore(&xm->xm_lock, flags);
	return rc;
}

bool bng_re_xm_is_id_allocated(struct xid_manager *xm, int id)
{
	struct xid_node_info *n = NULL;
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);
	n = bng_re_xm_search_by_id(&xm->xm_allocated_tree, id);
	spin_unlock_irqrestore(&xm->xm_lock, flags);

	return n ? true : false;
}

/**
 *	bng_re_xm_trans_range_by_pointer - trans range to next tree
 *
 *	@param	xm -
 *	@param	 struct xid_node_info * - node to free
 *	@param	 new_state = new state to go to
 *	@return - 0 for success
 */
static int bng_re_xm_trans_range_by_pointer(struct xid_manager *xm, struct xid_node_info *nd)
{
	struct rb_root *curr_tree;
	struct rb_root *new_tree;
	int target_state;

	if (xm->xm_avoid_reuse) {
		if (nd->xi_state == X_ALLOCED) {
			curr_tree = &xm->xm_allocated_tree;
			new_tree = &xm->xm_pending_tree;
			target_state = X_FREE_PENDING;
		} else if (nd->xi_state == X_FREE_PENDING) {
			curr_tree = &xm->xm_pending_tree;
			new_tree = &xm->xm_free_tree;
			target_state = X_FREED;
		} else {
			return -1;
		}
	} else {
		if (nd->xi_state == X_ALLOCED) {
			curr_tree = &xm->xm_allocated_tree;
			new_tree = &xm->xm_free_tree;
			target_state = X_FREED;
		} else {
			return -1;
		}
	}

	bng_re_xm_del_from_tree(curr_tree, nd);

	/* Update current counters based on state transition */
	if (nd->xi_state == X_ALLOCED && target_state == X_FREE_PENDING) {
		/* ALLOCED -> PENDING: move IDs from allocated to pending */
		xm->xm_stats.xs_current_alloc_ids -= nd->xi_num_ids;
		xm->xm_stats.xs_current_pending_free_ids += nd->xi_num_ids;
	} else if (nd->xi_state == X_FREE_PENDING && target_state == X_FREED) {
		/* PENDING -> FREE: move IDs from pending to free */
		xm->xm_stats.xs_current_pending_free_ids -= nd->xi_num_ids;
		xm->xm_stats.xs_current_free_ids += nd->xi_num_ids;
	} else if (nd->xi_state == X_ALLOCED && target_state == X_FREED) {
		/* ALLOCED -> FREE (direct): move IDs from allocated to free */
		xm->xm_stats.xs_current_alloc_ids -= nd->xi_num_ids;
		xm->xm_stats.xs_current_free_ids += nd->xi_num_ids;
	}

	nd->xi_state = target_state;
	bng_re_xm_insert_by_free_range(new_tree, nd);

	if (nd->xi_next && nd->xi_next->xi_state == target_state)
		bng_re_xm_consolidate_ranges(xm, nd, new_tree);
	if (nd->xi_prev && nd->xi_prev->xi_state == target_state)
		bng_re_xm_consolidate_ranges(xm, nd->xi_prev, new_tree);
	return 0;
}

/**
 *	bng_re_xm_consolidate_ranges - combine 2 ranges.
 *
 *	@param	xm - xid manager
 *	@param	prev - previous range; which will include
 *				   the next block after this call
 */
static void bng_re_xm_consolidate_ranges(struct xid_manager *xm,
					 struct xid_node_info *prev,
					 struct rb_root *root)
{
	struct xid_node_info *next;

	next = prev->xi_next;

	bng_re_xm_del_from_tree(root, prev);
	bng_re_xm_del_from_tree(root, next);

	prev->xi_num_ids += next->xi_num_ids;
	prev->xi_next = next->xi_next;
	if (next->xi_next)
		next->xi_next->xi_prev = prev;

	/* note we only consolidate in free or free pending trees */
	bng_re_xm_insert_by_free_range(root, prev);
	bng_re_xm_tree_info_del(next);
}

/**
 * bng_re_xm_free_node_matching_tag- optionally free a node if it matches
 *   a tag.  Handle repercussions of node free.
 *
 *	@param	xm - xid manager
 *	@param	tag - tag id to free
 *	@param	nd - node to (maybe) free
 *
 *	@return next node
 */
static struct xid_node_info *bng_re_xm_free_node_matching_tag(struct xid_manager *xm,
							      int tag,
							      struct xid_node_info *nd)
{
	struct xid_node_info *next;

	next = nd->xi_next;
	if (nd->xi_tag == tag && nd->xi_state == X_ALLOCED) {
		/* before we free anything- have to calculate the next. */
		if (next) {
			/* if the next node is not allocated,
			 * then it may be consolidated and freed. we need to
			 * go to the one after.
			 */
			if (xm->xm_avoid_reuse) {
				if (next->xi_state == X_FREE_PENDING)
					next = next->xi_next;
			}  else {
				if (next->xi_state == X_FREED)
					next = next->xi_next;
			}
		}
		bng_re_xm_trans_range_by_pointer(xm, nd);
	}
	return next;
}

/**
 * bng_re_xm_free_tag -  free all entries which match a tag
 *   We do this by finding the first allocated node in alloced tree;
 *   then walking the linked list of ranges to find matches.
 *
 *	@param	xm - xid manager
 *	@param	tag - tag id to free
 */
void bng_re_xm_free_tag(struct xid_manager *xm, int tag)
{
	struct xid_node_info *nd;
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);
	nd = rb_entry_safe(rb_first(&xm->xm_allocated_tree),
			   struct xid_node_info, node);
	while (nd)
		nd = bng_re_xm_free_node_matching_tag(xm, tag, nd);

	spin_unlock_irqrestore(&xm->xm_lock, flags);
}

static int bng_re_xm_get_largest_free_block(struct xid_manager *xm)
{
	struct xid_node_info *nd;
	int num_ids = 0;

	nd = rb_entry_safe(rb_last(&xm->xm_free_tree),
			   struct xid_node_info, node);
	if (nd)
		num_ids = nd->xi_num_ids;
	return num_ids;
}

/**
 * bng_re_xm_get_stats -  get the stats of this xid manager for external consumption
 *
 *	@param	xm - xid manager
 */
void bng_re_xm_get_stats(struct xid_manager *xm, struct xid_public_stats *stats)
{
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);

	memset(stats, 0, sizeof(*stats));

	stats->xp_alloc_op_ctr = xm->xm_stats.xs_alloc_op_ctr;
	stats->xp_alloc_count_ctr = xm->xm_stats.xs_alloc_count_ctr;
	stats->xp_alloc_err_ctr = xm->xm_stats.xs_alloc_err_ctr;
	stats->xp_alloc_err_active_limit_ctr = xm->xm_stats.xs_alloc_err_active_limit_ctr;
	stats->xp_free_op_ctr = xm->xm_stats.xs_free_op_ctr;
	stats->xp_free_count_ctr = xm->xm_stats.xs_free_count_ctr;
	stats->xp_free_err_ctr = xm->xm_stats.xs_free_err_ctr;
	stats->xp_starting_id_ge = xm->xm_starting_id;
	stats->xp_num_ids_ge = xm->xm_num_ids;
	stats->xp_largest_free_block_ge = bng_re_xm_get_largest_free_block(xm);
	stats->xp_current_alloc_ids = xm->xm_stats.xs_current_alloc_ids;
	stats->xp_current_pending_free_ids = xm->xm_stats.xs_current_pending_free_ids;
	stats->xp_current_free_ids = xm->xm_stats.xs_current_free_ids;
	stats->xp_max_alloc_ids = xm->xm_stats.xs_max_alloc_ids;
	stats->xp_max_active_ids = (u64)xm->xm_max_active_ids;
	stats->xp_curr_active_ids = (u64)xm->xm_curr_active_ids;
	stats->xp_free_decr_and_remove = xm->xm_stats.xs_free_decr_and_remove;
	stats->xp_free_decr_only = xm->xm_stats.xs_free_decr_only;
	stats->xp_free_remove_only = xm->xm_stats.xs_free_remove_only;
	stats->xp_current_pending_entries = (u64)(xm->xm_stats.xs_current_alloc_ids -
						  xm->xm_curr_active_ids);
	if (stats->xp_current_pending_entries > stats->xp_current_alloc_ids)
		stats->xp_current_pending_entries = 0;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
}

void bng_re_xm_curr_active_set(struct xid_manager *xm, int val)
{
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);
	xm->xm_curr_active_ids = val;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
}

void bng_re_xm_curr_active_inc(struct xid_manager *xm)
{
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);
	xm->xm_curr_active_ids++;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
}

void bng_re_xm_curr_active_dec(struct xid_manager *xm)
{
	unsigned long flags;

	spin_lock_irqsave(&xm->xm_lock, flags);
	xm->xm_curr_active_ids--;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
}

int bng_re_xm_curr_active_get(struct xid_manager *xm)
{
	unsigned long flags;
	int v;

	spin_lock_irqsave(&xm->xm_lock, flags);
	v = xm->xm_curr_active_ids;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
	return v;
}

int bng_re_xm_max_active_get(struct xid_manager *xm)
{
	unsigned long flags;
	int v;

	spin_lock_irqsave(&xm->xm_lock, flags);
	v = xm->xm_max_active_ids;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
	return v;
}

static void bng_re_xm_destroy_tree(struct rb_root *root)
{
	struct xid_node_info *kn;
	struct rb_node *n;

	while ((n = rb_first(root))) {
		kn = rb_entry(n, struct xid_node_info, node);
		rb_erase(n, root);
		bng_re_xm_tree_info_del(kn);
	}
}

void bng_re_xm_destroy(struct xid_manager *xm)
{
	unsigned long flags;

	if (!xm)
		return;
	spin_lock_irqsave(&xm->xm_lock, flags);
	bng_re_xm_destroy_tree(&xm->xm_free_tree);
	bng_re_xm_destroy_tree(&xm->xm_allocated_tree);
	bng_re_xm_destroy_tree(&xm->xm_pending_tree);
	xm->xm_head = NULL;
	spin_unlock_irqrestore(&xm->xm_lock, flags);
	kfree(xm);
}
