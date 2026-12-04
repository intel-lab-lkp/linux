/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 Broadcom */

#ifndef XID_ALLOCATOR_H
#define XID_ALLOCATOR_H

#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/slab.h>

typedef int (*rb_compare_fn_t)(void *, void *);

enum xid_range_state {
	X_FREED = 1,
	X_FREE_PENDING = 2,
	X_ALLOCED = 3
};

/*Info block for an XID range */
struct xid_node_info {
	struct rb_node node;
	int xi_starting_id;
	int xi_num_ids;
	enum xid_range_state xi_state;
	/*
	 * Note the linked list maintains the ranges in order
	 *	of id ; whether they are in allocated tree or free tree
	 */
	struct xid_node_info *xi_next;
	struct xid_node_info *xi_prev;
	int xi_tag;  /* tag can identify VFs or other distinctions */
};

/* stats for an xid manager */
struct xid_private_stats {
	u64  xs_alloc_op_ctr; /* how many alloc ops were done */
	u64  xs_alloc_count_ctr;   /* how many ids were alloced */
	u64  xs_alloc_err_ctr;	   /* how many errs during alloc */
	u64  xs_alloc_err_active_limit_ctr; /* alloc failures due to curr_active >= max_active */
	u64  xs_free_op_ctr;  /* how many free ops were done */
	u64  xs_free_count_ctr;	   /* how many ids were freed */
	u64  xs_free_err_ctr;	   /*  errs during free */
	u64  xs_current_alloc_ids;   /* current number of allocated IDs */
	u64  xs_current_pending_free_ids; /* current number of pending IDs */
	u64  xs_current_free_ids;    /* current number of free IDs */
	u64  xs_max_alloc_ids;       /* maximum number of allocated IDs reached */
	/* Deferred QP XID: free operations by semantics */
	u64  xs_free_decr_and_remove;
	u64  xs_free_decr_only;
	u64  xs_free_remove_only;
};

struct xid_public_stats {
	u64  xp_alloc_op_ctr; /* how many alloc ops were done */
	u64  xp_alloc_count_ctr;   /* how many ids were alloced */
	u64  xp_alloc_err_ctr;	   /* how many errs during alloc */
	u64  xp_alloc_err_active_limit_ctr; /* alloc errs due to curr_active >= max_active */
	u64  xp_free_op_ctr;  /* how many free ops were done */
	u64  xp_free_count_ctr;	   /* how many ids were freed */
	u64  xp_free_err_ctr;	   /*  errs during free */
	u64  xp_starting_id_ge;		   /* start id */
	u64  xp_num_ids_ge;		   /* num ids */
	u64  xp_largest_free_block_ge;	/* largest free block */
	u64  xp_current_alloc_ids;   /* current number of allocated IDs */
	u64  xp_current_pending_free_ids; /* current number of pending IDs */
	u64  xp_current_free_ids;    /* current number of free IDs */
	u64  xp_max_alloc_ids;       /* maximum number of allocated IDs reached */
	u64  xp_max_active_ids;      /* cap on active IDs */
	u64  xp_curr_active_ids;     /* current active IDs */
	u64  xp_free_decr_and_remove;
	u64  xp_free_decr_only;
	u64  xp_free_remove_only;
	u64  xp_current_pending_entries; /* current_alloc_ids - curr_active_ids */
};

struct xid_manager {
	struct rb_root xm_free_tree;
	struct rb_root xm_allocated_tree;
	struct rb_root xm_pending_tree;
	struct xid_private_stats  xm_stats;
	int xm_starting_id;
	int xm_num_ids;
	spinlock_t xm_lock; /* lock this instance of xm */
	struct xid_node_info *xm_head;
	bool xm_avoid_reuse;
	int xm_max_active_ids;
	int xm_curr_active_ids;
};

/* public api */
struct xid_manager *bng_re_xm_init(int start_id, int max_ids, int max_active_ids,
				   bool avoid_reuse);
int bng_re_xm_alloc_range(struct xid_manager *xm, int num_ids, int tag);
int bng_re_xm_free_range(struct xid_manager *xm, int id, bool decr_active);
void bng_re_xm_free_tag(struct xid_manager *xm, int tag);
void bng_re_xm_get_stats(struct xid_manager *xm, struct xid_public_stats *stats);
bool bng_re_xm_is_id_allocated(struct xid_manager *xm, int id);
void bng_re_xm_curr_active_set(struct xid_manager *xm, int val);
void bng_re_xm_curr_active_inc(struct xid_manager *xm);
void bng_re_xm_curr_active_dec(struct xid_manager *xm);
int bng_re_xm_curr_active_get(struct xid_manager *xm);
int bng_re_xm_max_active_get(struct xid_manager *xm);
void bng_re_xm_destroy(struct xid_manager *xm);
/* Special XID value for "decrement active count only" (no tree removal). */
#define BNG_RE_XID_DECR_ONLY (-1)
#endif
