// SPDX-License-Identifier: GPL-2.0+
/* radix-tree helpers that are only shared with xarray */

struct rcu_head;

extern void radix_tree_node_rcu_free(struct rcu_head *head);
