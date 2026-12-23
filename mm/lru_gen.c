// SPDX-License-Identifier: GPL-2.0
/*
 * Multi-gen LRU (MGLRU) implementation.
 */

#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/module.h>
#include <linux/gfp.h>
#include <linux/kernel_stat.h>
#include <linux/swap.h>
#include <linux/pagemap.h>
#include <linux/init.h>
#include <linux/highmem.h>
#include <linux/vmpressure.h>
#include <linux/vmstat.h>
#include <linux/file.h>
#include <linux/writeback.h>
#include <linux/blk_plug.h>
#include <linux/buffer_head.h>
#include <linux/mm_inline.h>
#include <linux/backing-dev.h>
#include <linux/rmap.h>
#include <linux/topology.h>
#include <linux/cpu.h>
#include <linux/cpuset.h>
#include <linux/compaction.h>
#include <linux/notifier.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/freezer.h>
#include <linux/memcontrol.h>
#include <linux/migrate.h>
#include <linux/delayacct.h>
#include <linux/sysctl.h>
#include <linux/memory-tiers.h>
#include <linux/oom.h>
#include <linux/folio_batch.h>
#include <linux/prefetch.h>
#include <linux/printk.h>
#include <linux/dax.h>
#include <linux/psi.h>
#include <linux/pagewalk.h>
#include <linux/shmem_fs.h>
#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/khugepaged.h>
#include <linux/rculist_nulls.h>
#include <linux/random.h>
#include <linux/mmu_notifier.h>
#include <linux/parser.h>
#include <linux/swap_ops.h>

#include <asm/tlbflush.h>
#include <asm/div64.h>

#include <linux/swapops.h>
#include <linux/sched/sysctl.h>

#include "internal.h"
#include "memory-failure.h"
#include "page_alloc.h"
#include "swap.h"
#include "vmscan.h"
#include "trace_vmscan.h"

/******************************************************************************
 *                     Referenced count feedback
 ******************************************************************************/

/*
 * The folio_inc_lru_refs{_*} helpers below collect the referenced info
 * (hotness) from the page table walker, the rmap walk upon eviction, the
 * rmap look-around, and file descriptors (folio_mark_accessed).
 *
 * Each access adds one to the refs count, capped at LRU_REFS_MAX.  A
 * fresh folio's refs go from 0 to LRU_REFS_REFERENCED to
 * LRU_REFS_WORKINGSET, and so on.
 *
 * Mapped access (PT, LRU_REF_MAPPED) has a higher priority since the
 * accessed bit is sticky (it under-counts repeated accesses) and a fault
 * could be more costly than FD I/O. So, a page table access always
 * promotes a folio on an expiring gen by at least one gen. And starting
 * from the second access (refs == LRU_REFS_WORKINGSET), it moves the folio
 * to the newest gen. Executable file folios promote on their first access
 * to avoid I/O thrashing. The refs are increased at a normal pace though.
 *
 * File descriptor accesses (FD) are a precise access method. So, only
 * since the second access (refs == LRU_REFS_WORKINGSET), every access
 * will promote a folio if the folio is on an expiring gen (close to
 * min_seq). If the folio is not on an expiring gen, it will be promoted
 * when its refs exceed LRU_REFS_MAX; the newest gen just saturates.
 *
 * Promotion, regarding the source, always caps the refs at
 * LRU_REFS_PROTECTED, so folios in a newer gen start at or below the
 * protected tier, and folios with lower refs in a newer gen are logically
 * hotter than a folio in an older gen with higher refs.
 *
 * A folio with refs at or above LRU_REFS_WORKINGSET is considered a
 * workingset, and the tiers starting there engage PID protection.
 * PID-protected folios (folio_inc_gen) are capped at
 * LRU_REFS_WORKINGSET independently to make full use of tiering.
 */

/**
 * folio_inc_lru_refs - Update the folio's LRU refs and lazily promote it.
 * @folio: The folio being accessed.
 * @flags: The type of ref: FD access, or mapped access optionally with
 * executable access.
 *
 * Used by both cache access (flags == 0) and page table access (flags ==
 * LRU_REF_MAPPED, optionally with LRU_REF_EXEC).
 * Context: The caller must keep the folio alive by a reference or the page
 * table lock of a mapped folio.
 */
void folio_inc_lru_refs(struct folio *folio, unsigned int flags)
{
	int max_gen;
	unsigned int refs, old_refs;
	int file, old_gen, gen;
	unsigned long new_flags, old_flags, max_seq;
	long nr_pages = folio_nr_pages(folio);
	struct lru_gen_folio *lrugen;
	struct lruvec *lruvec = NULL;
	bool aged = false;

	/* The active threshold should be above workingset */
	BUILD_BUG_ON(LRU_REFS_ACTIVATED < LRU_REFS_WORKINGSET);
	BUILD_BUG_ON(LRU_REFS_WORKINGSET <= LRU_REFS_REFERENCED);

retry:
	old_flags = READ_ONCE(*folio_flags(folio, 0));
	do {
		new_flags = old_flags;
		old_gen = lru_get_gen_flags(old_flags);
		old_refs = lru_get_refs_flags(old_flags);
		refs = old_refs + 1;
		gen = old_gen;
		file = folio_flags_is_file_lru(&old_flags);
		if (old_gen < 0 || (!flags && !old_refs))
			goto out;
		if (!lruvec) {
			lruvec = folio_lruvec_live_get(folio);
			lrugen = &lruvec->lrugen;
		}
		/*
		 * Read the flags before max_seq, paired with the store of a
		 * gen, which samples max_seq first.
		 */
		smp_rmb();
		max_seq = READ_ONCE(lrugen->max_seq);
		max_gen = lru_gen_from_seq(max_seq);
		if (old_gen == max_gen)
			goto out;
		if (flags & (LRU_REF_MAPPED | LRU_REF_EXEC | LRU_REF_FORCE)) {
			if (lru_refs_is_workingset(refs) ||
			    flags & (LRU_REF_EXEC | LRU_REF_FORCE))
				gen = max_gen;
			/* First access only defers eviction of an old generation */
			else if (lru_gen_is_old(lruvec, file, old_gen))
				gen = (old_gen + 1) % MAX_NR_GENS;
			refs = min(refs, LRU_REFS_PROTECTED);
		} else if (refs > LRU_REFS_MAX) {
			/* LRU refs counting overflow, bump the gen */
			gen = (old_gen + 1) % MAX_NR_GENS;
			refs = LRU_REFS_PROTECTED;
		} else if (lru_refs_is_workingset(refs) &&
			   lru_gen_is_old(lruvec, file, old_gen)) {
			/* Defer eviction of just accessed workingset */
			gen = (old_gen + 1) % MAX_NR_GENS;
			refs = min(refs, LRU_REFS_PROTECTED);
		}
out:
		refs = min(refs, LRU_REFS_MAX);
		lru_set_refs_flags(&new_flags, refs);
		if (gen != old_gen)
			lru_set_gen_flags(&new_flags, gen);
		if (new_flags == old_flags)
			break;
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));

	if (gen != old_gen) {
		/*
		 * Gen-index reuse can fool cmpxchg(). Retry locklessly, accepting
		 * an extra reference to avoid folio_activate() latency.
		 */
		if (unlikely(READ_ONCE(lrugen->max_seq) != max_seq)) {
			flags = LRU_REF_FORCE;
			aged = true;
		}
		lru_gen_update_size(lruvec, file, folio, old_gen, gen);
	}

	if (lru_refs_is_active(old_refs) != lru_refs_is_active(refs) && gen >= 0) {
		enum lru_list lru = file * LRU_INACTIVE_FILE;
		enum zone_type zone = folio_zonenum(folio);

		__update_lru_size_lockless(lruvec,
					   lru + lru_refs_is_active(old_refs),
					   zone, -nr_pages);
		__update_lru_size_lockless(lruvec,
					   lru + lru_refs_is_active(refs),
					   zone, nr_pages);
	}
	if (aged) {
		aged = false;
		goto retry;
	}
	if (lruvec)
		folio_lruvec_live_put(lruvec);
}

/**
 * folio_reset_lru_refs - Reset the LRU refs of a folio.
 * @folio: The folio.
 *
 * Reset the refs count, or just PG_referenced for the classical LRU, and
 * keep the active and inactive sizes in sync.
 *
 * Context: The caller must keep the folio alive by a reference or the page
 * table lock of a mapped folio.
 * Return: true if the folio is on a gen list that is not the oldest one, so
 * the caller may also want to demote it.
 */
bool folio_reset_lru_refs(struct folio *folio)
{
	unsigned int refs;
	int type, gen;
	unsigned long seq, new_flags, old_flags;
	long nr_pages = folio_nr_pages(folio);
	struct lruvec *lruvec;
	bool reset = false;

	old_flags = READ_ONCE(*folio_flags(folio, 0));
	do {
		new_flags = old_flags;
		refs = lru_get_refs_flags(old_flags);
		type = folio_flags_is_file_lru(&old_flags);
		gen = lru_get_gen_flags(old_flags);
		if (!refs)
			break;
		/* For the classical LRU, and the lru_gen_switching() window */
		if (gen < 0 && !lru_gen_enabled())
			new_flags &= ~BIT(PG_referenced);
		else
			lru_set_refs_flags(&new_flags, 0);
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));

	if (gen >= 0) {
		lruvec = folio_lruvec_live_get(folio);

		/* If the folio is on list, caller might also want to demote it */
		seq = READ_ONCE(lruvec->lrugen.min_seq[type]);
		reset = (gen != lru_gen_from_seq(seq));
		if (lru_refs_is_active(refs)) {
			enum zone_type zone = folio_zonenum(folio);
			enum lru_list lru = type * LRU_INACTIVE_FILE;

			__update_lru_size_lockless(lruvec, lru + LRU_ACTIVE,
						   zone, -nr_pages);
			__update_lru_size_lockless(lruvec, lru, zone, nr_pages);
		}

		folio_lruvec_live_put(lruvec);
	}

	return reset;
}

/**
 * folio_inc_lru_refs_walk - Update the folio's LRU refs and lazily promote it.
 * @folio: The folio.
 * @lruvec: The lruvec the folio belongs to.
 * @vma_flags: The flags of the VMA being walked.
 * @new_gen: The gen the folio is moved to; may be unchanged.
 * @old_refs: Returns the refs count before this access.
 * @new_refs: Returns the refs count after this access.
 * @type: Returns the folio's type: file or anon.
 *
 * Similar to folio_inc_lru_refs(), but for the page table walker and the
 * look-around. The LRU size accounting is batched by the caller for
 * better performance.
 *
 * Return: The old generation, or -1 if the folio is off the LRU list.
 */
static int folio_inc_lru_refs_walk(struct folio *folio, struct lruvec *lruvec,
				   const vma_flags_t *vma_flags, int *new_gen,
				   int *old_refs, int *new_refs, int *type)
{
	unsigned long new_flags, old_flags = READ_ONCE(*folio_flags(folio, 0));
	unsigned int refs;
	int old_gen, max_gen;
	unsigned long max_seq;

	do {
		max_seq = READ_ONCE(lruvec->lrugen.max_seq);
		max_gen = lru_gen_from_seq(max_seq);
		old_gen = lru_get_gen_flags(old_flags);
		refs = lru_get_refs_flags(old_flags) + 1;
		*type = folio_flags_is_file_lru(&old_flags);
		new_flags = old_flags;

		if (old_gen >= 0 && old_gen != max_gen) {
			*new_refs = min(refs, LRU_REFS_PROTECTED);
			/* Promote second page table access or executable */
			if (lru_refs_is_workingset(refs) || is_exec_file_folio(folio, vma_flags))
				*new_gen = max_gen;
			/* First access only defers eviction of an old generation */
			else if (lru_gen_is_old(lruvec, *type, old_gen))
				*new_gen = (old_gen + 1) % MAX_NR_GENS;
			else
				*new_gen = old_gen;
			lru_set_gen_flags(&new_flags, *new_gen);
			lru_set_refs_flags(&new_flags, *new_refs);
		} else {
			*new_gen = old_gen;
			*new_refs = min(refs, LRU_REFS_MAX);
			lru_set_refs_flags(&new_flags, *new_refs);
		}
		if (new_flags == old_flags)
			break;
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));

	*old_refs = lru_get_refs_flags(old_flags);

	return old_gen;
}

/**
 * folio_inc_lru_refs_isolated - Update the folio's LRU refs
 * @folio: The folio.
 * @vma_flags: The flags of all the VMAs that referenced the folio.
 *
 * Similar to folio_inc_lru_refs(), but the folio is isolated.  Only used
 * on mapped folios upon the final eviction RMAP walk. Since the folio is
 * isolated, folio promotion needs to be done by the caller.
 *
 * Return: true if the caller should activate the folio, false to put it
 * back in an older gen and wait for a second chance.
 */
bool folio_inc_lru_refs_isolated(struct folio *folio, const vma_flags_t *vma_flags)
{
	unsigned long new_flags, old_flags = READ_ONCE(*folio_flags(folio, 0));
	unsigned int refs;

	do {
		new_flags = old_flags;
		refs = lru_get_refs_flags(old_flags) + 1;
		lru_set_refs_flags(&new_flags, min(refs, LRU_REFS_PROTECTED));
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));
	/* Promote second page table access or executable */
	return lru_refs_is_workingset(refs) || is_exec_file_folio(folio, vma_flags);
}

DEFINE_STATIC_KEY_FALSE(lru_switch);
#ifdef CONFIG_LRU_GEN_ENABLED
DEFINE_STATIC_KEY_ARRAY_TRUE(lru_gen_caps, NR_LRU_GEN_CAPS);
#define get_cap(cap)	static_branch_likely(&lru_gen_caps[cap])
#else
DEFINE_STATIC_KEY_ARRAY_FALSE(lru_gen_caps, NR_LRU_GEN_CAPS);
#define get_cap(cap)	static_branch_unlikely(&lru_gen_caps[cap])
#endif

static bool should_walk_mmu(void)
{
	return arch_has_hw_pte_young() && get_cap(LRU_GEN_MM_WALK);
}

static bool should_clear_pmd_young(void)
{
	return arch_has_hw_nonleaf_pmd_young() && get_cap(LRU_GEN_NONLEAF_YOUNG);
}

/******************************************************************************
 *                          shorthand helpers
 ******************************************************************************/

#define DEFINE_MAX_SEQ(lruvec)						\
	unsigned long max_seq = READ_ONCE((lruvec)->lrugen.max_seq)

#define DEFINE_MIN_SEQ(lruvec)						\
	unsigned long min_seq[ANON_AND_FILE] = {			\
		READ_ONCE((lruvec)->lrugen.min_seq[LRU_GEN_ANON]),	\
		READ_ONCE((lruvec)->lrugen.min_seq[LRU_GEN_FILE]),	\
	}

/* Get the min/max evictable type based on swappiness */
#define min_type(swappiness) (!(swappiness))
#define max_type(swappiness) ((swappiness) < SWAPPINESS_ANON_ONLY)

#define evictable_min_seq(min_seq, swappiness)				\
	min((min_seq)[min_type(swappiness)], (min_seq)[max_type(swappiness)])

#define for_each_gen_type_zone(gen, type, zone)				\
	for ((gen) = 0; (gen) < MAX_NR_GENS; (gen)++)			\
		for ((type) = 0; (type) < ANON_AND_FILE; (type)++)	\
			for ((zone) = 0; (zone) < MAX_NR_ZONES; (zone)++)

#define for_each_evictable_type(type, swappiness)			\
	for ((type) = min_type(swappiness); (type) <= max_type(swappiness); (type)++)

#define get_memcg_gen(seq)	((seq) % MEMCG_NR_GENS)
#define get_memcg_bin(bin)	((bin) % MEMCG_NR_BINS)

#define AGING_PRIORITY	(DEF_PRIORITY / 2)

static int get_swappiness(struct lruvec *lruvec, struct scan_control *sc)
{
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);
	int swappiness = sc_swappiness(sc, memcg);

	if (swappiness == SWAPPINESS_ANON_ONLY)
		return swappiness;

	if (!sc->may_swap)
		return 0;

	if (!can_demote(pgdat->node_id, sc, memcg) &&
	    mem_cgroup_get_nr_swap_pages(memcg) < MIN_LRU_BATCH)
		return 0;

	return swappiness;
}

static int get_nr_gens(struct lruvec *lruvec, int type)
{
	return lruvec->lrugen.max_seq - lruvec->lrugen.min_seq[type] + 1;
}

static bool __maybe_unused seq_is_valid(struct lruvec *lruvec)
{
	int type;

	for (type = 0; type < ANON_AND_FILE; type++) {
		int n = get_nr_gens(lruvec, type);

		if (n < MIN_NR_GENS || n > MAX_NR_GENS)
			return false;
	}

	return true;
}

/******************************************************************************
 *                          Bloom filters
 ******************************************************************************/

/*
 * Bloom filters with m=1<<15, k=2 and the false positive rates of ~1/5 when
 * n=10,000 and ~1/2 when n=20,000, where, conventionally, m is the number of
 * bits in a bitmap, k is the number of hash functions and n is the number of
 * inserted items.
 *
 * Page table walkers use one of the two filters to reduce their search space.
 * To get rid of non-leaf entries that no longer have enough leaf entries, the
 * aging uses the double-buffering technique to flip to the other filter each
 * time it produces a new generation. For non-leaf entries that have enough
 * leaf entries, the aging carries them over to the next generation in
 * walk_pmd_range(); the eviction also report them when walking the rmap
 * in lru_gen_look_around().
 *
 * For future optimizations:
 * 1. It's not necessary to keep both filters all the time. The spare one can be
 *    freed after the RCU grace period and reallocated if needed again.
 * 2. And when reallocating, it's worth scaling its size according to the number
 *    of inserted entries in the other filter, to reduce the memory overhead on
 *    small systems and false positives on large systems.
 * 3. Jenkins' hash function is an alternative to Knuth's.
 */
#define BLOOM_FILTER_SHIFT	15

static inline int filter_gen_from_seq(unsigned long seq)
{
	return seq % NR_BLOOM_FILTERS;
}

static void get_item_key(void *item, int *key)
{
	u32 hash = hash_ptr(item, BLOOM_FILTER_SHIFT * 2);

	BUILD_BUG_ON(BLOOM_FILTER_SHIFT * 2 > BITS_PER_TYPE(u32));

	key[0] = hash & (BIT(BLOOM_FILTER_SHIFT) - 1);
	key[1] = hash >> BLOOM_FILTER_SHIFT;
}

static bool test_bloom_filter(struct lru_gen_mm_state *mm_state, unsigned long seq,
			      void *item)
{
	int key[2];
	unsigned long *filter;
	int gen = filter_gen_from_seq(seq);

	filter = READ_ONCE(mm_state->filters[gen]);
	if (!filter)
		return true;

	get_item_key(item, key);

	return test_bit(key[0], filter) && test_bit(key[1], filter);
}

static void update_bloom_filter(struct lru_gen_mm_state *mm_state, unsigned long seq,
				void *item)
{
	int key[2];
	unsigned long *filter;
	int gen = filter_gen_from_seq(seq);

	filter = READ_ONCE(mm_state->filters[gen]);
	if (!filter)
		return;

	get_item_key(item, key);

	if (!test_bit(key[0], filter))
		set_bit(key[0], filter);
	if (!test_bit(key[1], filter))
		set_bit(key[1], filter);
}

static void reset_bloom_filter(struct lru_gen_mm_state *mm_state, unsigned long seq)
{
	unsigned long *filter;
	int gen = filter_gen_from_seq(seq);

	filter = mm_state->filters[gen];
	if (filter) {
		bitmap_clear(filter, 0, BIT(BLOOM_FILTER_SHIFT));
		return;
	}

	filter = bitmap_zalloc(BIT(BLOOM_FILTER_SHIFT),
			       __GFP_HIGH | __GFP_NOMEMALLOC | __GFP_NOWARN);
	WRITE_ONCE(mm_state->filters[gen], filter);
}

/******************************************************************************
 *                          mm_struct list
 ******************************************************************************/

#ifdef CONFIG_LRU_GEN_WALKS_MMU

static struct lru_gen_mm_list *get_mm_list(struct mem_cgroup *memcg)
{
	static struct lru_gen_mm_list mm_list = {
		.fifo = LIST_HEAD_INIT(mm_list.fifo),
		.lock = __SPIN_LOCK_UNLOCKED(mm_list.lock),
	};

#ifdef CONFIG_MEMCG
	if (memcg)
		return &memcg->mm_list;
#endif
	VM_WARN_ON_ONCE(!mem_cgroup_disabled());

	return &mm_list;
}

static struct lru_gen_mm_state *get_mm_state(struct lruvec *lruvec)
{
	return &lruvec->mm_state;
}

static struct mm_struct *get_next_mm(struct lru_gen_mm_walk *walk)
{
	int key;
	struct mm_struct *mm;
	struct pglist_data *pgdat = lruvec_pgdat(walk->lruvec);
	struct lru_gen_mm_state *mm_state = get_mm_state(walk->lruvec);

	mm = list_entry(mm_state->head, struct mm_struct, lru_gen.list);
	key = pgdat->node_id % BITS_PER_TYPE(mm->lru_gen.bitmap);

	if (!walk->force_scan && !test_bit(key, &mm->lru_gen.bitmap))
		return NULL;

	clear_bit(key, &mm->lru_gen.bitmap);
	mmgrab(mm);

	return mm;
}

void lru_gen_add_mm(struct mm_struct *mm)
{
	int nid;
	struct mem_cgroup *memcg = get_mem_cgroup_from_mm(mm);
	struct lru_gen_mm_list *mm_list = get_mm_list(memcg);

	VM_WARN_ON_ONCE(!list_empty(&mm->lru_gen.list));
#ifdef CONFIG_MEMCG
	VM_WARN_ON_ONCE(mm->lru_gen.memcg);
	mm->lru_gen.memcg = memcg;
#endif
	spin_lock(&mm_list->lock);

	for_each_node_state(nid, N_MEMORY) {
		struct lruvec *lruvec = mem_cgroup_lruvec(memcg, NODE_DATA(nid));
		struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

		/* the first addition since the last iteration */
		if (mm_state->tail == &mm_list->fifo)
			mm_state->tail = &mm->lru_gen.list;
	}

	list_add_tail(&mm->lru_gen.list, &mm_list->fifo);

	spin_unlock(&mm_list->lock);
}

void lru_gen_del_mm(struct mm_struct *mm)
{
	int nid;
	struct lru_gen_mm_list *mm_list;
	struct mem_cgroup *memcg = NULL;

	if (list_empty(&mm->lru_gen.list))
		return;

#ifdef CONFIG_MEMCG
	memcg = mm->lru_gen.memcg;
#endif
	mm_list = get_mm_list(memcg);

	spin_lock(&mm_list->lock);

	for_each_node(nid) {
		struct lruvec *lruvec = mem_cgroup_lruvec(memcg, NODE_DATA(nid));
		struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

		/* where the current iteration continues after */
		if (mm_state->head == &mm->lru_gen.list)
			mm_state->head = mm_state->head->prev;

		/* where the last iteration ended before */
		if (mm_state->tail == &mm->lru_gen.list)
			mm_state->tail = mm_state->tail->next;
	}

	list_del_init(&mm->lru_gen.list);

	spin_unlock(&mm_list->lock);

#ifdef CONFIG_MEMCG
	mem_cgroup_put(mm->lru_gen.memcg);
	mm->lru_gen.memcg = NULL;
#endif
}

#ifdef CONFIG_MEMCG
void lru_gen_migrate_mm(struct mm_struct *mm)
{
	struct mem_cgroup *memcg;
	struct task_struct *task = rcu_dereference_protected(mm->owner, true);

	VM_WARN_ON_ONCE(task->mm != mm);
	lockdep_assert_held(&task->alloc_lock);

	/* for mm_update_next_owner() */
	if (mem_cgroup_disabled())
		return;

	/* migration can happen before addition */
	if (!mm->lru_gen.memcg)
		return;

	rcu_read_lock();
	memcg = mem_cgroup_from_task(task);
	rcu_read_unlock();
	if (memcg == mm->lru_gen.memcg)
		return;

	VM_WARN_ON_ONCE(list_empty(&mm->lru_gen.list));

	lru_gen_del_mm(mm);
	lru_gen_add_mm(mm);
}
#endif

#else /* !CONFIG_LRU_GEN_WALKS_MMU */

static struct lru_gen_mm_list *get_mm_list(struct mem_cgroup *memcg)
{
	return NULL;
}

static struct lru_gen_mm_state *get_mm_state(struct lruvec *lruvec)
{
	return NULL;
}

static struct mm_struct *get_next_mm(struct lru_gen_mm_walk *walk)
{
	return NULL;
}

#endif

static void reset_mm_stats(struct lru_gen_mm_walk *walk, bool last)
{
	int i;
	int hist;
	struct lruvec *lruvec = walk->lruvec;
	struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

	lockdep_assert_held(&get_mm_list(lruvec_memcg(lruvec))->lock);

	hist = lru_hist_from_seq(walk->seq);

	for (i = 0; i < NR_MM_STATS; i++) {
		WRITE_ONCE(mm_state->stats[hist][i],
			   mm_state->stats[hist][i] + walk->mm_stats[i]);
		walk->mm_stats[i] = 0;
	}

	if (NR_HIST_GENS > 1 && last) {
		hist = lru_hist_from_seq(walk->seq + 1);

		for (i = 0; i < NR_MM_STATS; i++)
			WRITE_ONCE(mm_state->stats[hist][i], 0);
	}
}

static bool iterate_mm_list(struct lru_gen_mm_walk *walk, struct mm_struct **iter)
{
	bool first = false;
	bool last = false;
	struct mm_struct *mm = NULL;
	struct lruvec *lruvec = walk->lruvec;
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	struct lru_gen_mm_list *mm_list = get_mm_list(memcg);
	struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

	/*
	 * mm_state->seq is incremented after each iteration of mm_list. There
	 * are three interesting cases for this page table walker:
	 * 1. It tries to start a new iteration with a stale max_seq: there is
	 *    nothing left to do.
	 * 2. It started the next iteration: it needs to reset the Bloom filter
	 *    so that a fresh set of PTE tables can be recorded.
	 * 3. It ended the current iteration: it needs to reset the mm stats
	 *    counters and tell its caller to increment max_seq.
	 */
	spin_lock(&mm_list->lock);

	VM_WARN_ON_ONCE(mm_state->seq + 1 < walk->seq);

	if (walk->seq <= mm_state->seq)
		goto done;

	if (!mm_state->head)
		mm_state->head = &mm_list->fifo;

	if (mm_state->head == &mm_list->fifo)
		first = true;

	do {
		mm_state->head = mm_state->head->next;
		if (mm_state->head == &mm_list->fifo) {
			WRITE_ONCE(mm_state->seq, mm_state->seq + 1);
			last = true;
			break;
		}

		/* force scan for those added after the last iteration */
		if (!mm_state->tail || mm_state->tail == mm_state->head) {
			mm_state->tail = mm_state->head->next;
			walk->force_scan = true;
		}
	} while (!(mm = get_next_mm(walk)));
done:
	if (*iter || last)
		reset_mm_stats(walk, last);

	spin_unlock(&mm_list->lock);

	if (mm && first)
		reset_bloom_filter(mm_state, walk->seq + 1);

	if (*iter)
		mmdrop(*iter);

	*iter = mm;

	return last;
}

static bool iterate_mm_list_nowalk(struct lruvec *lruvec, unsigned long seq)
{
	bool success = false;
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	struct lru_gen_mm_list *mm_list = get_mm_list(memcg);
	struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

	spin_lock(&mm_list->lock);

	VM_WARN_ON_ONCE(mm_state->seq + 1 < seq);

	if (seq > mm_state->seq) {
		mm_state->head = NULL;
		mm_state->tail = NULL;
		WRITE_ONCE(mm_state->seq, mm_state->seq + 1);
		success = true;
	}

	spin_unlock(&mm_list->lock);

	return success;
}

/******************************************************************************
 *                          PID controller
 ******************************************************************************/

/*
 * A feedback loop based on Proportional-Integral-Derivative (PID) controller.
 *
 * The P term is refaulted/(evicted+protected) from a tier in the generation
 * currently being evicted; the I term is the exponential moving average of the
 * P term over the generations previously evicted, using the smoothing factor
 * 1/2; the D term isn't supported.
 *
 * To select a tier to protect, the setpoint (SP) is the cumulative tiers below
 * it and the process variable (PV) is the tier itself. Anon/file scan budgets
 * are handled separately by lru_gen_balance_scan().
 *
 * The error is the difference between the SP and the PV; the correction is to
 * turn off protection when SP>PV or turn on protection when SP<PV.
 *
 * For future optimizations:
 * 1. The D term may discount the other two terms over time so that long-lived
 *    generations can resist stale information.
 */
struct ctrl_pos {
	unsigned long refaulted;
	unsigned long total;
	int gain;
};

/*
 * __noipa works around gcc-16 warning for uninitialized use of pos->refaulted
 */
static void __noipa read_ctrl_pos(struct lruvec *lruvec, int type, int tier_min,
				  int tier_max, int gain, struct ctrl_pos *pos)
{
	int i;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	int hist = lru_hist_from_seq(lrugen->min_seq[type]);

	pos->gain = gain;
	pos->refaulted = pos->total = 0;

	for (i = tier_min; i <= tier_max; i++) {
		pos->refaulted += lrugen->avg_refaulted[type][i] +
				  atomic_long_read(&lrugen->refaulted[hist][type][i]);
		pos->total += lrugen->avg_total[type][i] +
			      lrugen->protected[hist][type][i] +
			      atomic_long_read(&lrugen->evicted[hist][type][i]);
	}
}

static void reset_ctrl_pos(struct lruvec *lruvec, int type, bool carryover)
{
	int hist, tier;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	bool clear = carryover ? NR_HIST_GENS == 1 : NR_HIST_GENS > 1;
	unsigned long seq = carryover ? lrugen->min_seq[type] : lrugen->max_seq + 1;

	lockdep_assert_held(&lruvec->lru_lock);

	if (!carryover && !clear)
		return;

	hist = lru_hist_from_seq(seq);

	for (tier = 0; tier < MAX_NR_TIERS; tier++) {
		if (carryover) {
			unsigned long sum;

			sum = lrugen->avg_refaulted[type][tier] +
			      atomic_long_read(&lrugen->refaulted[hist][type][tier]);
			WRITE_ONCE(lrugen->avg_refaulted[type][tier], sum / 2);

			sum = lrugen->avg_total[type][tier] +
			      lrugen->protected[hist][type][tier] +
			      atomic_long_read(&lrugen->evicted[hist][type][tier]);
			WRITE_ONCE(lrugen->avg_total[type][tier], sum / 2);
		}

		if (clear) {
			atomic_long_set(&lrugen->refaulted[hist][type][tier], 0);
			atomic_long_set(&lrugen->evicted[hist][type][tier], 0);
			WRITE_ONCE(lrugen->protected[hist][type][tier], 0);
		}
	}
}

static bool positive_ctrl_err(struct ctrl_pos *sp, struct ctrl_pos *pv)
{
	/*
	 * Return true if the PV has a limited number of refaults or a lower
	 * refaulted/total than the SP.
	 */
	return pv->refaulted < MIN_LRU_BATCH ||
	       pv->refaulted * (sp->total + MIN_LRU_BATCH) * sp->gain <=
	       (sp->refaulted + 1) * pv->total * pv->gain;
}

/******************************************************************************
 *                          the aging
 ******************************************************************************/

static int __folio_inc_gen(struct lruvec *lruvec, struct folio *folio,
			   int old_gen, bool *increased)
{
	unsigned long new_flags, old_flags = READ_ONCE(*folio_flags(folio, 0));
	unsigned int refs, old_refs;
	int file, new_gen;

	do {
		new_gen = lru_get_gen_flags(old_flags);

		/* folio_inc_lru_refs() has promoted this page? */
		if (new_gen >= 0 && new_gen != old_gen) {
			if (increased)
				*increased = false;
			return new_gen;
		}

		new_flags = old_flags;
		new_gen = (old_gen + 1) % MAX_NR_GENS;
		old_refs = lru_get_refs_flags(old_flags);
		file = folio_flags_is_file_lru(&old_flags);
		refs = min(old_refs, LRU_REFS_WORKINGSET);
		lru_set_gen_flags(&new_flags, new_gen);
		lru_set_refs_flags(&new_flags, refs);
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));

	/* Refs capped below PROTECTED: demote if previously active. */
	if (lru_refs_is_active(old_refs) != lru_refs_is_active(refs)) {
		enum lru_list lru = file * LRU_INACTIVE_FILE;
		int nr_pages = folio_nr_pages(folio);

		__update_lru_size(lruvec, lru + lru_refs_is_active(old_refs),
				  folio_zonenum(folio), -nr_pages);
		__update_lru_size(lruvec, lru + lru_refs_is_active(refs),
				  folio_zonenum(folio), nr_pages);
	}

	if (increased)
		*increased = true;
	return new_gen;
}

/* protect pages selected by the tier PID controller */
static int folio_inc_gen(struct lruvec *lruvec, struct folio *folio, int old_gen)
{
	int type = folio_is_file_lru(folio);
	int new_gen;
	bool gen_increased;

	new_gen = __folio_inc_gen(lruvec, folio, old_gen, &gen_increased);
	if (gen_increased)
		lru_gen_update_size(lruvec, type, folio, old_gen, new_gen);

	return new_gen;
}

static void update_batch_size(struct lru_gen_mm_walk *walk, struct folio *folio,
			      int old_gen, int new_gen, int old_refs, int new_refs, int type)
{
	int zone = folio_zonenum(folio);
	int delta = folio_nr_pages(folio);

	/* gen counter update */
	if (old_gen != new_gen) {
		VM_WARN_ON_ONCE(old_gen >= MAX_NR_GENS);
		VM_WARN_ON_ONCE(new_gen >= MAX_NR_GENS);
		walk->batched++;
		walk->nr_pages[old_gen][type][zone] -= delta;
		walk->nr_pages[new_gen][type][zone] += delta;
	}

	/* active/inactive counter update */
	if (lru_refs_is_active(old_refs) != lru_refs_is_active(new_refs)) {
		walk->nr_activated[type][zone] +=
			lru_refs_is_active(new_refs) ? delta : -delta;
		walk->batched++;
	}
}

static void reset_batch_size(struct lru_gen_mm_walk *walk)
{
	int gen, type, zone;
	struct lruvec *lruvec = lruvec_live_lock_irq(walk->lruvec);
	struct lru_gen_folio *lrugen = &lruvec->lrugen;

	walk->batched = 0;

	for_each_gen_type_zone(gen, type, zone) {
		int delta = walk->nr_pages[gen][type][zone];

		if (!delta)
			continue;

		walk->nr_pages[gen][type][zone] = 0;
		atomic_long_add(delta, &lrugen->nr_pages[gen][type][zone]);
	}

	/* apply batched active/inactive updates */
	for (type = 0; type < ANON_AND_FILE; type++) {
		for (zone = 0; zone < MAX_NR_ZONES; zone++) {
			enum lru_list lru = type * LRU_INACTIVE_FILE;
			int delta = walk->nr_activated[type][zone];

			if (delta) {
				__update_lru_size(lruvec, lru + LRU_ACTIVE,
						  zone, delta);
				__update_lru_size(lruvec, lru, zone, -delta);
				walk->nr_activated[type][zone] = 0;
			}
		}
	}

	lruvec_unlock_irq(lruvec);
}

static int should_skip_vma(unsigned long start, unsigned long end, struct mm_walk *args)
{
	struct address_space *mapping;
	struct vm_area_struct *vma = args->vma;
	struct lru_gen_mm_walk *walk = args->private;

	if (!vma_is_accessible(vma))
		return true;

	if (vma_is_hugetlb(vma))
		return true;

	if (!vma_has_recency(vma))
		return true;

	if (vma_test(vma, VMA_LOCKED_BIT) || !vma_is_mm_backed(vma))
		return true;

	if (vma == get_gate_vma(vma->vm_mm))
		return true;

	if (vma_is_anonymous(vma))
		return !walk->swappiness;

	if (WARN_ON_ONCE(!vma->vm_file || !vma->vm_file->f_mapping))
		return true;

	mapping = vma->vm_file->f_mapping;
	if (mapping_unevictable(mapping))
		return true;

	if (shmem_mapping(mapping))
		return !walk->swappiness;

	if (walk->swappiness > MAX_SWAPPINESS)
		return true;

	/* to exclude special mappings like dax, etc. */
	return !mapping->a_ops->read_folio;
}

/*
 * Some userspace memory allocators map many single-page VMAs. Instead of
 * returning back to the PGD table for each of such VMAs, finish an entire PMD
 * table to reduce zigzags and improve cache performance.
 */
static bool get_next_vma(unsigned long mask, unsigned long size, struct mm_walk *args,
			 unsigned long *vm_start, unsigned long *vm_end)
{
	unsigned long start = round_up(*vm_end, size);
	unsigned long end = (start | ~mask) + 1;
	VMA_ITERATOR(vmi, args->mm, start);

	VM_WARN_ON_ONCE(mask & size);
	VM_WARN_ON_ONCE((start & mask) != (*vm_start & mask));

	for_each_vma(vmi, args->vma) {
		if (end && end <= args->vma->vm_start)
			return false;

		if (should_skip_vma(args->vma->vm_start, args->vma->vm_end, args))
			continue;

		*vm_start = max(start, args->vma->vm_start);
		*vm_end = min(end - 1, args->vma->vm_end - 1) + 1;

		return true;
	}

	return false;
}

static unsigned long get_pte_pfn(pte_t pte, struct vm_area_struct *vma, unsigned long addr,
				 struct pglist_data *pgdat)
{
	unsigned long pfn = pte_pfn(pte);

	VM_WARN_ON_ONCE(addr < vma->vm_start || addr >= vma->vm_end);

	if (!pte_present(pte) || is_zero_pfn(pfn))
		return -1;

	if (WARN_ON_ONCE(pte_special(pte)))
		return -1;

	if (!pte_young(pte) && !mm_has_notifiers(vma->vm_mm))
		return -1;

	if (WARN_ON_ONCE(!pfn_valid(pfn)))
		return -1;

	if (pfn < pgdat->node_start_pfn || pfn >= pgdat_end_pfn(pgdat))
		return -1;

	return pfn;
}

static unsigned long get_pmd_pfn(pmd_t pmd, struct vm_area_struct *vma, unsigned long addr,
				 struct pglist_data *pgdat)
{
	unsigned long pfn = pmd_pfn(pmd);

	VM_WARN_ON_ONCE(addr < vma->vm_start || addr >= vma->vm_end);

	if (!pmd_present(pmd) || is_huge_zero_pmd(pmd))
		return -1;

	if (!pmd_young(pmd) && !mm_has_notifiers(vma->vm_mm))
		return -1;

	if (WARN_ON_ONCE(!pfn_valid(pfn)))
		return -1;

	if (pfn < pgdat->node_start_pfn || pfn >= pgdat_end_pfn(pgdat))
		return -1;

	return pfn;
}

static struct folio *get_pfn_folio(unsigned long pfn, struct mem_cgroup *memcg,
				   struct pglist_data *pgdat)
{
	struct folio *folio = pfn_folio(pfn);

	if (folio_lru_gen(folio) < 0)
		return NULL;

	if (folio_nid(folio) != pgdat->node_id)
		return NULL;

	rcu_read_lock();
	if (folio_memcg(folio) != memcg)
		folio = NULL;
	rcu_read_unlock();

	return folio;
}

static bool suitable_to_scan(int total, int young)
{
	int n = clamp_t(int, cache_line_size() / sizeof(pte_t), 2, 8);

	/* suitable if the average number of young PTEs per cacheline is >=1 */
	return young * n >= total;
}

static void walk_update_folio(struct lru_gen_mm_walk *walk, struct vm_area_struct *vma,
		struct lruvec *lruvec, struct folio *folio, bool dirty)
{
	int new_gen, old_gen, old_refs, new_refs, type;
	unsigned int flags = LRU_REF_MAPPED;

	if (!folio)
		return;

	if (dirty && !folio_test_dirty(folio) &&
	    !(folio_test_anon(folio) && folio_test_swapbacked(folio) &&
	      !folio_test_swapcache(folio)))
		folio_mark_dirty(folio);

	if (walk) {
		old_gen = folio_inc_lru_refs_walk(folio, lruvec, &vma->flags,
						  &new_gen, &old_refs, &new_refs, &type);
		if (old_gen >= 0)
			update_batch_size(walk, folio, old_gen, new_gen,
					  old_refs, new_refs, type);
	} else {
		if (is_exec_file_folio(folio, &vma->flags))
			flags |= LRU_REF_EXEC;
		folio_inc_lru_refs(folio, flags);
	}
}

static bool walk_pte_range(pmd_t *pmd, unsigned long start, unsigned long end,
			   struct mm_walk *args)
{
	int i;
	bool dirty;
	pte_t *pte;
	spinlock_t *ptl;
	unsigned long addr;
	int total = 0;
	int young = 0;
	struct folio *last = NULL;
	struct lru_gen_mm_walk *walk = args->private;
	struct mem_cgroup *memcg = lruvec_memcg(walk->lruvec);
	struct pglist_data *pgdat = lruvec_pgdat(walk->lruvec);
	unsigned int nr;
	pmd_t pmdval;

	pte = pte_offset_map_rw_nolock(args->mm, pmd, start & PMD_MASK, &pmdval, &ptl);
	if (!pte)
		return false;

	if (!spin_trylock(ptl)) {
		pte_unmap(pte);
		return true;
	}

	if (unlikely(!pmd_same(pmdval, pmdp_get_lockless(pmd)))) {
		pte_unmap_unlock(pte, ptl);
		return false;
	}

	lazy_mmu_mode_enable();
restart:
	for (i = pte_index(start), addr = start; addr != end; i += nr, addr += nr * PAGE_SIZE) {
		unsigned long pfn;
		struct folio *folio;
		pte_t *cur_pte = pte + i;
		pte_t ptent = ptep_get(cur_pte);

		nr = 1;
		total++;
		walk->mm_stats[MM_LEAF_TOTAL]++;

		pfn = get_pte_pfn(ptent, args->vma, addr, pgdat);
		if (pfn == -1)
			continue;

		folio = get_pfn_folio(pfn, memcg, pgdat);
		if (!folio)
			continue;

		if (folio_test_large(folio)) {
			const unsigned int max_nr = (end - addr) >> PAGE_SHIFT;

			nr = folio_pte_batch_flags(folio, NULL, cur_pte, &ptent,
						   max_nr, FPB_MERGE_YOUNG_DIRTY);
			total += nr - 1;
			walk->mm_stats[MM_LEAF_TOTAL] += nr - 1;
		}

		if (!test_and_clear_young_ptes_notify(args->vma, addr, cur_pte, nr))
			continue;

		if (last != folio) {
			walk_update_folio(walk, args->vma, walk->lruvec, last, dirty);

			last = folio;
			dirty = false;
		}

		if (pte_dirty(ptent))
			dirty = true;

		young += nr;
		walk->mm_stats[MM_LEAF_YOUNG] += nr;
	}

	walk_update_folio(walk, args->vma, walk->lruvec, last, dirty);
	last = NULL;

	if (i < PTRS_PER_PTE && get_next_vma(PMD_MASK, PAGE_SIZE, args, &start, &end))
		goto restart;

	lazy_mmu_mode_disable();
	pte_unmap_unlock(pte, ptl);

	return suitable_to_scan(total, young);
}

static void walk_pmd_range_locked(pud_t *pud, unsigned long addr, struct vm_area_struct *vma,
				  struct mm_walk *args, unsigned long *bitmap, unsigned long *first)
{
	int i;
	bool dirty;
	pmd_t *pmd;
	spinlock_t *ptl;
	struct folio *last = NULL;
	struct lru_gen_mm_walk *walk = args->private;
	struct mem_cgroup *memcg = lruvec_memcg(walk->lruvec);
	struct pglist_data *pgdat = lruvec_pgdat(walk->lruvec);

	VM_WARN_ON_ONCE(pud_leaf(*pud));

	/* try to batch at most 1+MIN_LRU_BATCH+1 entries */
	if (*first == -1) {
		*first = addr;
		bitmap_zero(bitmap, MIN_LRU_BATCH);
		return;
	}

	i = addr == -1 ? 0 : pmd_index(addr) - pmd_index(*first);
	if (i && i <= MIN_LRU_BATCH) {
		__set_bit(i - 1, bitmap);
		return;
	}

	pmd = pmd_offset(pud, *first);

	ptl = pmd_lockptr(args->mm, pmd);
	if (!spin_trylock(ptl))
		goto done;

	lazy_mmu_mode_enable();

	do {
		unsigned long pfn;
		struct folio *folio;

		/* don't round down the first address */
		addr = i ? (*first & PMD_MASK) + i * PMD_SIZE : *first;

		if (!pmd_present(pmd[i]))
			goto next;

		if (!pmd_trans_huge(pmd[i])) {
			if (!walk->force_scan && should_clear_pmd_young() &&
			    !mm_has_notifiers(args->mm))
				pmdp_test_and_clear_young(vma, addr, pmd + i);
			goto next;
		}

		pfn = get_pmd_pfn(pmd[i], vma, addr, pgdat);
		if (pfn == -1)
			goto next;

		folio = get_pfn_folio(pfn, memcg, pgdat);
		if (!folio)
			goto next;

		if (!pmdp_test_and_clear_young_notify(vma, addr, pmd + i))
			goto next;

		if (last != folio) {
			walk_update_folio(walk, vma, walk->lruvec, last, dirty);

			last = folio;
			dirty = false;
		}

		if (pmd_dirty(pmd[i]))
			dirty = true;

		walk->mm_stats[MM_LEAF_YOUNG]++;
next:
		i = i > MIN_LRU_BATCH ? 0 : find_next_bit(bitmap, MIN_LRU_BATCH, i) + 1;
	} while (i <= MIN_LRU_BATCH);

	walk_update_folio(walk, vma, walk->lruvec, last, dirty);

	lazy_mmu_mode_disable();
	spin_unlock(ptl);
done:
	*first = -1;
}

static void walk_pmd_range(pud_t *pud, unsigned long start, unsigned long end,
			   struct mm_walk *args)
{
	int i;
	pmd_t *pmd;
	unsigned long next;
	unsigned long addr;
	struct vm_area_struct *vma;
	DECLARE_BITMAP(bitmap, MIN_LRU_BATCH);
	unsigned long first = -1;
	struct lru_gen_mm_walk *walk = args->private;
	struct lru_gen_mm_state *mm_state = get_mm_state(walk->lruvec);

	VM_WARN_ON_ONCE(pud_leaf(*pud));

	/*
	 * Finish an entire PMD in two passes: the first only reaches to PTE
	 * tables to avoid taking the PMD lock; the second, if necessary, takes
	 * the PMD lock to clear the accessed bit in PMD entries.
	 */
	pmd = pmd_offset(pud, start & PUD_MASK);
restart:
	/* walk_pte_range() may call get_next_vma() */
	vma = args->vma;
	for (i = pmd_index(start), addr = start; addr != end; i++, addr = next) {
		pmd_t val = pmdp_get_lockless(pmd + i);

		next = pmd_addr_end(addr, end);

		if (!pmd_present(val) || is_huge_zero_pmd(val)) {
			walk->mm_stats[MM_LEAF_TOTAL]++;
			continue;
		}

		if (pmd_trans_huge(val)) {
			struct pglist_data *pgdat = lruvec_pgdat(walk->lruvec);
			unsigned long pfn = get_pmd_pfn(val, vma, addr, pgdat);

			walk->mm_stats[MM_LEAF_TOTAL]++;

			if (pfn != -1)
				walk_pmd_range_locked(pud, addr, vma, args, bitmap, &first);
			continue;
		}

		if (!walk->force_scan && should_clear_pmd_young() &&
		    !mm_has_notifiers(args->mm)) {
			if (!pmd_young(val))
				continue;

			walk_pmd_range_locked(pud, addr, vma, args, bitmap, &first);
		}

		if (!walk->force_scan && !test_bloom_filter(mm_state, walk->seq, pmd + i))
			continue;

		walk->mm_stats[MM_NONLEAF_FOUND]++;

		if (!walk_pte_range(pmd + i, addr, next, args))
			continue;

		walk->mm_stats[MM_NONLEAF_ADDED]++;

		/* carry over to the next generation */
		update_bloom_filter(mm_state, walk->seq + 1, pmd + i);
	}

	walk_pmd_range_locked(pud, -1, vma, args, bitmap, &first);

	if (i < PTRS_PER_PMD && get_next_vma(PUD_MASK, PMD_SIZE, args, &start, &end))
		goto restart;
}

static int walk_pud_range(p4d_t *p4d, unsigned long start, unsigned long end,
			  struct mm_walk *args)
{
	int i;
	pud_t *pud;
	unsigned long addr;
	unsigned long next;
	struct lru_gen_mm_walk *walk = args->private;

	VM_WARN_ON_ONCE(p4d_leaf(*p4d));

	pud = pud_offset(p4d, start & P4D_MASK);
restart:
	for (i = pud_index(start), addr = start; addr != end; i++, addr = next) {
		pud_t val = pudp_get(pud + i);

		next = pud_addr_end(addr, end);

		if (!pud_present(val) || WARN_ON_ONCE(pud_leaf(val)))
			continue;

		walk_pmd_range(pud + i, addr, next, args);

		if (need_resched() || walk->batched >= MAX_LRU_BATCH) {
			end = (addr | ~PUD_MASK) + 1;
			goto done;
		}
	}

	if (i < PTRS_PER_PUD && get_next_vma(P4D_MASK, PUD_SIZE, args, &start, &end))
		goto restart;

	end = round_up(end, P4D_SIZE);
done:
	if (!end || !args->vma)
		return 1;

	walk->next_addr = max(end, args->vma->vm_start);

	return -EAGAIN;
}

static void walk_mm(struct mm_struct *mm, struct lru_gen_mm_walk *walk)
{
	static const struct mm_walk_ops mm_walk_ops = {
		.test_walk = should_skip_vma,
		.p4d_entry = walk_pud_range,
		.walk_lock = PGWALK_RDLOCK,
	};
	int err;
	struct lruvec *lruvec = walk->lruvec;

	walk->next_addr = FIRST_USER_ADDRESS;

	do {
		DEFINE_MAX_SEQ(lruvec);

		err = -EBUSY;

		/* another thread might have called inc_max_seq() */
		if (walk->seq != max_seq)
			break;

		/* the caller might be holding the lock for write */
		if (mmap_read_trylock(mm)) {
			err = walk_page_range(mm, walk->next_addr, ULONG_MAX, &mm_walk_ops, walk);

			mmap_read_unlock(mm);
		}

		if (walk->batched)
			reset_batch_size(walk);

		cond_resched();
	} while (err == -EAGAIN);
}

static struct lru_gen_mm_walk *set_mm_walk(struct pglist_data *pgdat, bool force_alloc)
{
	struct lru_gen_mm_walk *walk = current->reclaim_state->mm_walk;

	if (pgdat && current_is_kswapd()) {
		VM_WARN_ON_ONCE(walk);

		walk = &pgdat->mm_walk;
	} else if (!walk && force_alloc) {
		VM_WARN_ON_ONCE(current_is_kswapd());

		walk = kzalloc_obj(*walk,
				   __GFP_HIGH | __GFP_NOMEMALLOC | __GFP_NOWARN);
	}

	current->reclaim_state->mm_walk = walk;

	return walk;
}

static void clear_mm_walk(void)
{
	struct lru_gen_mm_walk *walk = current->reclaim_state->mm_walk;

	VM_WARN_ON_ONCE(walk && memchr_inv(walk->nr_pages, 0, sizeof(walk->nr_pages)));
	VM_WARN_ON_ONCE(walk && memchr_inv(walk->mm_stats, 0, sizeof(walk->mm_stats)));
	VM_WARN_ON_ONCE(walk && memchr_inv(walk->nr_activated, 0, sizeof(walk->nr_activated)));

	current->reclaim_state->mm_walk = NULL;

	if (!current_is_kswapd())
		kfree(walk);
}

static inline void flush_lru_batch(struct list_head *head, struct list_head **batch_end,
				   struct list_head *dst)
{
	LIST_HEAD(movable);

	if (!*batch_end)
		return;

	list_cut_position(&movable, head, *batch_end);
	list_splice_tail_init(&movable, dst);
	*batch_end = NULL;
}

static bool inc_min_seq(struct lruvec *lruvec, int type, int swappiness)
{
	int zone;
	int remaining = MIN_LRU_BATCH;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	int hist = lru_hist_from_seq(lrugen->min_seq[type]);
	int new_gen, old_gen = lru_gen_from_seq(lrugen->min_seq[type]);
	int target_gen = (old_gen + 1) % MAX_NR_GENS;

	/* For file type, skip the check if swappiness is anon only */
	if (type && (swappiness == SWAPPINESS_ANON_ONLY))
		goto done;

	/* For anon type, skip the check if swappiness is zero (file only) */
	if (!type && !swappiness)
		goto done;

	VM_WARN_ON_ONCE(get_nr_gens(lruvec, type) != MAX_NR_GENS);
	/* prevent cold/hot inversion if the type is evictable */
	for (zone = 0; zone < MAX_NR_ZONES; zone++) {
		struct list_head *target_list = &lrugen->folios[target_gen][type][zone];
		struct list_head *head = &lrugen->folios[old_gen][type][zone];
		struct list_head *pos = head->next;
		struct list_head *batch_end = NULL;
		long delta = 0;

		while (pos != head) {
			struct folio *folio = list_entry(pos, struct folio, lru);
			long nr_pages = folio_nr_pages(folio);
			unsigned int refs = folio_lru_refs(folio);
			int tier = lru_tier_from_refs(refs);
			bool gen_increased;

			VM_WARN_ON_ONCE_FOLIO(folio_test_unevictable(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_test_active(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_is_file_lru(folio) != type, folio);
			VM_WARN_ON_ONCE_FOLIO(folio_zonenum(folio) != zone, folio);

			prefetchw_next_lru_folio(folio, head);
			pos = pos->next;
			new_gen = __folio_inc_gen(lruvec, folio, old_gen, &gen_increased);
			/*
			 * If gen_increased is false, this is a promotion. Put folios
			 * at the head of the promoted gen. Otherwise, put them at
			 * the tail of the second-oldest gen.
			 */
			if (gen_increased) {
				delta += nr_pages;
				batch_end = &folio->lru;

				WRITE_ONCE(lrugen->protected[hist][type][tier],
					   lrugen->protected[hist][type][tier] + nr_pages);
			} else {
				flush_lru_batch(head, &batch_end, target_list);
				list_move(&folio->lru, &lrugen->folios[new_gen][type][zone]);
			}
			if (!--remaining)
				break;
		}
		flush_lru_batch(head, &batch_end, target_list);

		atomic_long_sub(delta, &lrugen->nr_pages[old_gen][type][zone]);
		atomic_long_add(delta, &lrugen->nr_pages[target_gen][type][zone]);
		if (!remaining)
			return false;
	}
done:
	reset_ctrl_pos(lruvec, type, true);
	WRITE_ONCE(lrugen->min_seq[type], lrugen->min_seq[type] + 1);

	return true;
}

/* Similar to lruvec_evictable_size, return the oldest populated seq of the type */
static unsigned long lruvec_populated_min_seq(struct lruvec *lruvec, int type,
					      int zone_limit, unsigned long max_seq)
{
	int gen, zone;
	unsigned long min_seq;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;

	lockdep_assert_held(&lruvec->lru_lock);

	min_seq = READ_ONCE(lrugen->min_seq[type]);
	while (min_seq < max_seq) {
		gen = lru_gen_from_seq(min_seq);
		for (zone = 0; zone < zone_limit; zone++) {
			if (!list_empty(&lrugen->folios[gen][type][zone]))
				return min_seq;
		}
		min_seq++;
	}

	return max_seq;
}

static void try_to_inc_min_seq(struct lruvec *lruvec, int swappiness)
{
	int type;
	bool seq_inc_flag = false;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	DEFINE_MIN_SEQ(lruvec);
	unsigned long seq;

	VM_WARN_ON_ONCE(!seq_is_valid(lruvec));

	/* Requires at least MIN_NR_GENS gens for basic functionality */
	seq = lrugen->max_seq - MIN_NR_GENS;
	for_each_evictable_type(type, swappiness) {
		min_seq[type] = lruvec_populated_min_seq(lruvec, type, MAX_NR_ZONES, seq + 1);
		if (min_seq[type] > lrugen->min_seq[type])
			seq_inc_flag = true;
	}

	/*
	 * If min_seq[type] of both anonymous and file is not increased,
	 * return here to avoid unnecessary checking overhead later.
	 */
	if (!seq_inc_flag)
		return;

	/* see the comment on lru_gen_folio */
	if (swappiness && swappiness <= MAX_SWAPPINESS) {
		if (min_seq[LRU_GEN_ANON] > seq && min_seq[LRU_GEN_FILE] < seq)
			min_seq[LRU_GEN_ANON] = seq;
		else if (min_seq[LRU_GEN_FILE] > seq && min_seq[LRU_GEN_ANON] < seq)
			min_seq[LRU_GEN_FILE] = seq;
	}

	for_each_evictable_type(type, swappiness) {
		if (min_seq[type] <= lrugen->min_seq[type])
			continue;

		reset_ctrl_pos(lruvec, type, true);
		WRITE_ONCE(lrugen->min_seq[type], min_seq[type]);
	}
}

static bool inc_max_seq(struct lruvec *lruvec, unsigned long seq, int swappiness)
{
	bool success;
	int type, next;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
restart:
	if (seq < READ_ONCE(lrugen->max_seq))
		return false;

	lruvec_lock_irq(lruvec);

	VM_WARN_ON_ONCE(!seq_is_valid(lruvec));

	success = seq == lrugen->max_seq;
	if (!success)
		goto unlock;

	for (type = 0; type < ANON_AND_FILE; type++) {
		if (get_nr_gens(lruvec, type) != MAX_NR_GENS)
			continue;

		if (inc_min_seq(lruvec, type, swappiness))
			continue;

		lruvec_unlock_irq(lruvec);
		cond_resched();
		goto restart;
	}

	for (type = 0; type < ANON_AND_FILE; type++)
		reset_ctrl_pos(lruvec, type, false);

	next = lru_gen_from_seq(lrugen->max_seq + 1);
	WRITE_ONCE(lrugen->timestamps[next], jiffies);
	/* make sure preceding modifications appear */
	smp_store_release(&lrugen->max_seq, lrugen->max_seq + 1);
unlock:
	lruvec_unlock_irq(lruvec);

	return success;
}

static bool try_to_inc_max_seq(struct lruvec *lruvec, unsigned long seq,
			       int swappiness, bool force_scan)
{
	bool success;
	struct lru_gen_mm_walk *walk;
	struct mm_struct *mm = NULL;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

	VM_WARN_ON_ONCE(seq > READ_ONCE(lrugen->max_seq));

	if (!mm_state)
		return inc_max_seq(lruvec, seq, swappiness);

	/* see the comment in iterate_mm_list() */
	if (seq <= READ_ONCE(mm_state->seq))
		return false;

	/*
	 * If the hardware doesn't automatically set the accessed bit, fallback
	 * to lru_gen_look_around(), which only clears the accessed bit in a
	 * handful of PTEs. Spreading the work out over a period of time usually
	 * is less efficient, but it avoids bursty page faults.
	 */
	if (!should_walk_mmu()) {
		success = iterate_mm_list_nowalk(lruvec, seq);
		goto done;
	}

	walk = set_mm_walk(NULL, true);
	if (!walk) {
		success = iterate_mm_list_nowalk(lruvec, seq);
		goto done;
	}

	walk->lruvec = lruvec;
	walk->seq = seq;
	walk->swappiness = swappiness;
	walk->force_scan = force_scan;

	do {
		success = iterate_mm_list(walk, &mm);
		if (mm)
			walk_mm(mm, walk);
	} while (mm);
done:
	if (success) {
		success = inc_max_seq(lruvec, seq, swappiness);
		WARN_ON_ONCE(!success);
	}

	return success;
}

/******************************************************************************
 *                          working set protection
 ******************************************************************************/

static void set_initial_priority(struct pglist_data *pgdat, struct scan_control *sc)
{
	int priority;
	unsigned long reclaimable;

	if (sc->priority != DEF_PRIORITY || sc->nr_to_reclaim < MIN_LRU_BATCH)
		return;
	/*
	 * Determine the initial priority based on
	 * (total >> priority) * reclaimed_to_scanned_ratio = nr_to_reclaim,
	 * where reclaimed_to_scanned_ratio = inactive / total.
	 */
	reclaimable = node_page_state(pgdat, NR_INACTIVE_FILE);
	if (can_reclaim_anon_pages(NULL, pgdat->node_id, sc))
		reclaimable += node_page_state(pgdat, NR_INACTIVE_ANON);

	/* round down reclaimable and round up sc->nr_to_reclaim */
	priority = fls_long(reclaimable) - 1 - fls_long(sc->nr_to_reclaim - 1);

	/*
	 * The estimation is based on LRU pages only, so cap it to prevent
	 * overshoots of shrinker objects by large margins.
	 */
	sc->priority = clamp(priority, DEF_PRIORITY / 2, DEF_PRIORITY);
}

static void lruvec_evictable_size(struct lruvec *lruvec, struct scan_control *sc,
				  int swappiness, unsigned long nr[],
				  int max_zone)
{
	int type;
	unsigned long seq;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	int nid = lruvec_pgdat(lruvec)->node_id;

	nr[LRU_GEN_ANON] = 0;
	nr[LRU_GEN_FILE] = 0;

	for_each_evictable_type(type, swappiness) {
		if (type == LRU_GEN_ANON && !can_reclaim_anon_pages(memcg, nid, sc))
			continue;
		/*
		 * Reparenting can leave folios accounted for in
		 * generations outside [min_seq, max_seq]. Count
		 * them as well to ensure reclaim makes progress.
		 */
		for (seq = 0; seq < MAX_NR_GENS; seq++)
			nr[type] += lruvec_gen_size(lrugen, type, seq, max_zone);
	}
}

static bool lruvec_is_sizable(struct lruvec *lruvec, struct scan_control *sc,
		int max_zone)
{
	unsigned long total, sizes[ANON_AND_FILE];
	int swappiness = get_swappiness(lruvec, sc);

	lruvec_evictable_size(lruvec, sc, swappiness, sizes, max_zone);
	total = sizes[LRU_GEN_ANON] + sizes[LRU_GEN_FILE];

	/* whether the size is big enough to be helpful */
	return total >> sc->priority;
}

static bool lruvec_is_reclaimable(struct lruvec *lruvec, struct scan_control *sc,
				  unsigned long min_ttl)
{
	int gen;
	unsigned long birth;
	int swappiness = get_swappiness(lruvec, sc);
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	DEFINE_MIN_SEQ(lruvec);

	if (mem_cgroup_below_min(NULL, memcg))
		return false;

	/* counting all zones to avoid premature OOM */
	if (!lruvec_is_sizable(lruvec, sc, MAX_NR_ZONES))
		return false;

	gen = lru_gen_from_seq(evictable_min_seq(min_seq, swappiness));
	birth = READ_ONCE(lruvec->lrugen.timestamps[gen]);

	return time_is_before_jiffies(birth + min_ttl);
}

/* to protect the working set of the last N jiffies */
static unsigned long lru_gen_min_ttl __read_mostly;

void lru_gen_age_node(struct pglist_data *pgdat, struct scan_control *sc)
{
	struct mem_cgroup *memcg;
	unsigned long min_ttl = READ_ONCE(lru_gen_min_ttl);
	bool reclaimable = !min_ttl;

	VM_WARN_ON_ONCE(!current_is_kswapd());

	set_initial_priority(pgdat, sc);

	memcg = mem_cgroup_iter(NULL, NULL, NULL);
	do {
		struct lruvec *lruvec = mem_cgroup_lruvec(memcg, pgdat);

		mem_cgroup_calculate_protection(NULL, memcg);

		if (!reclaimable)
			reclaimable = lruvec_is_reclaimable(lruvec, sc, min_ttl);
	} while ((memcg = mem_cgroup_iter(NULL, memcg, NULL)));

	/*
	 * The main goal is to OOM kill if every generation from all memcgs is
	 * younger than min_ttl. However, another possibility is all memcgs are
	 * either too small or below min.
	 */
	if (!reclaimable && mutex_trylock(&oom_lock)) {
		struct oom_control oc = {
			.gfp_mask = sc->gfp_mask,
		};

		out_of_memory(&oc);

		mutex_unlock(&oom_lock);
	}
}

/******************************************************************************
 *                          rmap/PT walk feedback
 ******************************************************************************/

/*
 * This function exploits spatial locality when shrink_folio_list() walks the
 * rmap. It scans the adjacent PTEs of a young PTE and promotes hot pages. If
 * the scan was done cacheline efficiently, it adds the PMD entry pointing to
 * the PTE table to the Bloom filter. This forms a feedback loop between the
 * eviction and the aging.
 */
bool lru_gen_look_around(struct page_vma_mapped_walk *pvmw, unsigned int nr)
{
	int i;
	bool dirty;
	unsigned long start;
	unsigned long end;
	struct lru_gen_mm_walk *walk;
	struct folio *last = NULL;
	int young = nr;
	pte_t *pte = pvmw->pte;
	unsigned long addr = pvmw->address;
	struct vm_area_struct *vma = pvmw->vma;
	struct folio *folio = pfn_folio(pvmw->pfn);
	struct mem_cgroup *memcg;
	struct pglist_data *pgdat = folio_pgdat(folio);
	struct lruvec *lruvec;
	struct lru_gen_mm_state *mm_state;

	lockdep_assert_held(pvmw->ptl);
	VM_WARN_ON_ONCE_FOLIO(folio_test_lru(folio), folio);

	if (!test_and_clear_young_ptes_notify(vma, addr, pte, nr))
		return false;

	if (spin_is_contended(pvmw->ptl))
		return true;

	/* exclude non-mm-backed VMAs containing anon pages from COW */
	if (!vma_is_mm_backed(vma))
		return true;

	/* avoid taking the LRU lock under the PTL when possible */
	walk = current->reclaim_state ? current->reclaim_state->mm_walk : NULL;

	start = max(addr & PMD_MASK, vma->vm_start);
	end = pte_table_clamped_end(addr, vma->vm_end);

	if (end - start == PAGE_SIZE)
		return true;

	if (end - start > MIN_LRU_BATCH * PAGE_SIZE) {
		if (addr - start < MIN_LRU_BATCH * PAGE_SIZE / 2)
			end = start + MIN_LRU_BATCH * PAGE_SIZE;
		else if (end - addr < MIN_LRU_BATCH * PAGE_SIZE / 2)
			start = end - MIN_LRU_BATCH * PAGE_SIZE;
		else {
			start = addr - MIN_LRU_BATCH * PAGE_SIZE / 2;
			end = addr + MIN_LRU_BATCH * PAGE_SIZE / 2;
		}
	}

	memcg = get_mem_cgroup_from_folio(folio);
	lruvec = mem_cgroup_lruvec(memcg, pgdat);
	mm_state = get_mm_state(lruvec);

	lazy_mmu_mode_enable();

	pte -= (addr - start) / PAGE_SIZE;

	for (i = 0, addr = start; addr != end;
	     i += nr, pte += nr, addr += nr * PAGE_SIZE) {
		unsigned long pfn;
		pte_t ptent = ptep_get(pte);

		nr = 1;
		pfn = get_pte_pfn(ptent, vma, addr, pgdat);
		if (pfn == -1)
			continue;

		folio = get_pfn_folio(pfn, memcg, pgdat);
		if (!folio)
			continue;

		if (folio_test_large(folio)) {
			const unsigned int max_nr = (end - addr) >> PAGE_SHIFT;

			nr = folio_pte_batch_flags(folio, NULL, pte, &ptent,
						   max_nr, FPB_MERGE_YOUNG_DIRTY);
		}

		if (!test_and_clear_young_ptes_notify(vma, addr, pte, nr))
			continue;

		if (last != folio) {
			walk_update_folio(walk, vma, lruvec, last, dirty);

			last = folio;
			dirty = false;
		}

		if (pte_dirty(ptent))
			dirty = true;

		young += nr;
	}

	walk_update_folio(walk, vma, lruvec, last, dirty);

	lazy_mmu_mode_disable();

	/* feedback from rmap walkers to page table walkers */
	if (mm_state && suitable_to_scan(i, young))
		update_bloom_filter(mm_state, READ_ONCE(lruvec->lrugen.max_seq),
				    pvmw->pmd);

	mem_cgroup_put(memcg);

	return true;
}

/******************************************************************************
 *                          memcg LRU
 ******************************************************************************/

/* see the comment on MEMCG_NR_GENS */
enum {
	MEMCG_LRU_NOP,
	MEMCG_LRU_TAIL,
	MEMCG_LRU_YOUNG,
};

static void lru_gen_add_memcg(struct lru_gen_memcg *memcg_lru,
			      struct lru_gen_folio *lrugen,
			      int gen, int bin)
{
	struct hlist_nulls_head *head = &memcg_lru->fifo[gen][bin];
	struct hlist_nulls_node *last = memcg_lru->tail[gen][bin];

	lockdep_assert_held(&memcg_lru->lock);

	VM_WARN_ON_ONCE((!last) != hlist_nulls_empty(head));

	lrugen->bin = bin;

	if (!last)
		hlist_nulls_add_head_rcu(&lrugen->list, head);
	else
		hlist_nulls_add_behind_last_rcu(&lrugen->list, last);

	memcg_lru->tail[gen][bin] = &lrugen->list;
}

static void lru_gen_del_memcg(struct lru_gen_memcg *memcg_lru,
			      struct lru_gen_folio *lrugen,
			      int gen)
{
	const int bin = lrugen->bin;
	struct hlist_nulls_head *head = &memcg_lru->fifo[gen][bin];

	lockdep_assert_held(&memcg_lru->lock);

	/* pprev points to head->first for the only entry, otherwise prev->next. */
	if (memcg_lru->tail[gen][bin] == &lrugen->list)
		memcg_lru->tail[gen][bin] = lrugen->list.pprev == &head->first
			? NULL
			: container_of(lrugen->list.pprev, struct hlist_nulls_node, next);

	/* Keep next intact for readers that still hold this entry. */
	hlist_nulls_del_init_rcu(&lrugen->list);
}

static void lru_gen_rotate_memcg(struct lruvec *lruvec, int op)
{
	int seg;
	int old, new;
	unsigned long flags;
	int bin = get_random_u32_below(MEMCG_NR_BINS);
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	spin_lock_irqsave(&pgdat->memcg_lru.lock, flags);

	VM_WARN_ON_ONCE(hlist_nulls_unhashed(&lruvec->lrugen.list));

	seg = 0;
	new = old = lruvec->lrugen.gen;

	/* see the comment on MEMCG_NR_GENS */
	if (op == MEMCG_LRU_TAIL)
		seg = MEMCG_LRU_TAIL;
	else if (op == MEMCG_LRU_YOUNG)
		new = get_memcg_gen(pgdat->memcg_lru.seq + 1);
	else
		VM_WARN_ON_ONCE(true);

	if (op == MEMCG_LRU_YOUNG && old == new && lruvec->lrugen.seg == seg)
		/*
		 * This memcg is already in the young generation and
		 * reshuffling it again cannot help the scan of the
		 * old generation.
		 */
		goto unlock;

	WRITE_ONCE(lruvec->lrugen.seg, seg);
	WRITE_ONCE(lruvec->lrugen.gen, new);

	lru_gen_del_memcg(&pgdat->memcg_lru, &lruvec->lrugen, old);
	lru_gen_add_memcg(&pgdat->memcg_lru, &lruvec->lrugen, new, bin);

	pgdat->memcg_lru.nr_memcgs[old]--;
	pgdat->memcg_lru.nr_memcgs[new]++;

	if (!pgdat->memcg_lru.nr_memcgs[old] && old == get_memcg_gen(pgdat->memcg_lru.seq))
		WRITE_ONCE(pgdat->memcg_lru.seq, pgdat->memcg_lru.seq + 1);

unlock:
	spin_unlock_irqrestore(&pgdat->memcg_lru.lock, flags);
}

#ifdef CONFIG_MEMCG

void lru_gen_online_memcg(struct mem_cgroup *memcg)
{
	int gen;
	int nid;
	int bin = get_random_u32_below(MEMCG_NR_BINS);

	for_each_node(nid) {
		struct pglist_data *pgdat = NODE_DATA(nid);
		struct lruvec *lruvec = mem_cgroup_lruvec(memcg, pgdat);

		spin_lock_irq(&pgdat->memcg_lru.lock);

		VM_WARN_ON_ONCE(!hlist_nulls_unhashed(&lruvec->lrugen.list));

		gen = get_memcg_gen(pgdat->memcg_lru.seq);

		lruvec->lrugen.gen = gen;

		lru_gen_add_memcg(&pgdat->memcg_lru, &lruvec->lrugen, gen, bin);
		pgdat->memcg_lru.nr_memcgs[gen]++;

		spin_unlock_irq(&pgdat->memcg_lru.lock);
	}
}

void lru_gen_release_memcg(struct mem_cgroup *memcg)
{
	int gen;
	int nid;

	for_each_node(nid) {
		struct pglist_data *pgdat = NODE_DATA(nid);
		struct lruvec *lruvec = mem_cgroup_lruvec(memcg, pgdat);

		spin_lock_irq(&pgdat->memcg_lru.lock);

		if (hlist_nulls_unhashed(&lruvec->lrugen.list))
			goto unlock;

		gen = lruvec->lrugen.gen;

		lru_gen_del_memcg(&pgdat->memcg_lru, &lruvec->lrugen, gen);
		pgdat->memcg_lru.nr_memcgs[gen]--;

		if (!pgdat->memcg_lru.nr_memcgs[gen] && gen == get_memcg_gen(pgdat->memcg_lru.seq))
			WRITE_ONCE(pgdat->memcg_lru.seq, pgdat->memcg_lru.seq + 1);
unlock:
		spin_unlock_irq(&pgdat->memcg_lru.lock);
	}
}

/*
 * Compared to traditional LRU, MGLRU faces the following challenges:
 *
 * 1. Each lruvec has between MIN_NR_GENS and MAX_NR_GENS generations, the
 *    number of generations of the parent and child memcg may be different,
 *    so we cannot simply transfer MGLRU folios in the child memcg to the
 *    parent memcg as we did for traditional LRU folios.
 * 2. The generation information is stored in folio->flags, but we cannot
 *    traverse these folios while holding the lru lock, otherwise it may
 *    cause softlockup.
 * 3. In walk_update_folio(), the gen of folio and corresponding lru size
 *    may be updated, but the folio is not immediately moved to the
 *    corresponding lru list. Therefore, there may be folios of different
 *    generations on an LRU list.
 * 4. In lru_gen_del_folio(), the generation to which the folio belongs is
 *    found based on the generation information in folio->flags, and the
 *    corresponding LRU size will be updated. Therefore, we need to update
 *    the lru size correctly during reparenting, otherwise the lru size may
 *    be updated incorrectly in lru_gen_del_folio().
 *
 * Finally, we choose a compromise method, which is to splice the lru list in
 * the child memcg to the lru list of the same generation in the parent memcg
 * during reparenting.
 *
 * The same generation has different meanings in the parent and child memcg,
 * so this compromise method will cause the LRU inversion problem. Subsequent
 * aging and reclaim will gradually correct this. For the same reason, move
 * all MAX_NR_GENS lists regardless of the [min_seq, max_seq] range.
 */
static void __lru_gen_reparent_memcg(struct lruvec *child_lruvec, struct lruvec *parent_lruvec,
				     int zone, int type)
{
	struct lru_gen_folio *child_lrugen, *parent_lrugen;
	int gen;

	child_lrugen = &child_lruvec->lrugen;
	parent_lrugen = &parent_lruvec->lrugen;

	/*
	 * The child is offline and the lockless updaters, which hold
	 * rcu_read_lock() over the update, avoid racing with reparenting,
	 * so the read/set/add operations below are safe.
	 */
	for (gen = 0; gen < MAX_NR_GENS; gen++) {
		long nr_pages = atomic_long_read(&child_lrugen->nr_pages[gen][type][zone]);

		/* Assuming that child pages are colder than parent pages */
		list_splice_tail_init(&child_lrugen->folios[gen][type][zone],
				      &parent_lrugen->folios[gen][type][zone]);

		/* nr_pages can be 0 while the list holds folios of another gen */
		if (!nr_pages)
			continue;

		atomic_long_set(&child_lrugen->nr_pages[gen][type][zone], 0);
		atomic_long_add(nr_pages, &parent_lrugen->nr_pages[gen][type][zone]);
	}
}

void lru_gen_reparent_memcg(struct mem_cgroup *memcg, struct mem_cgroup *parent, int nid)
{
	struct lruvec *child_lruvec, *parent_lruvec;
	int type, zid;
	struct zone *zone;
	enum lru_list lru;

	child_lruvec = mem_cgroup_lruvec(memcg, NODE_DATA(nid));
	parent_lruvec = mem_cgroup_lruvec(parent, NODE_DATA(nid));

	/* Walk all zones as unmanaged zones may still have nonzero nr_pages[] */
	for (zid = 0; zid < MAX_NR_ZONES; zid++)
		for (type = 0; type < ANON_AND_FILE; type++)
			__lru_gen_reparent_memcg(child_lruvec, parent_lruvec, zid, type);

	for_each_lru(lru) {
		for_each_managed_zone_pgdat(zone, NODE_DATA(nid), zid, MAX_NR_ZONES - 1) {
			unsigned long size = mem_cgroup_get_zone_lru_size(child_lruvec, lru, zid);

			if (!size)
				continue;

			/* Move the accounting, do not duplicate it. */
			mem_cgroup_update_lru_size(parent_lruvec, lru, zid, size);
			mem_cgroup_update_lru_size(child_lruvec, lru, zid, -(long)size);
		}
	}
}

#endif /* CONFIG_MEMCG */

/******************************************************************************
 *                          the eviction
 ******************************************************************************/

static bool sort_folio(struct lruvec *lruvec, struct folio *folio, struct scan_control *sc,
		       int min_gen, int max_gen, int tier_idx)
{
	int gen = folio_lru_gen(folio);
	int type = folio_is_file_lru(folio);
	int zone = folio_zonenum(folio);
	int delta = folio_nr_pages(folio);
	unsigned int refs = folio_lru_refs(folio);
	int tier = lru_tier_from_refs(refs);
	struct lru_gen_folio *lrugen = &lruvec->lrugen;

	VM_WARN_ON_ONCE_FOLIO(gen >= MAX_NR_GENS, folio);
	VM_WARN_ON_ONCE_FOLIO(zone > sc->reclaim_idx, folio);

	/* unevictable: let it through and the generic path will cull it */
	if (!folio_evictable(folio))
		return false;

	/* promoted, or moved due to reparenting. */
	if (gen != min_gen) {
		list_move(&folio->lru, &lrugen->folios[gen][type][zone]);
		return true;
	}

	/*
	 * We are reclaiming the last gen left. Folios in this gen can no
	 * longer be promoted or protected, so just isolate them. The one
	 * exception is lru_gen_reparent_memcg(), which is handled above.
	 */
	if (min_gen == max_gen)
		return false;

	/* protected */
	if (tier > tier_idx) {
		int hist = lru_hist_from_seq(lrugen->min_seq[type]);

		gen = folio_inc_gen(lruvec, folio, min_gen);
		list_move(&folio->lru, &lrugen->folios[gen][type][zone]);

		WRITE_ONCE(lrugen->protected[hist][type][tier],
			   lrugen->protected[hist][type][tier] + delta);

		return true;
	}

	return false;
}

static bool isolate_folio(struct lruvec *lruvec, struct folio *folio)
{
	bool success;

	/*
	 * If PG_lru is set, the folio_put() below can't be the last one and
	 * free the folio: whoever clears the flag keeps its reference until
	 * it sets the flag again or takes the folio off the list, and it has
	 * to take the lru_lock we hold before it can do either.
	 */
	if (!folio_test_lru(folio))
		return false;

	/* raced with release_pages() */
	if (!folio_try_get(folio))
		return false;

	/* raced with another isolation */
	if (!folio_test_clear_lru(folio)) {
		folio_put(folio);
		return false;
	}

	success = lru_gen_del_folio(lruvec, folio, true);
	VM_WARN_ON_ONCE_FOLIO(!success, folio);

	return true;
}

static int scan_folios(unsigned long nr_to_scan, struct lruvec *lruvec,
		       struct scan_control *sc, int type, int tier,
		       struct list_head *list, int *isolatedp,
		       unsigned long *scanned_seq)
{
	enum node_stat_item item;
	int zone_idx;
	int sorted = 0;
	int scanned = 0;
	int isolated = 0;
	int skipped = 0;
	int gen, max_gen;
	unsigned long seq;
	unsigned long remaining = nr_to_scan;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);
	DEFINE_MAX_SEQ(lruvec);

	VM_WARN_ON_ONCE(nr_to_scan > MAX_LRU_BATCH);
	VM_WARN_ON_ONCE(!list_empty(list));

	/*
	 * Respect hotness at default priority, and only reach into the
	 * newest generation when under severe pressure, so hot folios are
	 * not evicted as soon as priority is raised.
	 */
	if (sc->priority == DEF_PRIORITY)
		seq = lrugen->max_seq - MIN_NR_GENS;
	else if (sc->priority > AGING_PRIORITY)
		seq = lrugen->max_seq - 1;
	else
		seq = lrugen->max_seq;

	seq = lruvec_populated_min_seq(lruvec, type, sc->reclaim_idx + 1, seq);
	if (seq < lrugen->min_seq[type])
		return 0;

	*scanned_seq = seq;
	gen = lru_gen_from_seq(seq);
	max_gen = lru_gen_from_seq(max_seq);

	/* Scan eligible zones in descending order. */
	for (zone_idx = sc->reclaim_idx; zone_idx >= 0; zone_idx--) {
		LIST_HEAD(moved);
		int skipped_zone = 0;
		struct zone *zone = &pgdat->node_zones[zone_idx];
		struct list_head *head = &lrugen->folios[gen][type][zone_idx];

		if (!managed_zone(zone))
			continue;

		while (!list_empty(head)) {
			struct folio *folio = lru_to_folio(head);
			int delta = folio_nr_pages(folio);

			prefetchw_prev_lru_folio(folio, head);

			VM_WARN_ON_ONCE_FOLIO(folio_test_unevictable(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_test_active(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_is_file_lru(folio) != type, folio);
			VM_WARN_ON_ONCE_FOLIO(folio_zonenum(folio) != zone_idx, folio);

			scanned += delta;
			if (sort_folio(lruvec, folio, sc, gen, max_gen, tier))
				sorted += delta;
			else if (isolate_folio(lruvec, folio)) {
				list_add(&folio->lru, list);
				isolated += delta;
			} else {
				list_move(&folio->lru, &moved);
				skipped_zone += delta;
			}

			if (!--remaining || max(isolated, skipped_zone) >= MIN_LRU_BATCH)
				break;
		}

		if (skipped_zone) {
			list_splice(&moved, head);
			__count_zid_vm_events(PGSCAN_SKIP, zone_idx, skipped_zone);
			skipped += skipped_zone;
		}

		if (!remaining || isolated >= MIN_LRU_BATCH)
			break;
	}

	item = PGSCAN_KSWAPD + reclaimer_offset(sc);
	mod_lruvec_state(lruvec, item, isolated);
	mod_lruvec_state(lruvec, PGREFILL, sorted);
	mod_lruvec_state(lruvec, PGSCAN_ANON + type, isolated);
	trace_mm_vmscan_lru_isolate(sc, nr_to_scan,
				    scanned, skipped, isolated,
				    type ? LRU_INACTIVE_FILE : LRU_INACTIVE_ANON);
	trace_mm_mglru_scan_folios(lruvec, sc, nr_to_scan, scanned, sorted,
				   skipped, isolated, type, tier);

	*isolatedp = isolated;
	return scanned;
}

static int get_tier_idx(struct lruvec *lruvec, int type)
{
	int tier;
	struct ctrl_pos sp, pv;

	/*
	 * To leave a margin for fluctuations, use a larger gain factor (1:2).
	 * Stop at the first tier whose refault rate is clearly worse than
	 * that of the cumulative mass of the tiers below it; the PID
	 * protects the tiers above it.
	 */
	for (tier = LRU_TIER_MIN + 1; tier <= LRU_TIER_MAX; tier++) {
		read_ctrl_pos(lruvec, type, LRU_TIER_MIN, tier - 1, 1, &sp);
		read_ctrl_pos(lruvec, type, tier, tier, 2, &pv);
		if (!positive_ctrl_err(&sp, &pv))
			break;
	}

	return tier - 1;
}

/*
 * Balance the anon vs file scan budget using MGLRU's per-type refault
 * rates, where swappiness is the relative IO cost of anon vs file (see
 * Documentation/admin-guide/sysctl/vm.rst).
 *
 * On entry, nr[] holds the evictable size of each type, on return it
 * holds each type's scan budget, bounded by its evictable size.
 *
 * LRU lock not needed: a stale snapshot merely skews the split for one pass,
 * and MGLRU aging averages the fault rate so we can simply read it, no need
 * to do any extra work here. If reclaim is blocked by unfair type hotness or
 * stall aging, the priority will raise and a raised priority drives the
 * aging.
 *
 * Calculation is basically based on following formula with a LRU size bias:
 *
 * anon : file = swappiness * r_file * w_anon :
 *               (MAX_SWAPPINESS - swappiness) * r_anon * w_file
 *
 * r_file / r_anon: refault rate for file / anon.
 * w_file / w_anon: LRU size weight of file / anon.
 *
 * We don't calculate the scan cost. MGLRU uses lazy promotion, which will
 * cancel the scan budget naturally.
 */
static void lru_gen_balance_scan(struct lruvec *lruvec, struct scan_control *sc,
		int swappiness, unsigned long total_scan, unsigned long nr[])
{
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	u64 refault_rate[ANON_AND_FILE], anon_factor, file_factor;
	u64 anon_scan, file_scan;
	u64 anon_weight, file_weight;
	int size_bias;

	if (swappiness <= MIN_SWAPPINESS)
		nr[LRU_GEN_ANON] = 0;

	if (swappiness == SWAPPINESS_ANON_ONLY)
		nr[LRU_GEN_FILE] = 0;

	if (!nr[LRU_GEN_ANON] || !nr[LRU_GEN_FILE]) {
		nr[LRU_GEN_ANON] = min_t(u64, total_scan, nr[LRU_GEN_ANON]);
		nr[LRU_GEN_FILE] = min_t(u64, total_scan, nr[LRU_GEN_FILE]);
		return;
	}

	for (int type = LRU_GEN_ANON; type <= LRU_GEN_FILE; type++) {
		int hist = lru_hist_from_seq(READ_ONCE(lrugen->min_seq[type]));
		/* start at MIN_LRU_BATCH to smooth the rate on gen start */
		u64 refaulted = MIN_LRU_BATCH, evicted = MIN_LRU_BATCH;

		for (int tier = 0; tier < MAX_NR_TIERS; tier++) {
			refaulted += READ_ONCE(lrugen->avg_refaulted[type][tier]);
			refaulted += atomic_long_read(&lrugen->refaulted[hist][type][tier]);

			evicted += READ_ONCE(lrugen->avg_total[type][tier]);
			evicted += atomic_long_read(&lrugen->evicted[hist][type][tier]);
		}

		/*
		 * The rate scaled by 4096 to survive integer division, clamped
		 * to [1, 4096] (~0% - 100%), the floor of 1 keeps a type that
		 * never refaults from zeroing out the other type's share.
		 */
		refault_rate[type] = mul_u64_u64_div_u64(refaulted, 4096, evicted);
		refault_rate[type] = clamp_t(u64, refault_rate[type], 1, 4096);
	}

	/*
	 * The more extreme the swappiness, the wider the IO cost gap between
	 * anon and file, so the split should follow the IO cost ratio rather
	 * than the sizes. With a mild swappiness, balance the scan by the
	 * actual LRU size more.
	 */
	size_bias = max(1, min(swappiness, MAX_SWAPPINESS - swappiness));
	anon_weight = nr[LRU_GEN_ANON] + nr[LRU_GEN_FILE] / size_bias;
	file_weight = nr[LRU_GEN_FILE] + nr[LRU_GEN_ANON] / size_bias;

	if (swappiness == MIN_SWAPPINESS + 1)
		anon_factor = sc->priority <= AGING_PRIORITY ?
			      refault_rate[LRU_GEN_FILE] * anon_weight : 0;
	else
		anon_factor = (u64)swappiness * refault_rate[LRU_GEN_FILE] * anon_weight;
	if (swappiness == MAX_SWAPPINESS)
		file_factor = sc->priority < AGING_PRIORITY ?
			      refault_rate[LRU_GEN_ANON] * file_weight : 0;
	else
		file_factor = (u64)(MAX_SWAPPINESS - swappiness) *
			      refault_rate[LRU_GEN_ANON] * file_weight;

	/* Cross-multiply the ratio above. */
	anon_scan = mul_u64_u64_div_u64(total_scan, anon_factor, anon_factor + file_factor);
	file_scan = (u64)total_scan - anon_scan;

	/*
	 * Bound each type by its evictable size. Hand the exceeding part to
	 * the other type. Any excess left when total_scan exceeds both sizes
	 * is dropped, since it only stresses the scanner with no gain.
	 */
	if (anon_scan > nr[LRU_GEN_ANON])
		file_scan += anon_scan - nr[LRU_GEN_ANON];
	else if (file_scan > nr[LRU_GEN_FILE])
		anon_scan += file_scan - nr[LRU_GEN_FILE];
	nr[LRU_GEN_ANON] = min_t(u64, anon_scan, nr[LRU_GEN_ANON]);
	nr[LRU_GEN_FILE] = min_t(u64, file_scan, nr[LRU_GEN_FILE]);
}

static int evict_folios(unsigned long nr_to_scan, struct lruvec *lruvec,
			struct scan_control *sc, int type, int swappiness)
{
	LIST_HEAD(list);
	LIST_HEAD(clean);
	struct folio *folio;
	struct folio *next;
	enum node_stat_item item;
	struct reclaim_stat stat;
	struct lru_gen_mm_walk *walk;
	int tier, scanned, reclaimed;
	int isolated = 0, nr_isolated = 0;
	unsigned long total_reclaimed = 0;
	unsigned long scanned_seq;
	bool skip_retry = false;
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	lruvec_lock_irq(lruvec);

	/* In case folio deletion left empty old gens, flush them */
	try_to_inc_min_seq(lruvec, swappiness);

	tier = get_tier_idx(lruvec, type);
	scanned = scan_folios(nr_to_scan, lruvec, sc,
			      type, tier, &list, &isolated, &scanned_seq);
	nr_isolated = isolated;
	if (nr_isolated)
		__mod_node_page_state(pgdat, NR_ISOLATED_ANON + type,
				      nr_isolated);

	/* Scanning may have emptied the oldest gen, flush it */
	if (scanned)
		try_to_inc_min_seq(lruvec, swappiness);

	lruvec_unlock_irq(lruvec);

	if (list_empty(&list))
		return scanned;
retry:
	reclaimed = shrink_folio_list(&list, pgdat, sc, &stat, false, memcg);
	sc->nr_reclaimed += reclaimed;
	total_reclaimed += reclaimed;
	/* Retry pass is only meant for clean folios without new isolation */
	if (isolated)
		handle_reclaim_writeback(isolated, pgdat, sc, &stat);
	trace_mm_vmscan_lru_shrink_inactive(pgdat->node_id,
			scanned, reclaimed, &stat, sc,
			type ? LRU_INACTIVE_FILE : LRU_INACTIVE_ANON);

	list_for_each_entry_safe_reverse(folio, next, &list, lru) {
		/* move_folios_to_lru() culls unevictable folios via folio_putback_lru() */
		if (!folio_evictable(folio))
			continue;

		/* retry folios that may have missed folio_rotate_reclaimable() */
		if (!skip_retry && !folio_test_active(folio) && !folio_mapped(folio) &&
		    !folio_test_dirty(folio) && !folio_test_writeback(folio)) {
			list_move(&folio->lru, &clean);
			continue;
		}

		/*
		 * Putback keeps rejected folios beyond scanned_seq when possible.
		 * PG_active and refs are placement hints; cap refs to retain
		 * workingset history without carrying a high tier into the new gen.
		 */
		__folio_set_lru_refs(folio, min(folio_lru_refs(folio), LRU_REFS_WORKINGSET));
	}

	move_folios_to_lru(&list, scanned_seq, false);

	walk = current->reclaim_state->mm_walk;
	if (walk && walk->batched) {
		walk->lruvec = lruvec;
		reset_batch_size(walk);
	}

	mod_lruvec_state(lruvec, PGDEMOTE_KSWAPD + reclaimer_offset(sc),
					stat.nr_demoted);

	item = PGSTEAL_KSWAPD + reclaimer_offset(sc);
	mod_lruvec_state(lruvec, item, reclaimed);
	mod_lruvec_state(lruvec, PGSTEAL_ANON + type, reclaimed);

	list_splice_init(&clean, &list);

	if (!list_empty(&list)) {
		skip_retry = true;
		isolated = 0;
		goto retry;
	}

	mod_node_page_state(pgdat, NR_ISOLATED_ANON + type, -nr_isolated);

	if (nr_isolated > total_reclaimed)
		mod_lruvec_state(lruvec, PGROTATE_ANON + type,
				 nr_isolated - total_reclaimed);

	return scanned;
}

static bool lru_gen_imbalanced(struct lruvec *lruvec, struct scan_control *sc,
		int swappiness)
{
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	unsigned long youngest = 0, old = 0;
	DEFINE_MAX_SEQ(lruvec);
	DEFINE_MIN_SEQ(lruvec);
	int type;

	if (sc->priority > AGING_PRIORITY)
		return false;

	/*
	 * Round up or down corner swappiness, to balance the heavy biased
	 * type better
	 */
	if (swappiness == MIN_SWAPPINESS + 1)
		swappiness = MIN_SWAPPINESS;
	else if (swappiness == MAX_SWAPPINESS)
		swappiness = MAX_SWAPPINESS + 1;

	for_each_evictable_type(type, swappiness) {
		unsigned long seq = min_seq[type], end = seq + MAX_NR_GENS;

		/* Reparenting may leave folios in generations beyond max_seq */
		for (; seq < end; seq++) {
			long size = lruvec_gen_size(lrugen, type, seq,
					sc->reclaim_idx + 1);

			if (seq < max_seq)
				old += size;
			else
				youngest += size;
		}
	}

	/* the vast majority of pages sit in the youngest gen */
	return youngest > old * MAX_NR_GENS;
}

static bool should_run_aging(struct lruvec *lruvec, unsigned long max_seq,
			     struct scan_control *sc, int swappiness)
{
	DEFINE_MIN_SEQ(lruvec);

	/* have to run aging, since eviction is not possible anymore */
	if (evictable_min_seq(min_seq, swappiness) + MIN_NR_GENS > max_seq)
		return true;

	/* try to avoid aging, do gentle reclaim at the default priority */
	if (sc->priority == DEF_PRIORITY)
		return false;

	/* better to run aging even though eviction is still possible */
	if (evictable_min_seq(min_seq, swappiness) + MIN_NR_GENS == max_seq)
		return true;

	/* run aging when folios outside the youngest gen are rare */
	return lru_gen_imbalanced(lruvec, sc, swappiness);
}

static void lru_gen_prepare_scan(struct lruvec *lruvec, struct scan_control *sc,
		struct mem_cgroup *memcg, int swappiness,
		unsigned long nr_to_scan[])
{
	unsigned long total;

	lruvec_evictable_size(lruvec, sc, swappiness, nr_to_scan, sc->reclaim_idx + 1);
	total = nr_to_scan[LRU_GEN_ANON] + nr_to_scan[LRU_GEN_FILE];

	total = apply_proportional_protection(memcg, sc, total);
	total >>= sc->priority;
	lru_gen_balance_scan(lruvec, sc, swappiness, total, nr_to_scan);
}

static bool should_abort_scan(struct lruvec *lruvec, struct scan_control *sc)
{
	int i;

	if (unlikely(sc->proactive && signal_pending(current)))
		return true;

	if (sc->nr_reclaimed >= max(sc->nr_to_reclaim, compact_gap(sc->order)))
		return true;

	/* check the order to exclude compaction-induced reclaim */
	if (!current_is_kswapd() || sc->order)
		return false;

	for (i = 0; i <= sc->reclaim_idx; i++) {
		struct zone *zone = lruvec_pgdat(lruvec)->node_zones + i;
		unsigned long size = kswapd_wmark_pages(zone) + MIN_LRU_BATCH;

		if (managed_zone(zone) && !zone_watermark_ok(zone, 0, size, sc->reclaim_idx, 0))
			return false;
	}

	/* kswapd should abort if all eligible zones are safe */
	return true;
}

static long evict_folio_lists(unsigned long nr_to_scan[], struct lruvec *lruvec,
			     struct scan_control *sc, int swappiness,
			     unsigned long max_batch, bool *drained)
{
	int type;
	unsigned long batch, scanned, total_scanned = 0;

	/*
	 * Scan both types with the given budgets; the caller checks if
	 * reclaim is satisfied after each pass.
	 */
	for (type = LRU_GEN_FILE; type >= LRU_GEN_ANON; type--) {
		if (!nr_to_scan[type])
			continue;

		batch = min(nr_to_scan[type], max_batch);
		scanned = evict_folios(batch, lruvec, sc, type, swappiness);

		if (drained && !scanned)
			*drained = true;
		nr_to_scan[type] -= min(nr_to_scan[type], scanned);
		total_scanned += scanned;
	}

	return total_scanned;
}

/*
 * For future optimizations:
 * 1. Defer try_to_inc_max_seq() to workqueues to reduce latency for memcg
 *    reclaim.
 */
static bool try_to_shrink_lruvec(struct lruvec *lruvec, struct scan_control *sc)
{
	unsigned long nr[ANON_AND_FILE];
	bool need_rotate = false, should_age = false, retried = false;
	int swappiness = get_swappiness(lruvec, sc);
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	bool extreme_swappiness = swappiness <= MIN_SWAPPINESS + 1 ||
				  swappiness >= MAX_SWAPPINESS;

	/* Defer drained aging at extreme swappiness until pressure increases */
	bool allow_drained_age = sc->priority < DEF_PRIORITY &&
		(!extreme_swappiness || sc->priority <= AGING_PRIORITY);

	/*
	 * Proactive reclaim initiated by userspace for anonymous memory only.
	 * SWAPPINESS_ANON_ONLY is set only on the proactive reclaim path, so
	 * warn if it shows up elsewhere. When anon cannot be reclaimed (e.g.
	 * no swap), return 0 to skip the scan entirely, avoiding useless scan
	 * work when there is nothing eligible to reclaim.
	 */
	if (swappiness == SWAPPINESS_ANON_ONLY) {
		WARN_ON_ONCE(!sc->proactive);
		if (!can_reclaim_anon_pages(memcg, lruvec_pgdat(lruvec)->node_id, sc))
			return false;
	}

	lru_gen_prepare_scan(lruvec, sc, memcg, swappiness, nr);

	while (nr[LRU_GEN_ANON] > 0 || nr[LRU_GEN_FILE] > 0) {
		bool drained = false, do_drained_age;
		DEFINE_MAX_SEQ(lruvec);
		unsigned long new_seq;
		long scanned;

		if (mem_cgroup_below_min(sc->target_mem_cgroup, memcg)) {
			need_rotate = true;
			break;
		}

		scanned = evict_folio_lists(nr, lruvec, sc, swappiness, MIN_LRU_BATCH, &drained);

		if (should_abort_scan(lruvec, sc))
			break;

		/*
		 * Root reclaim needs rotation when low on cold folio for better
		 * fairness. Cgroup reclaim gets fairness from the iterator.
		 */
		if (root_reclaim(sc) && should_age)
			break;

		/*
		 * Allow drained aging only once per invocation and skip it if
		 * max_seq advanced concurrently during eviction
		 */
		new_seq = READ_ONCE(lruvec->lrugen.max_seq);
		do_drained_age = drained && allow_drained_age && max_seq == new_seq;
		allow_drained_age &= !do_drained_age;
		if (do_drained_age || should_run_aging(lruvec, new_seq, sc, swappiness)) {
			trace_mm_mglru_aging(lruvec, sc, swappiness);
			if (try_to_inc_max_seq(lruvec, new_seq, swappiness, false))
				need_rotate = true;
			should_age = true;
		}

		if (!scanned) {
			/* Retry once if aging advanced max_seq */
			if (retried || max_seq == READ_ONCE(lruvec->lrugen.max_seq))
				break;
			retried = true;
		}

		cond_resched();
	}

	return need_rotate;
}

static int shrink_one(struct lruvec *lruvec, struct scan_control *sc)
{
	bool need_rotate;
	unsigned long scanned = sc->nr_scanned;
	unsigned long reclaimed = sc->nr_reclaimed;
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	/*
	 * For kswapd, mem_cgroup_calculate_protection() has already
	 * been called during the top-down cgroup traversal.
	 */
	if (!current_is_kswapd())
		mem_cgroup_calculate_protection_path(NULL, memcg);

	if (mem_cgroup_below_min(NULL, memcg))
		return MEMCG_LRU_YOUNG;

	if (mem_cgroup_below_low(NULL, memcg)) {
		/* see the comment on MEMCG_NR_GENS */
		if (READ_ONCE(lruvec->lrugen.seg) != MEMCG_LRU_TAIL)
			return MEMCG_LRU_TAIL;

		memcg_memory_event(memcg, MEMCG_LOW);
	}

	need_rotate = try_to_shrink_lruvec(lruvec, sc);

	shrink_slab(sc->gfp_mask, pgdat->node_id, memcg, sc->priority);

	if (!sc->proactive)
		vmpressure(sc->gfp_mask, sc->order, memcg, false,
			   sc->nr_scanned - scanned, sc->nr_reclaimed - reclaimed);

	flush_reclaim_state(sc);

	if (need_rotate)
		return MEMCG_LRU_YOUNG;

	if (lruvec_is_sizable(lruvec, sc, sc->reclaim_idx + 1))
		return 0;

	/* one retry if too small */
	return READ_ONCE(lruvec->lrugen.seg) != MEMCG_LRU_TAIL ?
	       MEMCG_LRU_TAIL : MEMCG_LRU_YOUNG;
}

static void shrink_many(struct pglist_data *pgdat, struct scan_control *sc)
{
	int op;
	int gen;
	int bin;
	int first_bin;
	struct lruvec *lruvec;
	struct lru_gen_folio *lrugen;
	struct mem_cgroup *memcg;
	struct hlist_nulls_node *pos;

	gen = get_memcg_gen(READ_ONCE(pgdat->memcg_lru.seq));
	bin = first_bin = get_random_u32_below(MEMCG_NR_BINS);
restart:
	/* Yield between bins/retries that contain only skipped entries. */
	cond_resched_tasks_rcu_qs();

	op = 0;
	memcg = NULL;

	rcu_read_lock();

	hlist_nulls_for_each_entry_rcu(lrugen, pos, &pgdat->memcg_lru.fifo[gen][bin], list) {
		if (op) {
			lru_gen_rotate_memcg(lruvec, op);
			op = 0;
		}

		mem_cgroup_put(memcg);
		memcg = NULL;

		if (gen != READ_ONCE(lrugen->gen))
			continue;

		lruvec = container_of(lrugen, struct lruvec, lrugen);
		memcg = lruvec_memcg(lruvec);

		if (!mem_cgroup_tryget(memcg)) {
			lru_gen_release_memcg(memcg);
			memcg = NULL;
			continue;
		}

		rcu_read_unlock();

		op = shrink_one(lruvec, sc);

		/*
		 * Empty or protected memcgs can bypass the
		 * rescheduling points in page reclaim.  The memcg
		 * reference pins our cursor while we yield outside
		 * the RCU read-side critical section.
		 */
		cond_resched_tasks_rcu_qs();

		rcu_read_lock();

		if (should_abort_scan(lruvec, sc))
			break;
	}

	rcu_read_unlock();

	if (op)
		lru_gen_rotate_memcg(lruvec, op);

	mem_cgroup_put(memcg);

	if (!is_a_nulls(pos))
		return;

	/* restart if raced with lru_gen_rotate_memcg() */
	if (gen != get_nulls_value(pos))
		goto restart;

	/* try the rest of the bins of the current generation */
	bin = get_memcg_bin(bin + 1);
	if (bin != first_bin)
		goto restart;
}

void lru_gen_shrink_lruvec(struct lruvec *lruvec, struct scan_control *sc)
{
	struct blk_plug plug;

	VM_WARN_ON_ONCE(root_reclaim(sc));
	VM_WARN_ON_ONCE(!sc->may_writepage || !sc->may_unmap);

	lru_add_drain();

	blk_start_plug(&plug);

	set_mm_walk(NULL, sc->proactive);

	if (try_to_shrink_lruvec(lruvec, sc))
		lru_gen_rotate_memcg(lruvec, MEMCG_LRU_YOUNG);

	clear_mm_walk();

	blk_finish_plug(&plug);
}

void lru_gen_shrink_node(struct pglist_data *pgdat, struct scan_control *sc)
{
	struct blk_plug plug;
	unsigned long scanned = sc->nr_scanned;
	unsigned long reclaimed = sc->nr_reclaimed;

	VM_WARN_ON_ONCE(!root_reclaim(sc));

	/*
	 * Unmapped clean folios are already prioritized. Scanning for more of
	 * them is likely futile and can cause high reclaim latency when there
	 * is a large number of memcgs.
	 */
	if (!sc->may_writepage || !sc->may_unmap)
		goto done;

	lru_add_drain();

	blk_start_plug(&plug);

	set_mm_walk(pgdat, sc->proactive);

	set_initial_priority(pgdat, sc);

	if (current_is_kswapd())
		sc->nr_reclaimed = 0;

	if (mem_cgroup_disabled())
		shrink_one(mem_cgroup_lruvec(NULL, pgdat), sc);
	else
		shrink_many(pgdat, sc);

	if (current_is_kswapd())
		sc->nr_reclaimed += reclaimed;

	clear_mm_walk();

	blk_finish_plug(&plug);

	/* Record the subtree's reclaim efficiency */
	if (!sc->proactive)
		vmpressure(sc->gfp_mask, sc->order, sc->target_mem_cgroup, true,
			   sc->nr_scanned - scanned, sc->nr_reclaimed - reclaimed);
done:
	if (sc->nr_reclaimed > reclaimed)
		kswapd_try_clear_hopeless(pgdat, sc->order, sc->reclaim_idx);
}

/******************************************************************************
 *                          state change
 ******************************************************************************/

static bool __maybe_unused state_is_valid(struct lruvec *lruvec)
{
	struct lru_gen_folio *lrugen = &lruvec->lrugen;

	if (lrugen->enabled) {
		enum lru_list lru;

		for_each_evictable_lru(lru) {
			if (!list_empty(&lruvec->lists[lru]))
				return false;
		}
	} else {
		int gen, type, zone;

		for_each_gen_type_zone(gen, type, zone) {
			if (!list_empty(&lrugen->folios[gen][type][zone]))
				return false;
		}
	}

	return true;
}

static bool fill_evictable(struct lruvec *lruvec)
{
	enum lru_list lru;
	int remaining = MIN_LRU_BATCH;

	for_each_evictable_lru(lru) {
		int type = is_file_lru(lru);
		bool active = is_active_lru(lru);
		struct list_head *head = &lruvec->lists[lru];

		while (!list_empty(head)) {
			bool success;
			struct folio *folio;
			unsigned long max_seq;

			/*
			 * lru_gen_add_folio() uses list_add_tail() rather
			 * than list_add() when tail is true.  Match
			 * its ordering to avoid cold/hot inversion.
			 */
			if (active)
				folio = lru_to_folio(head);
			else
				folio = list_first_entry(head, struct folio, lru);

			VM_WARN_ON_ONCE_FOLIO(folio_test_unevictable(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_test_active(folio) != active, folio);
			VM_WARN_ON_ONCE_FOLIO(folio_is_file_lru(folio) != type, folio);
			VM_WARN_ON_ONCE_FOLIO(folio_lru_gen(folio) != -1, folio);

			lruvec_del_folio(lruvec, folio);
			/* inactive folios go to the tail of the oldest gen */
			max_seq = active ? MAX_SEQ_UNBOUNDED :
				  READ_ONCE(lruvec->lrugen.min_seq[type]);
			success = lru_gen_add_folio(lruvec, folio, MIN_SEQ_UNBOUNDED,
						    max_seq, !active);
			VM_WARN_ON_ONCE(!success);

			if (!--remaining)
				return false;
		}
	}

	return true;
}

static bool drain_evictable(struct lruvec *lruvec)
{
	int gen, type, zone;
	int remaining = MIN_LRU_BATCH;

	for_each_gen_type_zone(gen, type, zone) {
		struct list_head *head = &lruvec->lrugen.folios[gen][type][zone];

		while (!list_empty(head)) {
			bool success;
			struct folio *folio = lru_to_folio(head);

			VM_WARN_ON_ONCE_FOLIO(folio_test_unevictable(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_test_active(folio), folio);
			VM_WARN_ON_ONCE_FOLIO(folio_is_file_lru(folio) != type, folio);
			VM_WARN_ON_ONCE_FOLIO(folio_zonenum(folio) != zone, folio);

			success = lru_gen_del_folio(lruvec, folio, false);
			VM_WARN_ON_ONCE(!success);
			lruvec_add_folio(lruvec, folio);

			if (!--remaining)
				return false;
		}
	}

	return true;
}

static void lru_gen_change_state(bool enabled)
{
	static DEFINE_MUTEX(state_mutex);

	struct mem_cgroup *memcg;

	cgroup_lock();
	cpus_read_lock();
	get_online_mems();
	mutex_lock(&state_mutex);

	if (enabled == lru_gen_enabled())
		goto unlock;

	static_branch_enable_cpuslocked(&lru_switch);

	if (enabled)
		static_branch_enable_cpuslocked(&lru_gen_caps[LRU_GEN_CORE]);
	else
		static_branch_disable_cpuslocked(&lru_gen_caps[LRU_GEN_CORE]);

	memcg = mem_cgroup_iter(NULL, NULL, NULL);
	do {
		int nid;

		for_each_node(nid) {
			struct lruvec *lruvec = mem_cgroup_lruvec(memcg, NODE_DATA(nid));

			lruvec_lock_irq(lruvec);

			VM_WARN_ON_ONCE(!seq_is_valid(lruvec));
			VM_WARN_ON_ONCE(!state_is_valid(lruvec));

			lruvec->lrugen.enabled = enabled;

			while (!(enabled ? fill_evictable(lruvec) : drain_evictable(lruvec))) {
				lruvec_unlock_irq(lruvec);
				cond_resched();
				lruvec_lock_irq(lruvec);
			}

			lruvec_unlock_irq(lruvec);
		}

		cond_resched();
	} while ((memcg = mem_cgroup_iter(NULL, memcg, NULL)));

	static_branch_disable_cpuslocked(&lru_switch);

unlock:
	mutex_unlock(&state_mutex);
	put_online_mems();
	cpus_read_unlock();
	cgroup_unlock();
}

/******************************************************************************
 *                          sysfs interface
 ******************************************************************************/

static ssize_t min_ttl_ms_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", jiffies_to_msecs(READ_ONCE(lru_gen_min_ttl)));
}

/* see Documentation/admin-guide/mm/multigen_lru.rst for details */
static ssize_t min_ttl_ms_store(struct kobject *kobj, struct kobj_attribute *attr,
				const char *buf, size_t len)
{
	unsigned int msecs;

	if (kstrtouint(buf, 0, &msecs))
		return -EINVAL;

	WRITE_ONCE(lru_gen_min_ttl, msecs_to_jiffies(msecs));

	return len;
}

static struct kobj_attribute lru_gen_min_ttl_attr = __ATTR_RW(min_ttl_ms);

static ssize_t enabled_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned int caps = 0;

	if (get_cap(LRU_GEN_CORE))
		caps |= BIT(LRU_GEN_CORE);

	if (should_walk_mmu())
		caps |= BIT(LRU_GEN_MM_WALK);

	if (should_clear_pmd_young())
		caps |= BIT(LRU_GEN_NONLEAF_YOUNG);

	return sysfs_emit(buf, "0x%04x\n", caps);
}

/* see Documentation/admin-guide/mm/multigen_lru.rst for details */
static ssize_t enabled_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t len)
{
	int i;
	unsigned int caps;

	if (tolower(*buf) == 'n')
		caps = 0;
	else if (tolower(*buf) == 'y')
		caps = -1;
	else if (kstrtouint(buf, 0, &caps))
		return -EINVAL;

	for (i = 0; i < NR_LRU_GEN_CAPS; i++) {
		bool enabled = caps & BIT(i);

		if (i == LRU_GEN_CORE)
			lru_gen_change_state(enabled);
		else if (enabled)
			static_branch_enable(&lru_gen_caps[i]);
		else
			static_branch_disable(&lru_gen_caps[i]);
	}

	return len;
}

static struct kobj_attribute lru_gen_enabled_attr = __ATTR_RW(enabled);

static struct attribute *lru_gen_attrs[] = {
	&lru_gen_min_ttl_attr.attr,
	&lru_gen_enabled_attr.attr,
	NULL
};

static const struct attribute_group lru_gen_attr_group = {
	.name = "lru_gen",
	.attrs = lru_gen_attrs,
};

/******************************************************************************
 *                          debugfs interface
 ******************************************************************************/

static void *lru_gen_seq_start(struct seq_file *m, loff_t *pos)
{
	struct mem_cgroup *memcg;
	loff_t nr_to_skip = *pos;

	m->private = kvmalloc(PATH_MAX, GFP_KERNEL);
	if (!m->private)
		return ERR_PTR(-ENOMEM);

	memcg = mem_cgroup_iter(NULL, NULL, NULL);
	do {
		int nid;

		for_each_node_state(nid, N_MEMORY) {
			if (!nr_to_skip--)
				return mem_cgroup_lruvec(memcg, NODE_DATA(nid));
		}
	} while ((memcg = mem_cgroup_iter(NULL, memcg, NULL)));

	return NULL;
}

static void lru_gen_seq_stop(struct seq_file *m, void *v)
{
	if (!IS_ERR_OR_NULL(v))
		mem_cgroup_iter_break(NULL, lruvec_memcg(v));

	kvfree(m->private);
	m->private = NULL;
}

static void *lru_gen_seq_next(struct seq_file *m, void *v, loff_t *pos)
{
	int nid = lruvec_pgdat(v)->node_id;
	struct mem_cgroup *memcg = lruvec_memcg(v);

	++*pos;

	nid = next_memory_node(nid);
	if (nid == MAX_NUMNODES) {
		memcg = mem_cgroup_iter(NULL, memcg, NULL);
		if (!memcg)
			return NULL;

		nid = first_memory_node;
	}

	return mem_cgroup_lruvec(memcg, NODE_DATA(nid));
}

static void lru_gen_seq_show_full(struct seq_file *m, struct lruvec *lruvec,
				  unsigned long max_seq, unsigned long *min_seq,
				  unsigned long seq)
{
	int i;
	int type, tier;
	int hist = lru_hist_from_seq(seq);
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

	for (tier = 0; tier < MAX_NR_TIERS; tier++) {
		seq_printf(m, "            %10d", tier);
		for (type = 0; type < ANON_AND_FILE; type++) {
			const char *s = "xxx";
			unsigned long n[3] = {};

			if (seq == max_seq) {
				s = "RTx";
				n[0] = READ_ONCE(lrugen->avg_refaulted[type][tier]);
				n[1] = READ_ONCE(lrugen->avg_total[type][tier]);
			} else if (seq == min_seq[type] || NR_HIST_GENS > 1) {
				s = "rep";
				n[0] = atomic_long_read(&lrugen->refaulted[hist][type][tier]);
				n[1] = atomic_long_read(&lrugen->evicted[hist][type][tier]);
				n[2] = READ_ONCE(lrugen->protected[hist][type][tier]);
			}

			for (i = 0; i < 3; i++)
				seq_printf(m, " %10lu%c", n[i], s[i]);
		}
		seq_putc(m, '\n');
	}

	if (!mm_state)
		return;

	seq_puts(m, "                      ");
	for (i = 0; i < NR_MM_STATS; i++) {
		const char *s = "xxxx";
		unsigned long n = 0;

		if (seq == max_seq && NR_HIST_GENS == 1) {
			s = "TYFA";
			n = READ_ONCE(mm_state->stats[hist][i]);
		} else if (seq != max_seq && NR_HIST_GENS > 1) {
			s = "tyfa";
			n = READ_ONCE(mm_state->stats[hist][i]);
		}

		seq_printf(m, " %10lu%c", n, s[i]);
	}
	seq_putc(m, '\n');
}

/* see Documentation/admin-guide/mm/multigen_lru.rst for details */
static int lru_gen_seq_show(struct seq_file *m, void *v)
{
	unsigned long seq;
	bool full = debugfs_get_aux_num(m->file);
	struct lruvec *lruvec = v;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	int nid = lruvec_pgdat(lruvec)->node_id;
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	DEFINE_MAX_SEQ(lruvec);
	DEFINE_MIN_SEQ(lruvec);

	if (nid == first_memory_node) {
		const char *path = memcg ? m->private : "";

#ifdef CONFIG_MEMCG
		if (memcg)
			cgroup_path(memcg->css.cgroup, m->private, PATH_MAX);
#endif
		seq_printf(m, "memcg %llu %s\n", mem_cgroup_id(memcg), path);
	}

	seq_printf(m, " node %5d\n", nid);

	if (!full)
		seq = evictable_min_seq(min_seq, MAX_SWAPPINESS / 2);
	else if (max_seq >= MAX_NR_GENS)
		seq = max_seq - MAX_NR_GENS + 1;
	else
		seq = 0;

	for (; seq <= max_seq; seq++) {
		int type;
		int gen = lru_gen_from_seq(seq);
		unsigned long birth = READ_ONCE(lruvec->lrugen.timestamps[gen]);

		seq_printf(m, " %10lu %10u", seq, jiffies_to_msecs(jiffies - birth));

		for (type = 0; type < ANON_AND_FILE; type++) {
			char mark = full && seq < min_seq[type] ? 'x' : ' ';

			seq_printf(m, " %10lu%c",
				   lruvec_gen_size(lrugen, type, seq, MAX_NR_ZONES), mark);
		}

		seq_putc(m, '\n');

		if (full)
			lru_gen_seq_show_full(m, lruvec, max_seq, min_seq, seq);
	}

	return 0;
}

static const struct seq_operations lru_gen_seq_ops = {
	.start = lru_gen_seq_start,
	.stop = lru_gen_seq_stop,
	.next = lru_gen_seq_next,
	.show = lru_gen_seq_show,
};

static int run_aging(struct lruvec *lruvec, unsigned long seq,
		     int swappiness, bool force_scan)
{
	DEFINE_MAX_SEQ(lruvec);

	if (seq < max_seq)
		return 0;

	if (seq > max_seq)
		return -EINVAL;

	return try_to_inc_max_seq(lruvec, max_seq, swappiness, force_scan) ? 0 : -EEXIST;
}

static int run_eviction(struct lruvec *lruvec, unsigned long seq, struct scan_control *sc,
			int swappiness, unsigned long nr_to_reclaim)
{
	DEFINE_MAX_SEQ(lruvec);
	unsigned long nr_to_scan[ANON_AND_FILE];

	if (seq + MIN_NR_GENS > max_seq)
		return -EINVAL;

	sc->nr_reclaimed = 0;

	while (!signal_pending(current)) {
		DEFINE_MIN_SEQ(lruvec);

		if (seq < evictable_min_seq(min_seq, swappiness))
			return 0;

		if (sc->nr_reclaimed >= nr_to_reclaim)
			return 0;

		lruvec_evictable_size(lruvec, sc, swappiness, nr_to_scan, sc->reclaim_idx + 1);
		lru_gen_balance_scan(lruvec, sc, swappiness,
				     nr_to_reclaim - sc->nr_reclaimed, nr_to_scan);

		if (!evict_folio_lists(nr_to_scan, lruvec, sc, swappiness, MAX_LRU_BATCH, NULL))
			return 0;

		cond_resched();
	}

	return -EINTR;
}

static int run_cmd(char cmd, u64 memcg_id, int nid, unsigned long seq,
		   struct scan_control *sc, int swappiness, unsigned long opt)
{
	struct lruvec *lruvec;
	int err = -EINVAL;
	struct mem_cgroup *memcg = NULL;

	if (nid < 0 || nid >= MAX_NUMNODES || !node_state(nid, N_MEMORY))
		return -EINVAL;

	if (!mem_cgroup_disabled()) {
		memcg = mem_cgroup_get_from_id(memcg_id);
		if (!memcg)
			return -EINVAL;
	}

	if (memcg_id != mem_cgroup_id(memcg))
		goto done;

	sc->target_mem_cgroup = memcg;
	lruvec = mem_cgroup_lruvec(memcg, NODE_DATA(nid));

	if (swappiness < MIN_SWAPPINESS)
		swappiness = get_swappiness(lruvec, sc);
	else if (swappiness > SWAPPINESS_ANON_ONLY)
		goto done;

	switch (cmd) {
	case '+':
		err = run_aging(lruvec, seq, swappiness, opt);
		break;
	case '-':
		err = run_eviction(lruvec, seq, sc, swappiness, opt);
		break;
	}
done:
	mem_cgroup_put(memcg);

	return err;
}

/* see Documentation/admin-guide/mm/multigen_lru.rst for details */
static ssize_t lru_gen_seq_write(struct file *file, const char __user *src,
				 size_t len, loff_t *pos)
{
	void *buf;
	char *cur, *next;
	unsigned int flags;
	struct blk_plug plug;
	int err = -EINVAL;
	struct scan_control sc = {
		.may_writepage = true,
		.may_unmap = true,
		.may_swap = true,
		.priority = DEF_PRIORITY,
		.reclaim_idx = MAX_NR_ZONES - 1,
		.gfp_mask = GFP_KERNEL,
		.proactive = true,
	};

	buf = kvmalloc(len + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	if (copy_from_user(buf, src, len)) {
		kvfree(buf);
		return -EFAULT;
	}

	set_task_reclaim_state(current, &sc.reclaim_state);
	flags = memalloc_noreclaim_save();
	blk_start_plug(&plug);
	if (!set_mm_walk(NULL, true)) {
		err = -ENOMEM;
		goto done;
	}

	next = buf;
	next[len] = '\0';

	while ((cur = strsep(&next, ",;\n"))) {
		int n;
		int end;
		char cmd, swap_string[5];
		u64 memcg_id;
		unsigned int nid;
		unsigned long seq;
		unsigned int swappiness;
		unsigned long opt = -1;

		cur = skip_spaces(cur);
		if (!*cur)
			continue;

		n = sscanf(cur, "%c %llu %u %lu %n %4s %n %lu %n", &cmd, &memcg_id, &nid,
			   &seq, &end, swap_string, &end, &opt, &end);
		if (n < 4 || cur[end]) {
			err = -EINVAL;
			break;
		}

		if (n == 4) {
			swappiness = -1;
		} else if (!strcmp("max", swap_string)) {
			/* set by userspace for anonymous memory only */
			swappiness = SWAPPINESS_ANON_ONLY;
		} else {
			err = kstrtouint(swap_string, 0, &swappiness);
			if (err)
				break;
		}

		err = run_cmd(cmd, memcg_id, nid, seq, &sc, swappiness, opt);
		if (err)
			break;
	}
done:
	clear_mm_walk();
	blk_finish_plug(&plug);
	memalloc_noreclaim_restore(flags);
	set_task_reclaim_state(current, NULL);

	kvfree(buf);

	return err ? : len;
}

static int lru_gen_seq_open(struct inode *inode, struct file *file)
{
	return seq_open(file, &lru_gen_seq_ops);
}

static const struct file_operations lru_gen_rw_fops = {
	.open = lru_gen_seq_open,
	.read = seq_read,
	.write = lru_gen_seq_write,
	.llseek = seq_lseek,
	.release = seq_release,
};

static const struct file_operations lru_gen_ro_fops = {
	.open = lru_gen_seq_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release,
};

/******************************************************************************
 *                          initialization
 ******************************************************************************/

void lru_gen_init_pgdat(struct pglist_data *pgdat)
{
	int i, j;

	spin_lock_init(&pgdat->memcg_lru.lock);

	for (i = 0; i < MEMCG_NR_GENS; i++) {
		for (j = 0; j < MEMCG_NR_BINS; j++) {
			INIT_HLIST_NULLS_HEAD(&pgdat->memcg_lru.fifo[i][j], i);
			pgdat->memcg_lru.tail[i][j] = NULL;
		}
	}
}

void lru_gen_init_lruvec(struct lruvec *lruvec)
{
	int i;
	int gen, type, zone;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;
	struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

	lrugen->max_seq = MIN_NR_GENS + 1;
	lrugen->enabled = lru_gen_enabled();

	for (i = 0; i <= MIN_NR_GENS + 1; i++)
		lrugen->timestamps[i] = jiffies;

	for_each_gen_type_zone(gen, type, zone)
		INIT_LIST_HEAD(&lrugen->folios[gen][type][zone]);

	if (mm_state)
		mm_state->seq = MIN_NR_GENS;
}

#ifdef CONFIG_MEMCG

void lru_gen_init_memcg(struct mem_cgroup *memcg)
{
	struct lru_gen_mm_list *mm_list = get_mm_list(memcg);

	if (!mm_list)
		return;

	INIT_LIST_HEAD(&mm_list->fifo);
	spin_lock_init(&mm_list->lock);
}

void lru_gen_exit_memcg(struct mem_cgroup *memcg)
{
	int i;
	int nid;
	struct lru_gen_mm_list *mm_list = get_mm_list(memcg);

	VM_WARN_ON_ONCE(mm_list && !list_empty(&mm_list->fifo));

	for_each_node(nid) {
		struct lruvec *lruvec = mem_cgroup_lruvec(memcg, NODE_DATA(nid));
		struct lru_gen_mm_state *mm_state = get_mm_state(lruvec);

		VM_WARN_ON_ONCE(memchr_inv(lruvec->lrugen.nr_pages, 0,
					   sizeof(lruvec->lrugen.nr_pages)));

		lruvec->lrugen.list.next = LIST_POISON1;

		if (!mm_state)
			continue;

		for (i = 0; i < NR_BLOOM_FILTERS; i++) {
			bitmap_free(mm_state->filters[i]);
			mm_state->filters[i] = NULL;
		}
	}
}

#endif /* CONFIG_MEMCG */

static int __init init_lru_gen(void)
{
	BUILD_BUG_ON(MIN_NR_GENS + 1 >= MAX_NR_GENS);
	BUILD_BUG_ON(BIT(LRU_GEN_WIDTH) <= MAX_NR_GENS);

	if (sysfs_create_group(mm_kobj, &lru_gen_attr_group))
		pr_err("lru_gen: failed to create sysfs group\n");

	debugfs_create_file_aux_num("lru_gen", 0644, NULL, NULL, false,
				    &lru_gen_rw_fops);
	debugfs_create_file_aux_num("lru_gen_full", 0444, NULL, NULL, true,
				    &lru_gen_ro_fops);

	return 0;
};
late_initcall(init_lru_gen);
