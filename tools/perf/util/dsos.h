/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PERF_DSOS
#define __PERF_DSOS

#include <stdbool.h>
#include <stdio.h>
#include <linux/list.h>
#include <linux/rbtree.h>
#include <linux/types.h>
#include "rwsem.h"

struct build_id;
struct dso;
struct dso_id;
struct dso_shrink_batch;
struct kmod_path;
struct machine;

/*
 * Collection of DSOs as an array for iteration speed, but sorted for O(n)
 * lookup.
 */
struct dsos {
	struct rw_semaphore lock;
	struct machine *machine;
	struct dso **dsos __pt_guarded_by(&lock) __guarded_by(&lock);
	unsigned int cnt __guarded_by(&lock);
	unsigned int allocated __guarded_by(&lock);
	u64 order_gen __guarded_by(&lock);
	bool sorted __guarded_by(&lock);
};

void dsos__init(struct dsos *dsos);
void dsos__exit(struct dsos *dsos);

int __dsos__add(struct dsos *dsos, struct dso *dso) __must_hold(&dsos->lock);
int dsos__add(struct dsos *dsos, struct dso *dso);
struct dso *__dsos__find(struct dsos *dsos, const char *name, bool cmp_short, bool write_locked)
	__must_hold_shared(&dsos->lock);
struct dso *dsos__find(struct dsos *dsos, const char *name, bool cmp_short);

struct dso *dsos__findnew_id(struct dsos *dsos, const char *name, const struct dso_id *id);
struct dso *dsos__findnew_id_build_id(struct dsos *dsos, const char *name,
				      const struct dso_id *id, struct build_id *bid);
void dsos__set_dso_build_id(struct dsos *dsos, struct dso *dso, const struct build_id *bid);
 
bool dsos__read_build_ids(struct dsos *dsos, bool with_hits);

size_t dsos__fprintf_buildid(struct dsos *dsos, FILE *fp,
			       bool (skip)(struct dso *dso, int parm), int parm);
size_t dsos__fprintf(struct dsos *dsos, FILE *fp);

int dsos__hit_all(struct dsos *dsos);

struct dso *dsos__findnew_module_dso(struct dsos *dsos, struct machine *machine,
				     struct kmod_path *m, const char *filename);

struct dso *dsos__find_kernel_dso(struct dsos *dsos);

int dsos__for_each_dso(struct dsos *dsos, int (*cb)(struct dso *dso, void *data), void *data);

/*
 * Tracks progress across batched handle-drain passes in dsos__shrink_batch().
 * Zero-initialize before the first pass.
 */
struct dsos_shrink_cursor {
	unsigned int	idx;
	u64		order_gen;
	bool		handles_only;
};

/*
 * Reclaim unreferenced symbols, DSOs, and cached debuginfo from @dsos,
 * returning the number of heap-backed items reclaimed. Blocking handle
 * teardowns and evicted DSO deletions are deferred until after dsos->lock is
 * released. Pass 0 acquires dsos->lock for write, shrinks and evicts all
 * eligible DSOs in one O(N) in-place compaction (preserving dsos->sorted), and
 * records @cursor if more than DSO_SHRINK_BATCH_HANDLES surviving DSOs still
 * hold cached debuginfo handles; subsequent passes acquire dsos->lock for read
 * and drain remaining handles from @cursor->idx without re-scanning earlier
 * DSOs.
 *
 * Locking: acquires dsos->lock internally (and trylocks dso__lock(),
 * dso__cache_lock(), and symbols->lock). Callers must not hold dsos->lock,
 * dso__lock(), dso__cache_lock(), or symbols->lock.
 */
size_t dsos__shrink_batch(struct dsos *dsos, struct dso_shrink_batch *batch,
			  struct dsos_shrink_cursor *cursor,
			  unsigned int *initial_cnt);
size_t dsos__shrink(struct dsos *dsos);

#endif /* __PERF_DSOS */
