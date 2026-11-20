/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA internals shared by mm/pisa-*.c. */
#ifndef _MM_PISA_PRIV_H
#define _MM_PISA_PRIV_H

#include <linux/moduleparam.h>
#include <linux/pisa-iommu.h>
#include <linux/pisa-mm.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "pisa."
#include <linux/jiffies.h>
#include <linux/mem_encrypt.h>
#include <linux/nodemask.h>
#include <linux/spinlock.h>
#include <linux/topology.h>
#include <linux/workqueue.h>

struct pisa_pcp;

#ifdef CONFIG_IOMMU_DMA
int iommu_get_dma_cookie(struct iommu_domain *domain);
void iommu_put_dma_cookie(struct iommu_domain *domain);
#endif

#ifdef CONFIG_PISA

/* Number of order-@order blocks in one PISA page. */
#define PISA_BLOCKS(order)	(1U << (PISA_ORDER - (order)))

/*
 * Locking (disjoint groups; locks in different groups do not nest):
 *
 * 1. Allocators (mm/pisa-alloc.c, mm/pisa-node.c):
 *    pisa_allocs_lock (rwlock) -> pcp->lock (spinlock) -> pa->lock (spinlock)
 *    pisa_nodes[].lock (spinlock): leaf lock over a node's reservoir.
 *
 * 2. Metadata tables (mm/pisa-meta.c):
 *    pisa_meta_mutex (mutex): init and hotplug page-table population.
 *    pisa_slot_lock (spinlock): slot allocation and @pisa_meta_array PTE install.
 *
 * 3. IOMMU domains (drivers/iommu/pisa-map.c):
 *    pisa_srcu -> pisa_domains_lock (spinlock, leaf over pisa_domains[]).
 *    pisa_domains[].map_lock (spinlock): standalone per-domain iommu_map() lock.
 */

/*
 * Value of @meta->on_list: low bits select the target list in @pa, and
 * PISA_LIST_SPARSE selects tail (list_move_tail) vs head (list_move).
 */
enum {
	PISA_LIST_NONE		= 0,		/* not on an allocator list */
	PISA_LIST_FULL		= BIT(0),	/* on @pa->full (0 free blocks) */
	PISA_LIST_IDLE		= BIT(1),	/* on @pa->idle (all blocks free) */
	PISA_LIST_CLEAN		= BIT(2),	/* on @pa->partial */
	PISA_LIST_DIRTY		= BIT(3),	/* on @pa->partial_dirty */
	PISA_LIST_MASK		= 0xf,
	PISA_LIST_SPARSE	= BIT(4),	/* tail: list_move_tail() */
	PISA_LIST_HOLD		= BIT(5),	/* parked on @pa->full by compaction */
};

/* Publish meta->flags into the pfn2slot array. */
static inline void pisa_pfn2slot_update(const struct pisa_meta *meta)
{
	u32 entry = ((meta->slot + 1) << _PISA_SLOT_SHIFT) |
		    (READ_ONCE(meta->flags) & _PISA_FLAGS_MASK);

	/* Pairs with smp_load_acquire() in pisa_pfn_flags(). */
	smp_store_release(&pisa_pfn2slot[meta->base_pfn >> PISA_ORDER], entry);
}

/*
 * Atomic, because pisa_quarantine_page() sets PISA_QUARANTINED concurrently.
 * PISA_ACTIVE and PISA_DECRYPTED, the only flags read from @pisa_pfn2slot,
 * have one writer at a time, so the copy published below cannot go backwards.
 */
static inline void pisa_meta_set_flags(struct pisa_meta *meta, unsigned long mask)
{
	set_mask_bits(&meta->flags, 0, mask);
	pisa_pfn2slot_update(meta);
}

static inline void pisa_meta_clear_flags(struct pisa_meta *meta, unsigned long mask)
{
	set_mask_bits(&meta->flags, mask, 0);
	pisa_pfn2slot_update(meta);
}

static inline unsigned int pisa_meta_avail(const struct pisa_meta *meta)
{
	return meta->nr_clean + meta->nr_dirty;
}

#define pisa_stat_add(var, val)		((var) += (val))
#define pisa_stat_inc(var)		pisa_stat_add(var, 1)
#define pisa_stat_dec(var)		pisa_stat_add(var, -1)
#define pisa_stat_read(var)		READ_ONCE(var)

#define pisa_stat_atomic_add(var, val)	atomic64_add(val, &(var))
#define pisa_stat_atomic_inc(var)	atomic64_inc(&(var))
#define pisa_stat_atomic_read(var)	atomic64_read(&(var))

/* Per-allocator statistics, see pisa_allocs_show(). */
struct pisa_alloc_stats {
	/* Updated under @pa->lock. */
	u64		page_alloc;	/* PISA pages allocated */
	u64		block_alloc;	/* block allocations satisfied */
	u64		block_free;	/* block frees recycled */
	u64		block_scrub;	/* dirty blocks zeroed by scrubber */
	u64		numa_mismatch;	/* blocks from non-target NUMA node */
	u64		alloc_kd;	/* sleepable non-zeroing */
	u64		alloc_kc;	/* sleepable zeroing from clean_bitmap */
	u64		alloc_ks;	/* sleepable zeroing inline */
	u64		alloc_ad;	/* atomic non-zeroing */
	u64		alloc_ac;	/* atomic zeroing from clean_bitmap */
	u64		alloc_as;	/* atomic zeroing inline */

	/* Updated without @pa->lock (e.g. pisa_alloc_split_page()). */
	atomic64_t	page_free;		/* PISA pages released to buddy */
	atomic64_t	fail_backoff;		/* skipped due to atomic backoff */
	atomic64_t	fail_budget;		/* refused by pisa_max_pages */
	atomic64_t	fail_nomem;		/* buddy allocation failed */
	atomic64_t	fail_split;		/* split_page_compound() failed */
	atomic64_t	block_alloc_fail;	/* failed on empty allocator */
	atomic64_t	fail_gfp;		/* declined unsupported GFP */
};

/* Allocator managing blocks of a fixed order, carved from PISA pages. */
struct pisa_alloc {
	/* First cacheline: hot fields touched on block alloc and free. */
	spinlock_t		lock;
	u8			order;		/* block order (<= PISA_ORDER) */
	u8			prot;		/* IOMMU_READ and/or IOMMU_WRITE */
	struct pisa_pcp __percpu *pcp;
	struct list_head	partial;	/* partial pages with nr_clean > 0 */
	struct list_head	partial_dirty;	/* partial pages with nr_clean == 0 */
	struct list_head	idle;		/* completely free PISA pages */
	struct list_head	full;		/* PISA pages with 0 free blocks */
	unsigned int		num_idle_pages;
	unsigned int		max_idle_pages;
	unsigned int		scrub_demand;	/* dirty blocks zeroed inline */
	unsigned long		idle_jiffies;	/* last change of @idle at/above @max_idle_pages */
	unsigned long		blocks_in_use;	/* blocks handed out and not yet freed */
	/* Cold. */
	int			nid;		/* home NUMA node */
	struct list_head	node;		/* node in pisa_allocs */
	char			name[48];
	struct pisa_alloc_stats	stats;
} ____cacheline_aligned;

/* Active non-idle PISA pages held by @pa, for soft compaction checks. */
static inline long pisa_alloc_held_pages(const struct pisa_alloc *pa)
{
	return (long)(READ_ONCE(pa->stats.page_alloc) -
		      atomic64_read(&pa->stats.page_free)) -
	       READ_ONCE(pa->num_idle_pages);
}

/* Max block order for predefined per-node allocators in pisa_node.pa[][]. */
#define PISA_MAX_ALLOC_ORDER	3U

/* Per-NUMA-node PISA state. */
struct pisa_node {
	unsigned long		next_alloc;	/* atomic alloc backoff jiffies */
	struct pisa_alloc	*pa[2][PISA_MAX_ALLOC_ORDER + 1]; /* [0]=RW, [1]=RO */
	struct pisa_alloc	*slab_pa[PISA_MAX_ALLOC_ORDER + 1]; /* SLAB_CACHE_PISA_RO */
	struct pisa_alloc	*user_pa[3];	/* user/page-cache allocators by dir */

	spinlock_t		lock;		/* protects @pages and @nr_pages */
	unsigned int		nr_pages;	/* entries in @pages */
	unsigned int		scrub_dir;	/* round-robin user_pa scrub index */
	struct list_head	pages;		/* reservoir */
	unsigned long		flags;		/* PISA_NODE_* requests */
	struct work_struct	work;		/* refill/trim/scrub, on this node */
	struct {
		u64		hit;		/* requests for this node it served */
		u64		refill;		/* PISA pages added by the refill */
		u64		refill_err;	/* refill allocations that failed */
		u64		trim;		/* PISA pages released by the trim */
		atomic64_t	miss;		/* requests that found it empty */
	} stats;
} ____cacheline_aligned_in_smp;

/* Global reclaim and shrinker statistics, see pisa_allocs_show(). */
struct pisa_reclaim_stats {
	/* Updated by singleton pisa_reclaim_work. */
	u64		reclaim_run;	/* pisa_reclaim_work_fn() runs */
	u64		reclaim_pages;	/* PISA pages it released */

	/* Updated locklessly. */
	atomic64_t	shrink_scan;	/* pisa_shrink_scan() calls */
	atomic64_t	pte_pages_res;	/* PTE pages taken from the reservoirs */
	atomic64_t	pte_pages_idle;	/* PTE pages taken from idle allocators */
	atomic64_t	quarantined;	/* PISA pages quarantined */
};

extern struct pisa_reclaim_stats pisa_reclaim_stats;

/* Per-NUMA-node PISA state (ring/TX/user allocators, reservoir). */
extern struct pisa_node pisa_nodes[MAX_NUMNODES];

int pisa_meta_ensure_pfn(unsigned long pfn, bool can_block);
void pisa_slots_configure(void);

/* Default global cap: 1/8 of RAM, at least 16 PISA pages. */
static inline unsigned long pisa_default_max_pages(void)
{
	return max(totalram_pages() >> (PISA_ORDER + 3), 16UL);
}

static inline unsigned long pisa_meta_to_pfn(const struct pisa_meta *meta)
{
	return meta->base_pfn;
}

static inline struct page *pisa_meta_to_page(const struct pisa_meta *meta)
{
	return pfn_to_page(pisa_meta_to_pfn(meta));
}

void pisa_slot_free(struct pisa_meta *meta);

struct shrink_control;
struct shrinker;
#if IS_ENABLED(CONFIG_KUNIT)
unsigned long pisa_shrink_scan(struct shrinker *shrink, struct shrink_control *sc);
void *__pisa_alloc_map_coherent(struct device *dev, struct iommu_domain *domain,
				size_t size, dma_addr_t *dma_handle, gfp_t gfp,
				unsigned long attrs);
#endif

/* Global PISA page budget across all allocators and per-node reservoirs. */
extern atomic_long_t pisa_nr_pages;
extern unsigned long pisa_max_pages;

static inline int pisa_sanitize_nid(int nid)
{
	if ((unsigned int)nid >= MAX_NUMNODES || !node_state(nid, N_MEMORY))
		nid = numa_mem_id();
	if (!node_state(nid, N_MEMORY))
		nid = first_memory_node;
	return nid;
}

/* Return the predefined per-node allocator for (@nid, @order, @read_only), or NULL. */
static inline struct pisa_alloc *pisa_node_pa(int nid, unsigned int order, bool read_only)
{
	return order > PISA_MAX_ALLOC_ORDER ? NULL :
	       pisa_nodes[pisa_sanitize_nid(nid)].pa[read_only][order];
}

static inline void pisa_alloc_backoff(struct pisa_node *node, bool can_block)
{
	if (!can_block)
		WRITE_ONCE(node->next_alloc, jiffies + DIV_ROUND_UP(HZ, 100));
}

bool pisa_want_decrypt(void);
bool pisa_cc_unsupported(void);

/* pisa-alloc.c, also used by the per-node code in pisa-node.c */
struct pisa_alloc *pisa_alloc_create(int nid, unsigned int order, enum dma_data_direction dir);
__printf(2, 3)
void pisa_alloc_set_name(struct pisa_alloc *pa, const char *fmt, ...);
__printf(6, 7)
struct pisa_alloc *pisa_alloc_ensure(struct pisa_alloc **pap, int nid,
				     unsigned int order, enum dma_data_direction dir,
				     bool pcp, const char *fmt, ...);
#define PISA_PCP_HIGH		64U	/* blocks cached per CPU at most */
int pisa_enable_pcp(struct pisa_alloc *pa);
void pisa_pcp_drain(struct pisa_alloc *pa);
unsigned long pisa_pcp_cached(struct pisa_alloc *pa);
bool pisa_place_meta(struct pisa_meta *meta);
extern struct llist_head pisa_free_list;
extern unsigned int pisa_idle_ms;
void pisa_release_page(struct pisa_meta *meta);
void __pisa_release_page(struct pisa_meta *meta);
unsigned long pisa_alloc_bulk(struct pisa_alloc *pa, gfp_t gfp,
			      unsigned long nr_pages, struct page **page_array, bool frozen);

static inline struct page *pisa_alloc(struct pisa_alloc *pa, gfp_t gfp)
{
	struct page *page = NULL;

	if (pa)
		pisa_alloc_bulk(pa, gfp, 1, &page, false);
	return page;
}

#define PISA_OLD_MS_MAX		100000U
extern unsigned int pisa_target_usage_percent;
extern unsigned int pisa_old_ms;
extern unsigned int pisa_scrub_migrate;
unsigned long pisa_shrink_list(spinlock_t *lock, struct list_head *list,
			       unsigned int *nr, struct list_head *release_list,
			       unsigned long nr_to_scan);
/* Time after which a scrubber run stops and requeues. */
#define PISA_SCRUB_RUN_NS	(50 * NSEC_PER_USEC)
extern unsigned int pisa_scrub_max;
bool pisa_scrub_node(int nid);
bool pisa_user_scrub_node(int nid);

/* pisa-node.c: per-NUMA-node PISA page reservoir and work item */
extern unsigned int pisa_reservoir_max;
void pisa_node_init(void);
void pisa_schedule_reservoir(void);
void pisa_reservoir_prime(void);
void pisa_schedule_scrub(int nid);
void pisa_schedule_scrub_all(void);
struct pisa_meta *pisa_reservoir_pop(int nid, gfp_t gfp, bool decrypt, bool *clean);
unsigned long pisa_reservoir_count(void);
unsigned long pisa_reservoir_shrink(struct list_head *release_list, unsigned long nr_to_scan);

void pisa_reservoir_show(struct seq_file *s);
void pisa_user_show(struct seq_file *s);
void pisa_user_boot_enable(void);

#endif /* CONFIG_PISA */
#endif /* _MM_PISA_PRIV_H */
