// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA per-NUMA-node state: PISA page reservoir and background work.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 */

#include <linux/atomic.h>
#include <linux/pisa.h>
#include <linux/mm.h>
#include <linux/nodemask.h>
#include <linux/rcupdate.h>

#include "pisa-priv.h"

/* Per-NUMA-node PISA state (ring/TX/user allocators, reservoir). */
struct pisa_node pisa_nodes[MAX_NUMNODES];

/*
 * Idle PISA page release proceeds in three stages:
 * 1. Detach onto lockless pisa_free_list and schedule pisa_reclaim_work.
 * 2. In process context (pisa_release_page()), unmap from all IOMMU domains,
 *    clear PISA_ACTIVE, and queue pisa_release_page_rcu() via call_rcu().
 * 3. After an RCU grace period, pisa_release_page_rcu() unfreezes all blocks
 *    and returns them to the buddy allocator.
 */

/* RCU callback: unfreeze and return a retired PISA page's blocks to the buddy allocator. */
static void pisa_release_page_rcu(struct rcu_head *head)
{
	/* Read @meta before freeing slot/blocks; both can be reused immediately. */
	struct pisa_meta *meta = container_of(head, struct pisa_meta, rcu);
	struct page *page = pisa_meta_to_page(meta);
	unsigned long flags = READ_ONCE(meta->flags);
	unsigned int order = meta->pa->order;

	WRITE_ONCE(meta->pa, NULL);

	/* The page has been unmapped from every domain by pisa_release_page() */
	pisa_slot_free(meta);

	/* Possibly still mapped by a device: leak it. */
	if (flags & PISA_QUARANTINED)
		return;

	for (unsigned int i = 0; i < PISA_BLOCKS(order); i++) {
		struct page *block = page + (i << order);

		page_ref_unfreeze(block, 1);
		__free_pages(block, order);
	}
}

/* Unmap a retired PISA page, clear PISA_ACTIVE, and queue RCU release. */
void pisa_release_page(struct pisa_meta *meta)
{
	/* pisa_unmap_all_domains(meta) will be called here once IOMMU mappings are added. */

	/* Clear PISA_ACTIVE before the RCU grace period so new readers stop entering. */
	pisa_meta_clear_flags(meta, PISA_ACTIVE);
	call_rcu(&meta->rcu, pisa_release_page_rcu);
}
