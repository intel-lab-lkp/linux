// SPDX-License-Identifier: GPL-2.0-or-later

#include "xarray-shared.h"
#include <linux/radix-tree.h>

struct xarray *xa_check_unlinked;
unsigned int xa_linked_frees;

/*
 * An RCU walker which starts after the grace period has begun can still
 * find a node which is reachable from xa_head, so count those.
 */
static void xa_check_call_rcu(struct rcu_head *head,
		void (*func)(struct rcu_head *head))
{
	struct xa_node *node = container_of(head, struct xa_node, rcu_head);
	struct xa_node *parent;

	while (xa_check_unlinked && (parent = node->parent) &&
	       parent->slots[node->offset] == xa_mk_node(node))
		node = parent;
	if (xa_check_unlinked && !node->parent &&
	    xa_check_unlinked->xa_head == xa_mk_node(node))
		xa_linked_frees++;
	trace_call_rcu(head, func);
}

#undef call_rcu
#define call_rcu(x, y) xa_check_call_rcu(x, y)

#include "../../../lib/xarray.c"
