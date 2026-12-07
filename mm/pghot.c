// SPDX-License-Identifier: GPL-2.0
/*
 * Maintains information about promotion-ready pages from slower tier
 * nodes and migrates them.
 *
 * Per-PFN migration information is stored for lower tier nodes in
 * mem_section.
 *
 * 4 bytes (u32) are used to store the migration-ready bit and the
 * target NID in the migration record.
 *
 * A kernel thread named kmigrated runs for each lower tier node. It
 * iterates over the node's PFNs and promotes pages marked
 * migration-ready to their target nodes.
 */
#include <linux/mm.h>
#include <linux/migrate.h>
#include <linux/memory.h>
#include <linux/memory-tiers.h>
#include <linux/memcontrol.h>
#include <linux/debugfs.h>
#include <linux/rcupdate.h>
#include <linux/memory_hotplug.h>
#include <linux/freezer.h>
#include <linux/pghot.h>

static unsigned int kmigrated_sleep_ms = KMIGRATED_SLEEP_MS_DEFAULT;
static unsigned int kmigrated_batch_nr = KMIGRATED_BATCH_NR_DEFAULT;

static bool kmigrated_started __ro_after_init;

static bool pghot_nid_valid(int nid)
{
	if (!numa_valid_node(nid) || !node_online(nid) ||
	    !node_is_toptier(nid))
		return false;

	return true;
}

/*
 * Mark the record ready for promotion to @nid. A record that already holds
 * the same value is left alone, so repeated requests don't write it.
 */
static void pghot_set_record(phi_t *phi, int nid)
{
	phi_t rec, old_rec;

	rec = (nid & PGHOT_NID_MASK) << PGHOT_NID_SHIFT;
	rec |= BIT(PGHOT_MIGRATE_READY);

	old_rec = READ_ONCE(*phi);
	do {
		if (old_rec == rec)
			return;
	} while (unlikely(!try_cmpxchg(phi, &old_rec, rec)));
}

/*
 * Consume the migration record by clearing the ready bit.
 */
static int pghot_claim_record(phi_t *phi, int *nid)
{
	phi_t old_rec = READ_ONCE(*phi), rec;

	do {
		if (!(old_rec & BIT(PGHOT_MIGRATE_READY)))
			return -EINVAL;
		rec = old_rec & ~BIT(PGHOT_MIGRATE_READY);
	} while (unlikely(!try_cmpxchg(phi, &old_rec, rec)));

	*nid = (old_rec >> PGHOT_NID_SHIFT) & PGHOT_NID_MASK;
	return 0;
}

/**
 * pghot_request_promotion() - Request pghot to asynchronously
 * promote a page from lower tier node to a top tier node.
 *
 * @pfn: PFN of the page
 * @nid: Target NID to where the page needs to be migrated
 *
 * Updates the migration ready bit and @nid in the migration record
 * associated with the @pfn. The pages marked for promotion in
 * this manner are later migrated by kmigrated kernel thread.
 *
 * Return: 0 on success and -EINVAL on failure. Failure is expected
 * in normal scenarios too (folio off the LRU, kmigrated not started,
 * no hot_map, PFN not on lower tier). Callers aren't expected to react
 * to this.
 */
int pghot_request_promotion(unsigned long pfn, int nid)
{
	struct pghot_hot_map *hot_map;
	struct mem_section *ms;
	struct folio *folio;
	pg_data_t *pgdat;
	struct page *page;
	unsigned long idx;
	int src_nid, ret;
	phi_t *phi;

	if (!kmigrated_started)
		return -EINVAL;

	if (!pghot_nid_valid(nid))
		return -EINVAL;

	/* Validate the PFN and reject the non-migratable pages right away. */
	page = pfn_to_online_page(pfn);
	if (!page || is_zone_device_page(page))
		return -EINVAL;

	/* Record request for pages on lower tiers only. */
	src_nid = page_to_nid(page);
	if (node_is_toptier(src_nid))
		return -EINVAL;

	folio = page_folio(page);
	if (!folio_try_get(folio))
		return -EINVAL;

	if (unlikely(page_folio(page) != folio)) {
		ret = -EINVAL;
		goto out;
	}

	if (!folio_test_lru(folio)) {
		ret = -EINVAL;
		goto out;
	}

	/* Get the record slot corresponding to the 1st PFN of the folio */
	pfn = folio_pfn(folio);
	ms = __pfn_to_section(pfn);

	rcu_read_lock();
	hot_map = ms ? rcu_dereference(ms->hot_map) : NULL;
	if (!hot_map) {
		rcu_read_unlock();
		ret = -EINVAL;
		goto out;
	}

	phi = &hot_map->phi[pfn % PAGES_PER_SECTION];
	pghot_set_record(phi, nid);

	idx = pghot_subsection_idx(pfn);
	if (!test_bit(idx, hot_map->hot_subsections))
		set_bit(idx, hot_map->hot_subsections);

	/*
	 * Order the record and sub-section bit before testing the section bit.
	 * Pairs with test_and_clear_bit() in kmigrated_do_work().
	 */
	smp_mb();
	if (!test_bit(PGHOT_SECTION_HOT_BIT, &hot_map->flags)) {
		set_bit(PGHOT_SECTION_HOT_BIT, &hot_map->flags);
		/*
		 * Order the section bit before the activate bit. Pairs with
		 * clear_bit() followed by test_and_clear_bit() in
		 * kmigrated_do_work().
		 */
		smp_mb__after_atomic();
		pgdat = page_pgdat(page);
		if (!test_bit(PGDAT_KMIGRATED_ACTIVATE, &pgdat->flags))
			set_bit(PGDAT_KMIGRATED_ACTIVATE, &pgdat->flags);
	}
	rcu_read_unlock();
	ret = 0;
out:
	folio_put(folio);
	return ret;
}

static int pghot_claim_promotion(unsigned long pfn, int *nid)
{
	struct pghot_hot_map *hot_map;
	struct mem_section *ms;
	phi_t *phi;
	int ret;

	ms = __pfn_to_section(pfn);

	rcu_read_lock();
	hot_map = ms ? rcu_dereference(ms->hot_map) : NULL;
	if (!hot_map) {
		rcu_read_unlock();
		return -EINVAL;
	}

	phi = &hot_map->phi[pfn % PAGES_PER_SECTION];
	ret = pghot_claim_record(phi, nid);
	rcu_read_unlock();

	return ret;
}

/**
 * struct kmigrated_batch - folios accumulated for one promotion batch
 * @folios: isolated folios awaiting promote_misplaced_memcg_folios().
 * @memcg:  batching key only, never dereferenced (see the folio_memcg() note
 *          in kmigrated_walk_pfns()).
 * @nid:    promotion target shared by every folio in @folios.
 * @nr:     number of folios in @folios.
 *
 * The batch is carried across every chunk of every section in one
 * kmigrated pass, so that it still fills up when each chunk holds only a
 * handful of ready folios. The folios sit isolated until the batch is
 * flushed, which is bounded by kmigrated_batch_nr or the end of the pass,
 * whichever comes first.
 */
struct kmigrated_batch {
	struct list_head folios;
	struct mem_cgroup *memcg;
	int nid;
	int nr;
};

static void kmigrated_batch_init(struct kmigrated_batch *batch)
{
	INIT_LIST_HEAD(&batch->folios);
	batch->memcg = NULL;
	batch->nid = NUMA_NO_NODE;
	batch->nr = 0;
}

static void kmigrated_batch_flush(struct kmigrated_batch *batch)
{
	if (list_empty(&batch->folios))
		return;

	promote_misplaced_memcg_folios(&batch->folios, batch->nid);
	batch->nr = 0;
}

/*
 * Walks the PFNs of a subsection, isolates and migrates them in batches.
 */
static void kmigrated_walk_pfns(unsigned long start_pfn, unsigned long end_pfn,
				int src_nid, struct kmigrated_batch *batch)
{
	struct folio *folio;
	struct page *page;
	unsigned long pfn;

	pfn = start_pfn;
	do {
		int nid = NUMA_NO_NODE, nr = 1;
		struct mem_cgroup *memcg;

		page = pfn_to_online_page(pfn);
		if (!page)
			goto out_next;

		folio = page_folio(page);
		if (!folio_try_get(folio))
			goto out_next;

		if (unlikely(page_folio(page) != folio)) {
			folio_put(folio);
			goto out_next;
		}

		/*
		 * Page may be a tail page (e.g. a prior single-page advance
		 * landed inside this folio, or a large folio spans the section
		 * start). Advance by the pages remaining to the folio's end so
		 * we neither overshoot into (and skip) the next folio nor
		 * rescan pages already covered.
		 */
		nr = folio_nr_pages(folio) - folio_page_idx(folio, page);
		if (folio_nid(folio) != src_nid) {
			folio_put(folio);
			goto out_next;
		}

		if (!folio_test_lru(folio)) {
			folio_put(folio);
			goto out_next;
		}

		if (pghot_claim_promotion(folio_pfn(folio), &nid)) {
			folio_put(folio);
			goto out_next;
		}

		if (!pghot_nid_valid(nid)) {
			folio_put(folio);
			goto out_next;
		}

		if (folio_nid(folio) == nid) {
			folio_put(folio);
			goto out_next;
		}

		if (migrate_misplaced_folio_prepare(folio, NULL, nid)) {
			folio_put(folio);
			goto out_next;
		}

		/*
		 * memcg is used only as a batching key here and is not
		 * dereferenced or passed on. promote_misplaced_memcg_folios()
		 * re-derives the memcg from the batch. The per-cgroup promotion
		 * stats are best-effort. The read is RCU-protected only to
		 * satisfy folio_memcg()'s contract.
		 */
		rcu_read_lock();
		memcg = folio_memcg(folio);
		rcu_read_unlock();
		if (batch->nid == NUMA_NO_NODE) {
			batch->nid = nid;
			batch->memcg = memcg;
		}

		/* If NID or memcg changed, flush the previous batch first */
		if (batch->nid != nid || batch->memcg != memcg) {
			kmigrated_batch_flush(batch);
			batch->nid = nid;
			batch->memcg = memcg;
			cond_resched();
		}

		list_add(&folio->lru, &batch->folios);
		folio_put(folio);

		if (++batch->nr >= READ_ONCE(kmigrated_batch_nr)) {
			kmigrated_batch_flush(batch);
			cond_resched();
		}
out_next:
		pfn += nr;
	} while (pfn < end_pfn);
}

/*
 * Claim the next hot sub-section at or after @idx and return it.
 * Return PGHOT_SUBSECTIONS if there is none.
 *
 * The bit is cleared before the walk so a re-mark during the walk is
 * not lost. The map is looked up under RCU on each call, since the
 * walk can sleep and a memory offline can free the map meanwhile.
 */
static unsigned long kmigrated_claim_subsection(struct mem_section *ms,
						unsigned long idx)
{
	struct pghot_hot_map *hot_map;

	guard(rcu)();

	hot_map = rcu_dereference(ms->hot_map);
	if (!hot_map)
		return PGHOT_SUBSECTIONS;

	idx = find_next_bit(hot_map->hot_subsections, PGHOT_SUBSECTIONS, idx);
	if (idx < PGHOT_SUBSECTIONS) {
		clear_bit(idx, hot_map->hot_subsections);
		/*
		 * Order the clear before the records are read. Pairs with the
		 * smp_mb() in pghot_request_promotion().
		 */
		smp_mb__after_atomic();
	}

	return idx;
}

static void kmigrated_do_work(pg_data_t *pgdat)
{
	unsigned long node_start, node_end, start_pfn, idx;
	struct pghot_hot_map *hot_map;
	struct kmigrated_batch batch;
	struct mem_section *ms;
	bool hot;

	kmigrated_batch_init(&batch);
	/*
	 * The fully ordered test_and_clear_bit() of each section bit below
	 * orders this clear before the section bits are read. Pairs with
	 * pghot_request_promotion().
	 */
	clear_bit(PGDAT_KMIGRATED_ACTIVATE, &pgdat->flags);
	if (node_is_toptier(pgdat->node_id))
		return;

	/*
	 * Don't take get_online_mems() here. offline_pages() holds
	 * mem_hotplug_lock for write and, when the node loses its last
	 * memory, calls kthread_stop() on this thread. Waiting for the lock
	 * here would deadlock with that. A stale span is fine, as offline
	 * sections are skipped below. Start and size update separately, so
	 * cap the end at the highest used section.
	 */
	node_start = READ_ONCE(pgdat->node_start_pfn);
	node_end = node_start + READ_ONCE(pgdat->node_spanned_pages);
	node_end = min(node_end,
		       section_nr_to_pfn(READ_ONCE(__highest_used_section_nr) + 1));
	node_start = SECTION_ALIGN_DOWN(node_start);

	for (start_pfn = node_start; start_pfn < node_end;
	     start_pfn += PAGES_PER_SECTION) {
		/*
		 * Yield per section, so a pass that migrates nothing does not
		 * hog the CPU.
		 */
		cond_resched();

		ms = __pfn_to_section(start_pfn);
		if (!online_section(ms) || !pfn_valid(start_pfn))
			continue;

		/* Node spans can interleave. */
		if (pfn_to_nid(start_pfn) != pgdat->node_id)
			continue;

		rcu_read_lock();
		hot_map = rcu_dereference(ms->hot_map);
		hot = hot_map &&
		      test_and_clear_bit(PGHOT_SECTION_HOT_BIT, &hot_map->flags);
		rcu_read_unlock();

		if (!hot)
			continue;

		for (idx = 0; idx < PGHOT_SUBSECTIONS; idx++) {
			unsigned long chunk_pfn;

			idx = kmigrated_claim_subsection(ms, idx);
			if (idx >= PGHOT_SUBSECTIONS)
				break;

			chunk_pfn = start_pfn + (idx << PGHOT_SUBSECTION_SHIFT);
			kmigrated_walk_pfns(chunk_pfn,
					    chunk_pfn + PGHOT_SUBSECTION_PAGES,
					    pgdat->node_id, &batch);
			cond_resched();
		}
	}
	kmigrated_batch_flush(&batch);
}

static inline bool kmigrated_work_requested(pg_data_t *pgdat)
{
	return test_bit(PGDAT_KMIGRATED_ACTIVATE, &pgdat->flags);
}

/*
 * Per-node kthread that iterates over its PFNs and migrates the
 * pages that have been marked for migration.
 */
static int kmigrated(void *p)
{
	pg_data_t *pgdat = p;

	set_freezable();

	while (!kthread_should_stop()) {
		long timeout = msecs_to_jiffies(READ_ONCE(kmigrated_sleep_ms));

		if (wait_event_freezable_timeout(pgdat->kmigrated_wait,
						 kmigrated_work_requested(pgdat) ||
						 kthread_should_stop(), timeout)) {
			if (!kthread_should_stop())
				kmigrated_do_work(pgdat);
		}
	}
	return 0;
}

static int kmigrated_run(int nid)
{
	pg_data_t *pgdat = NODE_DATA(nid);
	int ret;

	if (!pgdat->kmigrated) {
		pgdat->kmigrated = kthread_create_on_node(kmigrated, pgdat, nid,
							  "kmigrated%d", nid);
		if (IS_ERR(pgdat->kmigrated)) {
			ret = PTR_ERR(pgdat->kmigrated);
			pgdat->kmigrated = NULL;
			pr_err("Failed to start kmigrated%d, ret %d\n", nid, ret);
			return ret;
		}
		pr_info("pghot: Started kmigrated thread for node %d\n", nid);
	}
	wake_up_process(pgdat->kmigrated);
	return 0;
}

static void pghot_free_hot_map_rcu(struct rcu_head *rcu)
{
	struct pghot_hot_map *hot_map;

	hot_map = container_of(rcu, struct pghot_hot_map, rcu);
	kvfree(hot_map->phi);
	kfree(hot_map);
}

static void pghot_free_hot_map(struct mem_section *ms)
{
	struct pghot_hot_map *hot_map;

	hot_map = rcu_dereference_protected(ms->hot_map, 1);
	if (!hot_map)
		return;

	RCU_INIT_POINTER(ms->hot_map, NULL);
	call_rcu(&hot_map->rcu, pghot_free_hot_map_rcu);
}

static int pghot_alloc_hot_map(struct mem_section *ms, int nid)
{
	struct pghot_hot_map *hot_map;

	hot_map = kzalloc_node(sizeof(*hot_map), GFP_KERNEL, nid);
	if (!hot_map)
		return -ENOMEM;

	hot_map->phi = kvcalloc_node(PAGES_PER_SECTION, sizeof(*hot_map->phi),
				     GFP_KERNEL, nid);
	if (!hot_map->phi) {
		kfree(hot_map);
		return -ENOMEM;
	}

	rcu_assign_pointer(ms->hot_map, hot_map);
	return 0;
}

static void pghot_offline_sec_hotmap(unsigned long start_pfn,
				     unsigned long nr_pages)
{
	unsigned long start, end, pfn;
	struct mem_section *ms;

	start = SECTION_ALIGN_DOWN(start_pfn);
	end = SECTION_ALIGN_UP(start_pfn + nr_pages);

	for (pfn = start; pfn < end; pfn += PAGES_PER_SECTION) {
		ms = __pfn_to_section(pfn);
		if (!ms)
			continue;

		pghot_free_hot_map(ms);
	}
}

static int pghot_online_sec_hotmap(unsigned long start_pfn,
				   unsigned long nr_pages)
{
	int nid = pfn_to_nid(start_pfn);
	unsigned long start, end, pfn;
	struct mem_section *ms;
	int fail = 0;

	/*
	 * No section hot maps for toptier sections.
	 */
	if (node_is_toptier(nid))
		return 0;

	start = SECTION_ALIGN_DOWN(start_pfn);
	end = SECTION_ALIGN_UP(start_pfn + nr_pages);

	for (pfn = start; !fail && pfn < end; pfn += PAGES_PER_SECTION) {
		ms = __pfn_to_section(pfn);
		/*
		 * Normally no map exists yet. Skip one that does, so it is not
		 * leaked. The rollback below assumes the range is all-NULL,
		 * which the MEM_ONLINE catch-up also checks.
		 */
		if (!ms || rcu_access_pointer(ms->hot_map))
			continue;

		fail = pghot_alloc_hot_map(ms, nid);
	}

	if (!fail)
		return 0;

	/* rollback: free the sections allocated before the failure */
	end = pfn - PAGES_PER_SECTION;
	for (pfn = start; pfn < end; pfn += PAGES_PER_SECTION) {
		ms = __pfn_to_section(pfn);
		if (ms)
			pghot_free_hot_map(ms);
	}
	return -ENOMEM;
}

static int pghot_memhp_callback(struct notifier_block *self,
				unsigned long action, void *arg)
{
	struct memory_notify *mn = arg;
	int ret = 0;

	switch (action) {
	case MEM_GOING_ONLINE:
		ret = pghot_online_sec_hotmap(mn->start_pfn, mn->nr_pages);
		break;
	case MEM_ONLINE: {
		struct mem_section *ms;

		/*
		 * Until memtier is assigned, a memoryless node counts as
		 * toptier, so MEM_GOING_ONLINE skips the first block of a new
		 * lower-tier node. Catch up here, only on an all-NULL range.
		 * online_pages() ignores the return, so ENOMEM is best-effort.
		 */
		ms = __pfn_to_section(mn->start_pfn);
		if (ms && !rcu_access_pointer(ms->hot_map))
			ret = pghot_online_sec_hotmap(mn->start_pfn, mn->nr_pages);
		break;
	}
	case MEM_OFFLINE:
	case MEM_CANCEL_ONLINE:
		pghot_offline_sec_hotmap(mn->start_pfn, mn->nr_pages);
		break;
	}

	return notifier_from_errno(ret);
}

static struct notifier_block pghot_mem_notifier = {
	.notifier_call = pghot_memhp_callback,
	.priority = DEFAULT_CALLBACK_PRI,
};

static void pghot_destroy_hot_map(void)
{
	unsigned long pfn;
	pg_data_t *pgdat;
	int nid;

	/*
	 * Holding the hotplug lock blocks online and offline, so no callback
	 * runs and the spans stay fixed. Every hot_map lies in an N_MEMORY
	 * span. Spans can overlap, so a section may be visited twice;
	 * pghot_free_hot_map() tolerates NULL.
	 */
	get_online_mems();
	unregister_memory_notifier(&pghot_mem_notifier);
	for_each_node_state(nid, N_MEMORY) {
		pgdat = NODE_DATA(nid);
		for (pfn = SECTION_ALIGN_DOWN(pgdat->node_start_pfn);
		     pfn < pgdat_end_pfn(pgdat); pfn += PAGES_PER_SECTION) {
			struct mem_section *ms = __pfn_to_section(pfn);

			if (ms)
				pghot_free_hot_map(ms);
		}
	}
	put_online_mems();
}

static int pghot_setup_hot_map(void)
{
	unsigned long pfn;
	struct mem_section *ms;
	pg_data_t *pgdat;
	int nid, ret;

	/*
	 * Block online and offline so the walk cannot race a notifier
	 * callback.
	 */
	get_online_mems();
	ret = register_memory_notifier(&pghot_mem_notifier);
	if (ret) {
		put_online_mems();
		return ret;
	}

	for_each_node_state(nid, N_MEMORY) {
		if (node_is_toptier(nid))
			continue;

		pgdat = NODE_DATA(nid);
		for (pfn = SECTION_ALIGN_DOWN(pgdat->node_start_pfn);
		     pfn < pgdat_end_pfn(pgdat); pfn += PAGES_PER_SECTION) {
			ms = __pfn_to_section(pfn);

			/* Map only online sections, as the notifier does. */
			if (!online_section(ms) || !pfn_valid(pfn))
				continue;

			/* Node spans can interleave. */
			if (pfn_to_nid(pfn) != nid)
				continue;

			if (pghot_alloc_hot_map(ms, nid))
				goto out_free_hot_map;
		}
	}
	put_online_mems();
	return 0;

out_free_hot_map:
	put_online_mems();
	pghot_destroy_hot_map();
	return -ENOMEM;
}

static ssize_t pghot_kmigrated_sleep_ms_write(struct file *filp, const char __user *ubuf,
					      size_t cnt, loff_t *ppos)
{
	unsigned int val;
	int ret;

	ret = kstrtouint_from_user(ubuf, cnt, 0, &val);
	if (ret)
		return ret;
	if (val < KMIGRATED_SLEEP_MS_MIN  || val > KMIGRATED_SLEEP_MS_MAX)
		return -EINVAL;

	WRITE_ONCE(kmigrated_sleep_ms, val);
	*ppos += cnt;
	return cnt;
}

static ssize_t pghot_kmigrated_batch_nr_write(struct file *filp, const char __user *ubuf,
					      size_t cnt, loff_t *ppos)
{
	unsigned int val;
	int ret;

	ret = kstrtouint_from_user(ubuf, cnt, 0, &val);
	if (ret)
		return ret;
	if (val < KMIGRATED_BATCH_NR_MIN  || val > KMIGRATED_BATCH_NR_MAX)
		return -EINVAL;

	WRITE_ONCE(kmigrated_batch_nr, val);
	*ppos += cnt;
	return cnt;
}

#define PGHOT_SHOW(name)						\
static int pghot_##name##_show(struct seq_file *m, void *v)		\
{									\
	seq_printf(m, "%u\n", READ_ONCE(name));				\
	return 0;							\
}									\
static int pghot_##name##_open(struct inode *inode, struct file *filp)	\
{									\
	return single_open(filp, pghot_##name##_show, NULL);		\
}

PGHOT_SHOW(kmigrated_sleep_ms)
PGHOT_SHOW(kmigrated_batch_nr)

#define PGHOT_FOPS(name)						\
static const struct file_operations pghot_##name##_fops = {		\
	.open		= pghot_##name##_open,				\
	.read		= seq_read,					\
	.write		= pghot_##name##_write,				\
	.llseek		= seq_lseek,					\
	.release	= single_release,				\
}

PGHOT_FOPS(kmigrated_sleep_ms);
PGHOT_FOPS(kmigrated_batch_nr);

static void pghot_debug_init(void)
{
	struct dentry *dir = debugfs_create_dir("pghot", NULL);

	debugfs_create_file("kmigrated_sleep_ms", 0644, dir, NULL,
			    &pghot_kmigrated_sleep_ms_fops);
	debugfs_create_file("kmigrated_batch_nr", 0644, dir, NULL,
			    &pghot_kmigrated_batch_nr_fops);
}

static int pghot_node_cb(struct notifier_block *self, unsigned long action,
			 void *arg)
{
	struct node_notify *nn = arg;
	int nid = nn->nid;
	pg_data_t *pgdat;

	switch (action) {
	case NODE_ADDED_FIRST_MEMORY:
		if (!node_is_toptier(nid) && kmigrated_run(nid))
			pr_err("Failed to start kmigrated for Node %d\n", nid);
		break;
	case NODE_REMOVED_LAST_MEMORY:
		pgdat = NODE_DATA(nid);
		if (pgdat->kmigrated) {
			kthread_stop(pgdat->kmigrated);
			pgdat->kmigrated = NULL;
		}
		break;
	}
	return NOTIFY_OK;
}

static int __init pghot_init(void)
{
	pg_data_t *pgdat;
	int nid, ret;

	ret = pghot_setup_hot_map();
	if (ret)
		return ret;

	for_each_node_state(nid, N_MEMORY) {
		if (node_is_toptier(nid))
			continue;

		ret = kmigrated_run(nid);
		if (ret)
			goto out_stop_kthread;
	}

	ret = hotplug_node_notifier(pghot_node_cb, DEFAULT_CALLBACK_PRI);
	if (ret)
		goto out_stop_kthread;

	pghot_debug_init();
	kmigrated_started = true;
	return 0;

out_stop_kthread:
	for_each_node_state(nid, N_MEMORY) {
		pgdat = NODE_DATA(nid);
		if (pgdat->kmigrated) {
			kthread_stop(pgdat->kmigrated);
			pgdat->kmigrated = NULL;
		}
	}
	pghot_destroy_hot_map();
	return ret;
}

late_initcall_sync(pghot_init)
