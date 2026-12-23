/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __NETNS_FLOW_TABLE_H
#define __NETNS_FLOW_TABLE_H

#include <linux/array_size.h>
#include <linux/cache.h>
#include <linux/types.h>

struct nf_flow_table_stat {
	unsigned int count_wq_add;
	unsigned int count_wq_del;
	unsigned int count_wq_stats;
};

struct netns_ft {
	struct nf_flow_table_stat __percpu *stat;

	/* Collisions only cause an extra source address check. */
	__cacheline_group_begin_aligned(src);
	atomic_t src_genid[32];
	__cacheline_group_end_aligned(src);
};

static inline atomic_t *nf_flow_src_genid(struct netns_ft *ft, unsigned int ifindex)
{
	return &ft->src_genid[ifindex % ARRAY_SIZE(ft->src_genid)];
}
#endif
