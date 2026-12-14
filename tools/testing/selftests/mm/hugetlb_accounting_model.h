/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Pure-userspace reference model and actions for HugeTLB reservation and
 * allocation accounting across a single hstate, subpool, and reservation map.
 *
 * Accounting model: a single hstate is a conserved tree of physical hugepages
 * partitioned into allocated folios and free hugepages, where every free
 * hugepage belongs to exactly one availability bucket:
 *
 *   nr_hugepages  (physical hugepages in this hstate)
 *   |-- allocated  (faulted / fallocated folios currently in use)
 *   `-- free_hugepages  (unallocated folios on hugepage_freelists)
 *       |-- system_available   (unclaimed)
 *       |-- subpool.available  (promised to subpool's min_size)
 *       `-- resv_map.available (promised to mapping, not yet allocated)
 *
 * Global resv_hugepages exposed via sysfs is the promised portion of
 * free_hugepages:
 *
 *   resv_hugepages = free_hugepages - system_available
 *                  = subpool.available + resv_map.available
 */
#ifndef _HUGETLB_ACCOUNTING_MODEL_H
#define _HUGETLB_ACCOUNTING_MODEL_H

#include <errno.h>
#include <linux/kernel.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "kselftest_harness.h"

struct model_subpool {
	long min_hpages;
	long max_hpages;
	/* Unused min_size reserve held by this subpool (spool->rsv_hpages). */
	long available;
	/* Total reservations and allocations used from this subpool. */
	long used;
	/* Allocated folios currently belonging to this subpool. */
	long allocated;
	/* Pinned folios detached from closed/unlinked files on this subpool. */
	long detached_pinned;
	/* True while the hugetlbfs superblock is mounted. */
	bool mounted;
};

struct model_resv_map {
	/* Unconsumed reservations currently held by this mapping/file. */
	long available;
	/* Allocated folios currently owned by this mapping/file. */
	long allocated;
	/* Subset of allocated folios pinned via get_user_pages / vmsplice. */
	long pinned;
	/* True for MAP_SHARED / file mappings, false for MAP_PRIVATE. */
	bool shared;
};

struct model_hstate {
	/* Unclaimed free hugepages not promised to any subpool or resv_map. */
	long system_available;
	/* Total physical hugepages in this hstate (h->nr_huge_pages). */
	long nr_hugepages;
	/* Total allocated folios currently in use in this hstate. */
	long allocated;
	/* Pinned folios from closed mappings with no subpool. */
	long unpooled_detached_pinned;
};

struct model_system_state {
	struct model_resv_map *rm;
	struct model_subpool *spool;
	struct model_hstate *h;
};

static inline long subpool_min_floor(const struct model_subpool *spool)
{
	return spool && spool->min_hpages > 0 ? spool->min_hpages : 0;
}

static inline long model_resv_hugepages(const struct model_system_state *sys)
{
	long subpool_avail = sys->spool ? sys->spool->available : 0;
	long resv_map_avail = sys->rm ? sys->rm->available : 0;

	return subpool_avail + resv_map_avail;
}

static inline long model_free_hugepages(const struct model_system_state *sys)
{
	return sys->h->system_available + model_resv_hugepages(sys);
}

static inline void assert_model_invariants(struct __test_metadata *_metadata,
					   const struct model_system_state *sys)
{
	long subpool_avail = sys->spool ? sys->spool->available : 0;
	long resv_map_avail = sys->rm ? sys->rm->available : 0;
	long total_resv = subpool_avail + resv_map_avail;
	const struct model_hstate *h = sys->h;
	long detached_pinned;
	long subpool_used;
	long total_free;

	ASSERT_GE(h->nr_hugepages, 0L);
	ASSERT_GE(h->system_available, 0L);
	ASSERT_GE(h->allocated, 0L);

	/* Core tree conservation law */
	total_free = sys->h->system_available + total_resv;
	ASSERT_EQ(h->allocated + total_free, h->nr_hugepages);
	ASSERT_LE(total_resv, total_free);

	ASSERT_GE(h->unpooled_detached_pinned, 0L);

	if (sys->spool) {
		const struct model_subpool *spool = sys->spool;
		long floor = subpool_min_floor(spool);

		ASSERT_GE(spool->available, 0L);
		ASSERT_GE(spool->used, 0L);
		ASSERT_GE(spool->allocated, 0L);
		ASSERT_GE(spool->detached_pinned, 0L);
		ASSERT_LE(spool->detached_pinned, spool->allocated);
		ASSERT_LE(spool->allocated, spool->used);
		ASSERT_LE(spool->allocated, h->allocated);

		ASSERT_EQ(spool->available, max(floor - spool->used, 0L));

		if (spool->max_hpages != -1)
			ASSERT_LE(spool->used, spool->max_hpages);
	}

	detached_pinned = h->unpooled_detached_pinned +
			  (sys->spool ? sys->spool->detached_pinned : 0);
	if (sys->rm) {
		ASSERT_GE(sys->rm->available, 0L);
		ASSERT_GE(sys->rm->allocated, 0L);
		ASSERT_GE(sys->rm->pinned, 0L);
		ASSERT_LE(sys->rm->pinned, sys->rm->allocated);
		ASSERT_EQ(sys->rm->allocated + detached_pinned, h->allocated);
	} else {
		ASSERT_EQ(detached_pinned, h->allocated);
	}

	subpool_used = sys->spool ? sys->spool->used : 0;
	ASSERT_LE(subpool_used, resv_map_avail + h->allocated);
}

#define ASSERT_MODEL_INVARIANTS(sys) \
	assert_model_invariants(_metadata, sys)

/* Pull @nr pages of availability from hstate. */
static inline int hstate_take_availability(struct model_hstate *h, long nr)
{
	if (nr == 0)
		return 0;

	if (nr > h->system_available)
		return -ENOMEM;

	h->system_available -= nr;
	return 0;
}

/* Return @nr pages of availability to hstate. */
static inline void hstate_return_availability(struct model_hstate *h, long nr)
{
	if (nr <= 0)
		return;

	h->system_available += nr;
}

/*
 * Return @nr pages of availability upward from a mapping: refill
 * spool->available up to (min_hpages - used), and return any remainder to
 * hstate.
 */
static inline void subpool_return_availability(struct model_hstate *h,
					       struct model_subpool *spool,
					       long nr)
{
	long to_spool = 0;

	if (nr <= 0)
		return;

	if (spool && spool->min_hpages > 0 && spool->used < spool->min_hpages) {
		long limit = spool->min_hpages - spool->used;

		to_spool = min(nr, limit - spool->available);
		spool->available += to_spool;
	}

	hstate_return_availability(h, nr - to_spool);
}

/*
 * Mirrors initial hugepage pool setup (boot hugepages= or writing
 * sysfs nr_hugepages before any subpools or mappings exist).
 */
static inline void init_hstate(struct model_hstate *h, long nr_hugepages)
{
	h->nr_hugepages = nr_hugepages;
	h->system_available = nr_hugepages;
}

static inline int model_init_system_state(struct model_system_state *sys,
					  long nr_hugepages)
{
	memset(sys, 0, sizeof(*sys));
	sys->h = calloc(1, sizeof(*sys->h));
	if (!sys->h)
		return -ENOMEM;

	init_hstate(sys->h, nr_hugepages);
	return 0;
}

/* Mirrors mount -t hugetlbfs -o min_size=...,size=... */
static inline int action_create_subpool(struct model_system_state *sys,
					long min_hpages, long max_hpages)
{
	struct model_subpool *spool;
	long floor;
	int err;

	if (min_hpages == -1 && max_hpages == -1)
		return 0;
	if (min_hpages < -1 || max_hpages < -1)
		return -EINVAL;
	if (min_hpages != -1 && max_hpages != -1 && min_hpages > max_hpages)
		return -EINVAL;
	if (sys->spool)
		return -ENOSPC;

	floor = min_hpages > 0 ? min_hpages : 0;
	err = hstate_take_availability(sys->h, floor);
	if (err)
		return err;

	spool = calloc(1, sizeof(*spool));
	if (!spool) {
		hstate_return_availability(sys->h, floor);
		return -ENOMEM;
	}

	*spool = (struct model_subpool){
		.min_hpages = min_hpages,
		.max_hpages = max_hpages,
		.available = floor,
		.mounted = true,
	};
	sys->spool = spool;

	return 0;
}

static inline void maybe_free_subpool(struct model_system_state *sys,
				      struct model_subpool *spool)
{
	long release;

	if (!spool || spool->mounted)
		return;
	if (spool->used > 0 || spool->detached_pinned > 0)
		return;

	release = spool->available;
	spool->available = 0;
	hstate_return_availability(sys->h, release);

	if (sys->spool == spool)
		sys->spool = NULL;
	free(spool);
}

/* Mirrors unmounting (hugetlbfs_put_super -> hugepage_put_subpool). */
static inline int action_remove_subpool(struct model_system_state *sys)
{
	struct model_subpool *spool = sys->spool;

	if (!spool)
		return 0;
	if (!spool->mounted)
		return -EINVAL;
	if (sys->rm)
		return -EBUSY;

	spool->mounted = false;
	maybe_free_subpool(sys, spool);

	return 0;
}

/* Mirrors opening a hugetlbfs file or creating a resv_map in VMA. */
static inline int __action_create_resv_map(struct model_system_state *sys,
					   bool shared)
{
	struct model_resv_map *rm;

	if (sys->rm)
		return -ENOSPC;

	rm = calloc(1, sizeof(*rm));
	if (!rm)
		return -ENOMEM;

	rm->shared = shared;
	sys->rm = rm;
	return 0;
}

static inline int action_create_resv_map(struct model_system_state *sys)
{
	return __action_create_resv_map(sys, true);
}

static inline int action_create_resv_map_private(struct model_system_state *sys)
{
	return __action_create_resv_map(sys, false);
}

/*
 * Mirrors evict_inode() or hugetlb_vm_op_close(): frees allocated folios and
 * releases unconsumed reservations upward.
 */
static inline int action_destroy_resv_map(struct model_system_state *sys)
{
	struct model_subpool *spool = sys->spool;
	struct model_resv_map *rm = sys->rm;
	long unconsumed_resv;
	long unpinned_alloc;

	if (!rm)
		return -EINVAL;

	sys->rm = NULL;
	unconsumed_resv = rm->available;
	unpinned_alloc = rm->allocated - rm->pinned;
	sys->h->allocated -= unpinned_alloc;
	if (spool) {
		spool->detached_pinned += rm->pinned;
		spool->allocated -= unpinned_alloc;
		spool->used -= unconsumed_resv + unpinned_alloc;
	} else {
		sys->h->unpooled_detached_pinned += rm->pinned;
	}
	free(rm);

	subpool_return_availability(sys->h, spool,
				    unconsumed_resv + unpinned_alloc);
	maybe_free_subpool(sys, spool);

	return 0;
}

/* Mirrors mmap() reserving @nr_pages into @sys->rm (hugetlb_reserve_pages). */
static inline int action_reserve_pages(struct model_system_state *sys,
				       long nr_pages)
{
	struct model_subpool *spool = sys->spool;
	struct model_resv_map *rm = sys->rm;
	long from_spool = 0;
	long from_system;
	int err;

	if (!rm || nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	if (spool && spool->max_hpages != -1 &&
	    nr_pages > spool->max_hpages - spool->used)
		return -ENOMEM;

	if (spool)
		from_spool = min(nr_pages, spool->available);
	from_system = nr_pages - from_spool;

	err = hstate_take_availability(sys->h, from_system);
	if (err)
		return err;

	if (spool) {
		spool->available -= from_spool;
		spool->used += nr_pages;
	}
	rm->available += nr_pages;

	return 0;
}

/* Mirrors partial/full ftruncate() unreserving unfaulted slots. */
static inline int action_unreserve_pages(struct model_system_state *sys,
					 long nr_pages)
{
	struct model_subpool *spool = sys->spool;
	struct model_resv_map *rm = sys->rm;

	if (!rm || nr_pages < 0 || nr_pages > rm->available)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	rm->available -= nr_pages;
	if (spool)
		spool->used -= nr_pages;
	subpool_return_availability(sys->h, spool, nr_pages);

	return 0;
}

/* Mirrors faulting or fallocate()-ing pages already reserved in @sys->rm. */
static inline int action_allocate_reserved_pages(struct model_system_state *sys,
						 long nr_pages)
{
	struct model_subpool *spool = sys->spool;
	struct model_resv_map *rm = sys->rm;

	if (!rm || nr_pages < 0 || nr_pages > rm->available)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	rm->available -= nr_pages;
	rm->allocated += nr_pages;
	sys->h->allocated += nr_pages;
	if (spool)
		spool->allocated += nr_pages;

	return 0;
}

/* Mirrors truncating / hole-punching allocated pages. */
static inline int action_free_pages(struct model_system_state *sys,
				    long nr_pages)
{
	struct model_subpool *spool = sys->spool;
	struct model_resv_map *rm = sys->rm;

	if (!rm || nr_pages < 0 || nr_pages > rm->allocated)
		return -EINVAL;
	if (nr_pages > rm->allocated - rm->pinned)
		return -EBUSY;
	if (nr_pages == 0)
		return 0;

	rm->allocated -= nr_pages;
	sys->h->allocated -= nr_pages;
	if (spool) {
		spool->allocated -= nr_pages;
		spool->used -= nr_pages;
	}

	subpool_return_availability(sys->h, spool, nr_pages);

	return 0;
}

/*
 * Mirrors MAP_NORESERVE faults or unreserved fallocate(): claims availability
 * directly and allocates physical folios.
 */
static inline int action_allocate_unreserved_pages(struct model_system_state *sys,
						   long nr_pages)
{
	struct model_subpool *spool = sys->spool;
	struct model_resv_map *rm = sys->rm;
	long from_spool = 0;
	long from_system;
	int err;

	if (!rm || nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	if (spool && spool->max_hpages != -1 &&
	    nr_pages > spool->max_hpages - spool->used)
		return -ENOSPC;

	if (spool)
		from_spool = min(nr_pages, spool->available);
	from_system = nr_pages - from_spool;

	err = hstate_take_availability(sys->h, from_system);
	if (err)
		return -ENOSPC;

	if (spool) {
		spool->available -= from_spool;
		spool->used += nr_pages;
		spool->allocated += nr_pages;
	}
	rm->allocated += nr_pages;
	sys->h->allocated += nr_pages;

	return 0;
}

/* Mirrors pinning @nr_pages allocated folios via vmsplice / GUP. */
static inline int action_pin_pages(struct model_system_state *sys,
				   long nr_pages)
{
	struct model_resv_map *rm = sys->rm;

	if (!rm || nr_pages < 0)
		return -EINVAL;
	if (nr_pages > rm->allocated - rm->pinned)
		return -EINVAL;

	rm->pinned += nr_pages;
	return 0;
}

/* Mirrors releasing @nr_pages pins while the mapping is still open. */
static inline int action_unpin_pages(struct model_system_state *sys,
				     long nr_pages)
{
	struct model_resv_map *rm = sys->rm;

	if (!rm || nr_pages < 0 || nr_pages > rm->pinned)
		return -EINVAL;

	rm->pinned -= nr_pages;
	return 0;
}

/* Mirrors unpinning detached folios after close/unlink (and possibly umount). */
static inline int action_unpin_detached_pages(struct model_system_state *sys,
					      long nr_pages)
{
	struct model_subpool *spool = sys->spool;

	if (nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	if (spool) {
		if (nr_pages > spool->detached_pinned)
			return -EINVAL;
		spool->detached_pinned -= nr_pages;
		spool->allocated -= nr_pages;
		spool->used -= nr_pages;
	} else {
		if (nr_pages > sys->h->unpooled_detached_pinned)
			return -EINVAL;
		sys->h->unpooled_detached_pinned -= nr_pages;
	}
	sys->h->allocated -= nr_pages;

	subpool_return_availability(sys->h, spool, nr_pages);
	maybe_free_subpool(sys, spool);

	return 0;
}

/*
 * Unallocates folios from a MAP_PRIVATE mapping back into @sys->rm (mirroring
 * MADV_DONTNEED): unpinned folios are freed and restore their reservation back
 * into @sys->rm; pinned folios are detached without restoring reservations.
 */
static inline int action_unallocate_to_reserve(struct model_system_state *sys,
					       long nr_pages)
{
	struct model_resv_map *rm = sys->rm;
	long unpinned;
	long release;

	if (!rm || rm->shared || nr_pages < 0 || nr_pages > rm->allocated)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	unpinned = rm->allocated - rm->pinned;
	release = min(nr_pages, unpinned);
	if (release > 0) {
		rm->allocated -= release;
		sys->h->allocated -= release;
		if (sys->spool)
			sys->spool->allocated -= release;
		rm->available += release;
	}

	return 0;
}

#endif /* _HUGETLB_ACCOUNTING_MODEL_H */
