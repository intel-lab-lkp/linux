// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA per-NUMA-node state: PISA page reservoir and background work.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cc_platform.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/pisa.h>
#include <linux/err.h>
#include <linux/gfp.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/nodemask.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/set_memory.h>
#include <linux/spinlock.h>
#include <linux/topology.h>
#include <linux/workqueue.h>

#include "pisa-priv.h"

/*
 * Per-NUMA-node reservoir of pre-allocated, pre-zeroed, and pre-decrypted
 * PISA pages (pisa.reservoir_max, default 16, 0 = disabled). Refilled and
 * trimmed by each node's work item on system_dfl_wq, which also scrubs
 * allocators on that node.
 */
unsigned int pisa_reservoir_max __read_mostly = 16;

/* Enabled in CoCo guests by pisa_node_init(): new PISA pages are decrypted for DMA. */
DEFINE_STATIC_KEY_FALSE(pisa_decrypt_key);
EXPORT_SYMBOL(pisa_decrypt_key);

/*
 * A confidential guest: PISA pages are decrypted for DMA. A bare-metal SME host
 * is not one. An arm64 Realm only reports CC_ATTR_MEM_ENCRYPT.
 */
static bool pisa_coco_guest(void)
{
	return cc_platform_has(CC_ATTR_GUEST_MEM_ENCRYPT) ||
	       (IS_ENABLED(CONFIG_ARM64) && cc_platform_has(CC_ATTR_MEM_ENCRYPT));
}

/* Memory encryption that PISA cannot handle: neither an SME host nor a guest it decrypts for. */
bool pisa_cc_unsupported(void)
{
	return cc_platform_has(CC_ATTR_MEM_ENCRYPT) &&
	       !cc_platform_has(CC_ATTR_HOST_MEM_ENCRYPT) && !pisa_coco_guest();
}

/* Per-NUMA-node PISA state (ring/TX/user allocators, reservoir). */
struct pisa_node pisa_nodes[MAX_NUMNODES] = {
	[0 ... MAX_NUMNODES - 1] = {
		.next_alloc = INITIAL_JIFFIES,
		.lock = __SPIN_LOCK_UNLOCKED(pisa_nodes.lock),
	},
};

/* Bit number in pisa_node.flags: background scrub requested on this node. */
#define PISA_NODE_SCRUB	0

static int pisa_reservoir_max_set(const char *val, const struct kernel_param *kp)
{
	/* CoCo guests: only the reservoir gives decrypted pages to atomic callers. */
	unsigned int min = pisa_coco_guest() ? 1 : 0;
	int ret = param_set_uint_minmax(val, kp, min, UINT_MAX);

	/* Schedule per-node workers to refill or trim once pisa_meta_init() has run. */
	if (pisa_enabled() && !ret)
		pisa_schedule_reservoir();
	return ret;
}

static const struct kernel_param_ops pisa_reservoir_max_ops = {
	.set = pisa_reservoir_max_set,
	.get = param_get_uint,
};
module_param_cb(reservoir_max, &pisa_reservoir_max_ops, &pisa_reservoir_max, 0644);

/* Apply GFP_NOFS/GFP_NOIO scope around internal GFP_KERNEL allocations. */
static unsigned int pisa_memalloc_save(gfp_t gfp)
{
	unsigned int flags = 0;

	if (!(gfp & __GFP_FS))
		flags |= PF_MEMALLOC_NOFS;
	if (!(gfp & __GFP_IO))
		flags |= PF_MEMALLOC_NOIO;
	return memalloc_flags_save(flags);
}

/* Return true if a new PISA page should be decrypted: CoCo guests, not bare-metal SME hosts. */
bool pisa_want_decrypt(void)
{
	return pisa_decrypt_enabled();
}

/* Decrypt and zero a new PISA page. Must be called from sleepable context. */
static int pisa_page_prepare(struct page *page, struct pisa_meta *meta)
{
	void *vaddr = page_address(page);
	int ret;

	ret = set_memory_decrypted((unsigned long)vaddr, 1 << PISA_ORDER);
	if (ret) {
		/* Leak partially shared page rather than returning it to the buddy allocator. */
		pr_warn_ratelimited("pisa: leaking PISA page that could not be decrypted\n");
		return ret;
	}
	/* Initialize cleartext cachelines after flipping encryption state. */
	memset(vaddr, 0, PISA_SIZE);
	pisa_meta_set_flags(meta, PISA_DECRYPTED);
	return 0;
}

/* Undo pisa_page_prepare(). */
static int pisa_page_unprepare(struct pisa_meta *meta)
{
	struct page *page;

	if (!(meta->flags & PISA_DECRYPTED))
		return 0;
	page = pisa_meta_to_page(meta);
	if (set_memory_encrypted((unsigned long)page_address(page), 1 << PISA_ORDER)) {
		pr_warn_ratelimited("pisa: leaking PISA page that could not be re-encrypted\n");
		return -EIO;
	}
	pisa_meta_clear_flags(meta, PISA_DECRYPTED);
	return 0;
}

/* Allocate a PISA page from the buddy allocator and initialize its metadata. */
static struct pisa_meta *__pisa_page_alloc(gfp_t gfp, int nid, bool can_block,
					   bool decrypt, bool *clean)
{
	struct pisa_meta *meta;
	unsigned int memflags;
	bool can_reclaim_fs;
	struct page *page;
	int err;

	gfp = current_gfp_context(gfp & gfp_allowed_mask);
	can_reclaim_fs = can_block && (gfp & (__GFP_FS | __GFP_IO)) == (__GFP_FS | __GFP_IO);
	if (unlikely(!pisa_enabled())) {
		if (!can_reclaim_fs || pisa_meta_init())
			return ERR_PTR(-EAGAIN);
	}

	/* Racy check against global ceiling across allocators and reservoirs. */
	if (atomic_long_read(&pisa_nr_pages) >= READ_ONCE(pisa_max_pages))
		return ERR_PTR(-ENOSPC);

	/*
	 * Long-lived active pages must be unmovable, lowmem, non-compound, and
	 * must not dip into emergency reserves or trigger OOM/warnings.
	 */
	gfp &= ~(__GFP_COMP | __GFP_HIGHMEM | __GFP_MOVABLE);
	if (decrypt)
		gfp &= ~__GFP_ZERO;
	gfp |= __GFP_NOWARN | __GFP_NOMEMALLOC | (can_block ? __GFP_RETRY_MAYFAIL : __GFP_NORETRY);

	if (can_block)
		memflags = pisa_memalloc_save(gfp);
	page = alloc_pages_node(nid, gfp, PISA_ORDER);
	if (!page) {
		if (can_block)
			memalloc_flags_restore(memflags);
		return ERR_PTR(-ENOMEM);
	}

	/* Bind this PISA frame to a compact metadata slot. */
	err = pisa_meta_ensure_pfn(page_to_pfn(page), can_block);
	if (unlikely(err)) {
		if (can_block)
			memalloc_flags_restore(memflags);
		__free_pages(page, PISA_ORDER);
		return ERR_PTR(err);
	}

	meta = pisa_meta_of_pfn(page_to_pfn(page));

	atomic_long_inc(&pisa_nr_pages);
	/* On decrypt failure the page is leaked and stays charged to budget. */
	if (decrypt && pisa_page_prepare(page, meta)) {
		pisa_slot_free(meta);
		if (can_block)
			memalloc_flags_restore(memflags);
		return ERR_PTR(-EIO);
	}
	if (can_block)
		memalloc_flags_restore(memflags);
	*clean = (gfp & __GFP_ZERO) || (meta->flags & PISA_DECRYPTED) ||
		 want_init_on_alloc(0) || want_init_on_free();

	return meta;
}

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

	/* Still shared with the host, or possibly still mapped by a device. */
	if (flags & (PISA_DECRYPTED | PISA_QUARANTINED))
		return;

	atomic_long_dec(&pisa_nr_pages);
	for (unsigned int i = 0; i < PISA_BLOCKS(order); i++) {
		struct page *block = page + (i << order);

		page_ref_unfreeze(block, 1);
		__free_pages(block, order);
	}
}

/*
 * Unmap a retired PISA page, clear PISA_ACTIVE, and queue RCU release.
 * Re-encrypting a decrypted page may sleep.
 */
void __pisa_release_page(struct pisa_meta *meta)
{
	if (!meta->pa) {
		struct page *page = pisa_meta_to_page(meta);

		/* Unbound (reservoir) page: leaked if re-encryption fails. */
		if (pisa_page_unprepare(meta)) {
			pisa_slot_free(meta);
			return;
		}
		pisa_slot_free(meta);
		__free_pages(page, PISA_ORDER);
		atomic_long_dec(&pisa_nr_pages);
		return;
	}

	/* Count it now: pisa_alloc_held_pages() must not see a retiring page as held. */
	atomic64_inc(&meta->pa->stats.page_free);

	/* Quarantined on unmap failure and leaked in pisa_release_page_rcu(). */
	pisa_unmap_all_domains(meta);

	/* Clear PISA_ACTIVE before the RCU grace period so new readers stop entering. */
	pisa_meta_clear_flags(meta, PISA_ACTIVE);
	if ((READ_ONCE(meta->flags) & (PISA_DECRYPTED | PISA_QUARANTINED)) == PISA_DECRYPTED) {
		synchronize_rcu();
		if (!(READ_ONCE(meta->flags) & PISA_QUARANTINED))
			pisa_page_unprepare(meta);
	}

	call_rcu(&meta->rcu, pisa_release_page_rcu);
}

/* Release @meta from any context: a decrypted page goes through the reclaim worker. */
void pisa_release_page(struct pisa_meta *meta)
{
	if (meta->flags & PISA_DECRYPTED) {
		llist_add(&meta->llnode, &pisa_free_list);
		pisa_schedule_reclaim();
	} else {
		__pisa_release_page(meta);
	}
}

/* Refill node @nid's reservoir up to pisa_reservoir_max pre-zeroed PISA pages. */
static void pisa_reservoir_refill_node(struct pisa_node *node, int nid)
{
	while (READ_ONCE(node->nr_pages) < READ_ONCE(pisa_reservoir_max)) {
		struct pisa_meta *meta;
		unsigned long flags;
		bool clean, added;

		meta = __pisa_page_alloc(GFP_KERNEL | __GFP_THISNODE, nid, true,
					 pisa_want_decrypt(), &clean);
		if (IS_ERR(meta)) {
			pisa_stat_inc(node->stats.refill_err);
			pisa_alloc_backoff(node, false);
			break;
		}

		/* Decrypted and init_on_alloc/init_on_free pages are already zeroed. */
		if (!clean)
			memset(page_address(pisa_meta_to_page(meta)), 0, PISA_SIZE);

		spin_lock_irqsave(&node->lock, flags);
		/* pisa_reservoir_max may have been lowered while allocating and zeroing. */
		added = node->nr_pages < READ_ONCE(pisa_reservoir_max);
		if (added) {
			list_add(&meta->list, &node->pages);
			WRITE_ONCE(node->nr_pages, node->nr_pages + 1);
			pisa_stat_inc(node->stats.refill);
		}
		spin_unlock_irqrestore(&node->lock, flags);
		if (!added) {
			__pisa_release_page(meta);
			break;
		}

		cond_resched();
	}
}

/* Release PISA pages in @node's reservoir above @max. */
static void pisa_reservoir_trim_node(struct pisa_node *node, unsigned int max)
{
	while (READ_ONCE(node->nr_pages) > max &&
	       READ_ONCE(node->nr_pages) > READ_ONCE(pisa_reservoir_max)) {
		struct pisa_meta *meta;
		unsigned long flags;

		spin_lock_irqsave(&node->lock, flags);
		meta = list_first_entry_or_null(&node->pages, struct pisa_meta, list);
		if (meta) {
			list_del_init(&meta->list);
			WRITE_ONCE(node->nr_pages, node->nr_pages - 1);
			pisa_stat_inc(node->stats.trim);
		}
		spin_unlock_irqrestore(&node->lock, flags);
		if (!meta)
			break;

		__pisa_release_page(meta);
		cond_resched();
	}
}

/* Schedule node @nid's work item to scrub allocators homed on @nid. */
void pisa_schedule_scrub(int nid)
{
	struct pisa_node *node;

	if (!READ_ONCE(pisa_scrub_max) && !READ_ONCE(pisa_scrub_migrate))
		return;

	node = &pisa_nodes[nid];
	set_bit(PISA_NODE_SCRUB, &node->flags);
	/* Pairs with the clearing of PENDING before the work runs. */
	smp_mb__after_atomic();
	if (!work_pending(&node->work))
		queue_work_node(nid, system_dfl_wq, &node->work);
}

void pisa_schedule_scrub_all(void)
{
	int nid;

	for_each_node_state(nid, N_MEMORY)
		pisa_schedule_scrub(nid);
}

/* Per-node worker: trim/refill the reservoir, then scrub allocators homed on @nid. */
static void pisa_node_work_fn(struct work_struct *work)
{
	struct pisa_node *node = container_of(work, struct pisa_node, work);
	int nid = node - pisa_nodes;

	pisa_reservoir_trim_node(node, READ_ONCE(pisa_reservoir_max));
	if (pisa_enabled() && READ_ONCE(pisa_reservoir_max))
		pisa_reservoir_refill_node(node, nid);

	if (test_and_clear_bit(PISA_NODE_SCRUB, &node->flags)) {
		bool more = pisa_scrub_node(nid);

		if (pisa_user_scrub_node(nid) || more)
			pisa_schedule_scrub(nid);
	}
}

/* Queue node @nid's work if its reservoir is below or above the target. */
static void pisa_schedule_reservoir_node(int nid)
{
	struct pisa_node *node = &pisa_nodes[nid];

	if (READ_ONCE(node->nr_pages) != READ_ONCE(pisa_reservoir_max) &&
	    !work_pending(&node->work))
		queue_work_node(nid, system_dfl_wq, &node->work);
}

void pisa_schedule_reservoir(void)
{
	int nid;

	for_each_node_state(nid, N_MEMORY)
		pisa_schedule_reservoir_node(nid);
}

/*
 * CoCo guests: atomic callers only get decrypted pages from the reservoirs, so
 * fill them before pisa_meta_init() returns instead of waiting for the workers.
 */
void pisa_reservoir_prime(void)
{
	int nid;

	if (!pisa_want_decrypt())
		return;
	for_each_node_state(nid, N_MEMORY)
		pisa_reservoir_refill_node(&pisa_nodes[nid], nid);
}

/* Pop one pre-prepared PISA page from node @nid's reservoir under @node->lock. */
static struct pisa_meta *pisa_reservoir_pop_node(int nid, unsigned int max, bool decrypt)
{
	struct pisa_node *node = &pisa_nodes[nid];
	struct pisa_meta *meta;
	unsigned long flags;
	bool refill = false;

	if (!READ_ONCE(node->nr_pages))
		return NULL;

	spin_lock_irqsave(&node->lock, flags);
	meta = list_first_entry_or_null(&node->pages, struct pisa_meta, list);
	if (meta && !!(meta->flags & PISA_DECRYPTED) == decrypt) {
		list_del_init(&meta->list);
		WRITE_ONCE(node->nr_pages, node->nr_pages - 1);
		pisa_stat_inc(node->stats.hit);
		refill = node->nr_pages <= max / 2;
	} else {
		meta = NULL;
	}
	spin_unlock_irqrestore(&node->lock, flags);

	if (refill)
		pisa_schedule_reservoir_node(nid);

	return meta;
}

/*
 * Pop a pre-prepared PISA page from @nid's reservoir (scheduling an async
 * refill when <= half full or empty), or allocate one inline on miss.
 */
struct pisa_meta *pisa_reservoir_pop(int nid, gfp_t gfp, bool decrypt, bool *clean)
{
	bool can_block = gfpflags_allow_blocking(gfp);
	unsigned int max = READ_ONCE(pisa_reservoir_max);
	struct pisa_meta *meta;

	if (max) {
		meta = pisa_reservoir_pop_node(nid, max, decrypt);
		if (meta) {
			*clean = true;
			return meta;
		}
		pisa_stat_atomic_inc(pisa_nodes[nid].stats.miss);
	}

	/* Back off briefly on GFP_ATOMIC if previous allocation on @nid failed. */
	if (!can_block && time_before(jiffies, READ_ONCE(pisa_nodes[nid].next_alloc)))
		return ERR_PTR(-EAGAIN);
	if (max)
		pisa_schedule_reservoir_node(nid);
	/* Page decryption may sleep; atomic callers must rely on the reservoir. */
	if (decrypt && !can_block)
		return ERR_PTR(-EAGAIN);

	meta = __pisa_page_alloc(gfp, nid, can_block, decrypt, clean);
	if (IS_ERR(meta))
		pisa_alloc_backoff(&pisa_nodes[nid], can_block);
	return meta;
}

/* Number of PISA pages held in all the reservoirs. */
unsigned long pisa_reservoir_count(void)
{
	unsigned long nr = 0;
	int nid;

	for_each_node_state(nid, N_MEMORY)
		nr += READ_ONCE(pisa_nodes[nid].nr_pages);
	return nr;
}

/* Detach up to @nr_to_scan base pages from reservoirs onto @release_list. */
unsigned long pisa_reservoir_shrink(struct list_head *release_list, unsigned long nr_to_scan)
{
	unsigned long freed = 0;
	int nid;

	for_each_node_state(nid, N_MEMORY) {
		struct pisa_node *node = &pisa_nodes[nid];

		if (!READ_ONCE(node->nr_pages))
			continue;
		freed += pisa_shrink_list(&node->lock, &node->pages, &node->nr_pages,
					  release_list, nr_to_scan - freed);
		if (freed >= nr_to_scan)
			break;
	}
	return freed;
}

void __init pisa_node_init(void)
{
	/*
	 * CoCo guests require decrypted pages and cannot decrypt in atomic
	 * context: those callers rely on the per-node reservoir, which
	 * pisa_reservoir_max_set() does not let a CoCo guest disable.
	 */
	if (pisa_coco_guest())
		static_branch_enable(&pisa_decrypt_key);

	for (int nid = 0; nid < MAX_NUMNODES; nid++) {
		spin_lock_init(&pisa_nodes[nid].lock);
		INIT_LIST_HEAD(&pisa_nodes[nid].pages);
		INIT_WORK(&pisa_nodes[nid].work, pisa_node_work_fn);
	}
}

/* Print the reservoir of each node that has seen any activity. */
void pisa_reservoir_show(struct seq_file *s)
{
	bool header = false;
	char pages[16];
	int nid;

	for_each_node_state(nid, N_MEMORY) {
		struct pisa_node *node = &pisa_nodes[nid];
		unsigned int nr = READ_ONCE(node->nr_pages);
		s64 refill = pisa_stat_read(node->stats.refill);
		s64 refill_err = pisa_stat_read(node->stats.refill_err);
		s64 miss = pisa_stat_atomic_read(node->stats.miss);
		char title[16];

		/* Pages served or trimmed were refilled first. */
		if (!nr && !refill && !refill_err && !miss)
			continue;
		if (!header) {
			snprintf(pages, sizeof(pages), "pages_%luM", PISA_SIZE >> 20);
			seq_puts(s, "reservoir\n");
			header = true;
		}
		snprintf(title, sizeof(title), "node_%d", nid);
		pisa_seq_kv(s, title, { pages, nr },
			    { "hit", pisa_stat_read(node->stats.hit) },
			    { "miss", miss });
		pisa_seq_kv(s, title, { "refill", refill },
			    { "refill_err", refill_err },
			    { "trim", pisa_stat_read(node->stats.trim) });
	}
}
