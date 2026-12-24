/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Shared declarations between the core vmscan machinery in mm/vmscan.c and
 * the multi-gen LRU implementation in mm/lru_gen.c.
 */
#ifndef _MM_VMSCAN_H
#define _MM_VMSCAN_H

#include <linux/gfp_types.h>
#include <linux/mm_inline.h>
#include <linux/mm_types.h>
#include <linux/mmzone.h>
#include <linux/nodemask.h>
#include <linux/prefetch.h>
#include <linux/swap.h>
#include <linux/types.h>
#include <linux/vmstat.h>

struct scan_control {
	/* How many pages shrink_list() should reclaim */
	unsigned long nr_to_reclaim;

	/*
	 * Nodemask of nodes allowed by the caller. If NULL, all nodes
	 * are scanned.
	 */
	const nodemask_t *nodemask;

	/*
	 * The memory cgroup that hit its limit and as a result is the
	 * primary target of this reclaim invocation.
	 */
	struct mem_cgroup *target_mem_cgroup;

	/*
	 * Scan pressure balancing between anon and file LRUs
	 */
	unsigned long	anon_cost;
	unsigned long	file_cost;

	/* Swappiness value for proactive reclaim. Always use sc_swappiness()! */
	int *proactive_swappiness;

	/* Can active folios be deactivated as part of reclaim? */
#define DEACTIVATE_ANON 1
#define DEACTIVATE_FILE 2
	unsigned int may_deactivate:2;
	unsigned int force_deactivate:1;
	unsigned int skipped_deactivate:1;

	/* zone_reclaim_mode, boost reclaim */
	unsigned int may_writepage:1;

	/* zone_reclaim_mode */
	unsigned int may_unmap:1;

	/* zone_reclaim_mode, boost reclaim, cgroup restrictions */
	unsigned int may_swap:1;

	/* Not allow cache_trim_mode to be turned on as part of reclaim? */
	unsigned int no_cache_trim_mode:1;

	/* Has cache_trim_mode failed at least once? */
	unsigned int cache_trim_mode_failed:1;

	/* Proactive reclaim invoked by userspace */
	unsigned int proactive:1;

	/*
	 * Cgroup memory below memory.low is protected as long as we
	 * don't threaten to OOM. If any cgroup is reclaimed at
	 * reduced force or passed over entirely due to its memory.low
	 * setting (memcg_low_skipped), and nothing is reclaimed as a
	 * result, then go back for one more cycle that reclaims the protected
	 * memory (memcg_low_reclaim) to avert OOM.
	 */
	unsigned int memcg_low_reclaim:1;
	unsigned int memcg_low_skipped:1;

	/* Shared cgroup tree walk failed, rescan the whole tree */
	unsigned int memcg_full_walk:1;

	unsigned int hibernation_mode:1;

	/* One of the zones is ready for compaction */
	unsigned int compaction_ready:1;

	/* The allocation may not steal from other migratetypes' blocks */
	unsigned int nofragment:1;

	/* There is easily reclaimable cold cache in the current node */
	unsigned int cache_trim_mode:1;

	/* The file folios on the current node are dangerously low */
	unsigned int file_is_tiny:1;

	/* Always discard instead of demoting to lower tier memory */
	unsigned int no_demotion:1;

	/* Allocation order */
	s8 order;

	/* Scan (total_size >> priority) pages at once */
	s8 priority;

	/* The highest zone to isolate folios for reclaim from */
	s8 reclaim_idx;

	/* This context's GFP mask */
	gfp_t gfp_mask;

	/* Incremented by the number of inactive pages that were scanned */
	unsigned long nr_scanned;

	/* Number of pages freed so far during a call to shrink_zones() */
	unsigned long nr_reclaimed;

	struct {
		unsigned int dirty;
		unsigned int congested;
		unsigned int writeback;
		unsigned int immediate;
		unsigned int taken;
	} nr;

	/* for recording the reclaimed slab by now */
	struct reclaim_state reclaim_state;
};

int sc_swappiness(struct scan_control *sc, struct mem_cgroup *memcg);
bool root_reclaim(struct scan_control *sc);
void set_task_reclaim_state(struct task_struct *task,
			    struct reclaim_state *rs);
void flush_reclaim_state(struct scan_control *sc);
bool can_demote(int nid, struct scan_control *sc, struct mem_cgroup *memcg);
bool can_reclaim_anon_pages(struct mem_cgroup *memcg, int nid,
			    struct scan_control *sc);
int reclaimer_offset(struct scan_control *sc);
unsigned long apply_proportional_protection(struct mem_cgroup *memcg,
					    struct scan_control *sc,
					    unsigned long scan);
unsigned int shrink_folio_list(struct list_head *folio_list,
				struct pglist_data *pgdat,
				struct scan_control *sc,
				struct reclaim_stat *stat,
				bool ignore_references,
				struct mem_cgroup *memcg);
unsigned int move_folios_to_lru(struct list_head *list, unsigned long seq,
				bool do_rotate);
void handle_reclaim_writeback(unsigned long nr_taken,
			      struct pglist_data *pgdat,
			      struct scan_control *sc,
			      struct reclaim_stat *stat);

static inline bool is_exec_file_folio(const struct folio *folio,
		const vma_flags_t *vma_flags)
{
	return vma_flags_test(vma_flags, VMA_EXEC_BIT) && folio_is_file_lru(folio);
}

#ifdef ARCH_HAS_PREFETCHW
static inline void prefetchw_prev_lru_folio(struct folio *folio,
		struct list_head *base)
{
	if (folio->lru.prev != base) {
		struct folio *prev;

		prev = lru_to_folio(&folio->lru);
		prefetchw(&prev->flags);
	}
}

static inline void prefetchw_next_lru_folio(struct folio *folio,
		struct list_head *base)
{
	if (folio->lru.next != base) {
		struct folio *next;

		next = list_entry(folio->lru.next, struct folio, lru);
		prefetchw(&next->flags);
	}
}
#else
static inline void prefetchw_prev_lru_folio(struct folio *folio,
		struct list_head *base)
{
}

static inline void prefetchw_next_lru_folio(struct folio *folio,
		struct list_head *base)
{
}
#endif

#ifdef CONFIG_LRU_GEN
/* Number of pages of @type in generation @seq below @max_zone */
static inline unsigned long lruvec_gen_size(struct lru_gen_folio *lrugen,
					    int type, unsigned long seq,
					    int max_zone)
{
	int gen = lru_gen_from_seq(seq);
	unsigned long size = 0;

	for (int zone = 0; zone < max_zone; zone++)
		size += max(atomic_long_read(&lrugen->nr_pages[gen][type][zone]), 0L);

	return size;
}

void lru_gen_age_node(struct pglist_data *pgdat, struct scan_control *sc);
void lru_gen_shrink_lruvec(struct lruvec *lruvec, struct scan_control *sc);
void lru_gen_shrink_node(struct pglist_data *pgdat, struct scan_control *sc);
bool folio_inc_lru_refs_isolated(struct folio *folio,
				 const vma_flags_t *vma_flags);
#else
static inline void lru_gen_age_node(struct pglist_data *pgdat, struct scan_control *sc)
{
	BUILD_BUG();
}

static inline void lru_gen_shrink_lruvec(struct lruvec *lruvec, struct scan_control *sc)
{
	BUILD_BUG();
}

static inline void lru_gen_shrink_node(struct pglist_data *pgdat, struct scan_control *sc)
{
	BUILD_BUG();
}

static inline bool folio_inc_lru_refs_isolated(struct folio *folio,
					       const vma_flags_t *vma_flags)
{
	return false;
}
#endif /* CONFIG_LRU_GEN */

#endif /* _MM_VMSCAN_H */
