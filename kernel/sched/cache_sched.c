// SPDX-License-Identifier: GPL-2.0-only
#include "sched.h"

#define rcu_deref_sched_cache_grp(tsk) \
	rcu_dereference_check((tsk)->sched_cache_grp, (tsk) == current)

static struct sched_cache_group *sched_cache_replace_grp(struct task_struct *p,
							 struct sched_cache_group *new)
{
	struct sched_cache_group *old;

	old = rcu_deref_sched_cache_grp(p);
	rcu_assign_pointer(p->sched_cache_grp, new);

	return old;
}

static void sched_cache_group_free_rcu(struct rcu_head *rcu)
{
	struct sched_cache_group *grp =
		container_of(rcu, struct sched_cache_group, rcu);

	WARN_ON_ONCE(atomic_read(&grp->nr_threads));
	free_percpu(grp->pcpu_sched);
	kfree(grp);
}

void sched_cache_group_put(struct sched_cache_group *grp)
{
	if (!grp || !refcount_dec_and_test(&grp->refcnt))
		return;

	call_rcu(&grp->rcu, sched_cache_group_free_rcu);
}

DEFINE_FREE(sched_cache_group_put, struct sched_cache_group *,
	    sched_cache_group_put(_T));

struct sched_cache_group *sched_cache_group_get(struct sched_cache_group *grp)
{
	/*
	 * refcount_inc_not_zero() is the acquire primitive for lockless
	 * (RCU) lookups; plain refcount_inc() would scribble the count if
	 * it already reached zero. Return NULL in that case.
	 */
	if (grp && !refcount_inc_not_zero(&grp->refcnt))
		grp = NULL;

	return grp;
}

struct sched_cache_group *task_cache_group_get(struct task_struct *p)
{
	guard(rcu)();
	return sched_cache_group_get(rcu_dereference(p->sched_cache_grp));
}

/*
 * Become a member of @grp and take one reference on it.  The reference
 * returned is the caller's: publishing @grp into a task's sched_cache_grp
 * hands it to the field, and every other outcome gives it back through
 * sched_cache_group_detach().
 *
 * Returns NULL, having taken nothing, when @grp is NULL or already being
 * released.
 */
static struct sched_cache_group *
sched_cache_group_attach(struct sched_cache_group *grp) __must_check;

static struct sched_cache_group *
sched_cache_group_attach(struct sched_cache_group *grp)
{
	if (!grp || !refcount_inc_not_zero(&grp->refcnt))
		return NULL;

	atomic_inc(&grp->nr_threads);
	return grp;
}

void sched_cache_group_detach(struct sched_cache_group *grp)
{
	if (grp) {
		atomic_dec(&grp->nr_threads);
		sched_cache_group_put(grp);
	}
}

void sched_cache_fork(struct task_struct *p)
{
	/*
	 * The child takes its own reference on the mm's cache group, separate
	 * from the reference held by the mm.  Attaching takes that reference
	 * and the membership in one step, and the store publishes both: @p is
	 * not yet visible to readers, so a plain initializing store is enough.
	 */
	RCU_INIT_POINTER(p->sched_cache_grp,
			 sched_cache_group_attach(p->mm->sched_cache_grp));
}

void sched_cache_fork_cleanup(struct task_struct *p)
{
	struct sched_cache_group *grp;

	/*
	 * A fork that fails after sched_cache_fork() never reaches exit_mm(),
	 * so drop the reference here. @p never became visible, so there are no
	 * concurrent readers and the reference we hold keeps the group alive.
	 */
	grp = rcu_access_pointer(p->sched_cache_grp);
	RCU_INIT_POINTER(p->sched_cache_grp, NULL);
	sched_cache_group_detach(grp);
}

void sched_cache_exec_mmap(struct task_struct *p, struct mm_struct *mm)
{
	struct sched_cache_group *old;

	/*
	 * Attaching takes the new group's reference and its membership before
	 * the store publishes it, so a reader that finds it in the field sees
	 * a group @p is already counted in.  The store then hands over that
	 * reference and the old group is detached, which drops both its
	 * membership and the reference it was published with.  @p is current
	 * and the only writer of its own pointer.
	 */
	old = sched_cache_replace_grp(p,
			sched_cache_group_attach(mm->sched_cache_grp));
	sched_cache_group_detach(old);
}

void sched_cache_exit_mm(struct task_struct *p)
{
	struct sched_cache_group *grp = sched_cache_replace_grp(p, NULL);

#ifdef CONFIG_NUMA_BALANCING
	/*
	 * Subtract this task's footprint from the group before dropping the
	 * reference, so the group footprint converges as its threads exit.
	 * Unlocked for performance; clamp to avoid underflow.
	 */
	if (grp && p->total_numa_faults) {
		unsigned long fp = READ_ONCE(grp->footprint);
		unsigned long sub = min(fp, p->total_numa_faults);

		WRITE_ONCE(grp->footprint, fp - sub);
	}
#endif
	sched_cache_group_detach(grp);
}

static void sched_cache_group_init(struct sched_cache_group *grp,
				  struct sched_cache_time __percpu *_pcpu_sched)
{
	unsigned long epoch = 0;
	int i;

	for_each_possible_cpu(i) {
		struct sched_cache_time *pcpu_sched = per_cpu_ptr(_pcpu_sched, i);
		struct rq *rq = cpu_rq(i);

		pcpu_sched->runtime = 0;
		/* a slightly stale cpu epoch is acceptible */
		pcpu_sched->epoch = rq->cpu_epoch;
		epoch = rq->cpu_epoch;
	}

	raw_spin_lock_init(&grp->lock);
	grp->epoch = epoch;
	grp->cpu = -1;
	grp->next_scan = jiffies;
	grp->nr_running_avg = 0;
	grp->footprint = 0;
	refcount_set(&grp->refcnt, 1);
	atomic_set(&grp->nr_threads, 0);
	/*
	 * The update to grp->pcpu_sched should not be reordered
	 * before initialization to grp's other fields, in case
	 * the readers may get invalid mm_sched_epoch, etc.
	 */
	smp_store_release(&grp->pcpu_sched, _pcpu_sched);
}

struct sched_cache_group *
sched_cache_alloc_group(struct sched_cache_time __percpu *_pcpu_sched)
{
	struct sched_cache_group *grp;

	grp = kzalloc_obj(*grp);
	if (!grp) {
		free_percpu(_pcpu_sched);
		return NULL;
	}

	sched_cache_group_init(grp, _pcpu_sched);
	return grp;
}
