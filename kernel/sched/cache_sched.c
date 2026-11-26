// SPDX-License-Identifier: GPL-2.0-only
#include "sched.h"
#include "cache_sched.h"

#define rcu_deref_sched_cache_grp(tsk) \
	rcu_dereference_check((tsk)->sched_cache_grp, (tsk) == current)

static struct sched_cache_group *sched_cache_replace_grp(struct task_struct *p,
							 struct sched_cache_group *new)
{
	struct sched_cache_group *old;

	/*
	 * A hint on another CPU may change the field concurrently.  cmpxchg
	 * makes sure @old is the group this call actually replaced: that is
	 * the one to detach, and a concurrent swap is left intact.
	 */
	old = rcu_deref_sched_cache_grp(p);
	do {
	} while (!try_cmpxchg(&p->sched_cache_grp, &old, new));

	return old;
}

static void sched_cache_group_free_rcu(struct rcu_head *rcu)
{
	struct sched_cache_group *grp =
		container_of(rcu, struct sched_cache_group, rcu);
	struct sched_cache_group *parent;

	WARN_ON_ONCE(atomic_read(&grp->nr_threads));
	/* Only affinity groups hold it; for an mm's group this is NULL. */
	parent = rcu_access_pointer(grp->parent);
	free_percpu(grp->pcpu_sched);
	kfree(grp);

	sched_cache_group_put(parent);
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
	 * membership and the reference it was published with.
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

/*
 * Follow the merge links up to the root of @grp, which is where the
 * accounting lives.  Walking needs no lock of its own: the caller's
 * reference on @grp keeps it alive, and every live affinity group holds a
 * reference on its parent, so the chain cannot be freed under the walk.
 */
static struct sched_cache_group *scg_find_root(struct sched_cache_group *grp)
{
	struct sched_cache_group *parent;

	while ((parent = rcu_dereference(grp->parent)))
		grp = parent;

	return grp;
}

/*
 * Allocate an affinity group: a fresh group typed CACHE_GROUP_AFFINITY,
 * never an mm's.  Returns with one reference, the caller's.  Sleeps, so
 * call it with no lock held.
 */
static struct sched_cache_group *scg_affinity_alloc(void)
{
	struct sched_cache_time __percpu *pcpu_sched;
	struct sched_cache_group *grp;

	pcpu_sched = alloc_percpu(struct sched_cache_time);
	if (!pcpu_sched)
		return NULL;

	/* Frees @pcpu_sched itself when it fails. */
	grp = sched_cache_alloc_group(pcpu_sched);
	if (!grp)
		return NULL;

	grp->type = CACHE_GROUP_AFFINITY;

	return grp;
}

/*
 * Whether @p can be put into an affinity group.  A kernel thread has no mm
 * to pin, and a task on its way out of one - the last exec or exit - is past
 * the point where an affinity move means anything.
 *
 * Both are racy reads from another CPU: a stale read only lets a hint
 * through, and the cmpxchg on the field settles that race like any other.
 * What the checks buy is skipping an affinity allocation and swap for a task
 * that is already gone.
 */
static bool scg_can_attach(struct task_struct *p)
{
	return !(p->flags & (PF_KTHREAD | PF_EXITING)) &&
	       !p->in_execve && p->mm;
}

/*
 * The task's entry into its affinity group: the group it accounts in.  A
 * task outside any affinity group accounts in its mm's group; first contact
 * switches it to a fresh affinity group here, so membership and accounting
 * are one fact in one field.
 *
 * The switch mirrors sched_cache_replace_grp(): exec and exit race it from
 * @t's own context, and two hints may race each other, so whoever wins the
 * cmpxchg owns the attach and the detach of what it installed and replaced.
 */
static struct sched_cache_group *
scg_get_or_alloc_affinity(struct task_struct *t)
{
	struct sched_cache_group *c, *new;

	scoped_guard(rcu) {
		c = rcu_dereference(t->sched_cache_grp);
		/* The type is stamped before publication and never changes. */
		if (c && (READ_ONCE(c->type) == CACHE_GROUP_AFFINITY)) {
			if (!sched_cache_group_get(c))
				return ERR_PTR(-EAGAIN);
			return c;		/* already an affinity group */
		}
	}

	if (!scg_can_attach(t))
		return ERR_PTR(-ESRCH);

	new = scg_affinity_alloc();			/* sleepable, outside any lock */
	if (!new)
		return ERR_PTR(-ENOMEM);

	scoped_guard(rcu) {
		c = rcu_dereference(t->sched_cache_grp);
		if (!c) {
			/* Exit took the group away while we were allocating. */
			sched_cache_group_put(new);
			return ERR_PTR(-ESRCH);
		}
		if (READ_ONCE(c->type) == CACHE_GROUP_AFFINITY) {
			/* Another hint won the first contact while we allocated. */
			if (!sched_cache_group_get(c)) {
				sched_cache_group_put(new);
				return ERR_PTR(-EAGAIN);
			}
			sched_cache_group_put(new);
			return c;
		}

		/*
		 * First contact: switch the accounting to the fresh affinity
		 * group.  A lost cmpxchg means @t moved on after the read
		 * above (exec installed a new mm's group, exit cleared it):
		 * drop the hint, not the task.
		 *
		 * Two references are in play: the allocator's, which the
		 * caller owns, and the field's.  Attaching takes the second
		 * and counts the membership in the same step.
		 */
		if (!sched_cache_group_attach(new)) {
			/* Fresh from the allocator, so this cannot happen. */
			sched_cache_group_put(new);
			return ERR_PTR(-EAGAIN);
		}
		if (!try_cmpxchg(&t->sched_cache_grp, &c, new)) {
			sched_cache_group_detach(new);	/* the field's */
			sched_cache_group_put(new);	/* the allocator's */
			return ERR_PTR(-EAGAIN);
		}

		sched_cache_group_detach(c);
	}

	return new;				/* the allocator's reference */
}

/*
 * Put one root under the other; every member keeps converging to whatever
 * its root is now.
 *
 * The child's reference on the root keeps the chain up while the members
 * that cached the child are still converging through it; it is dropped only
 * in the child's free callback.
 *
 * The lock is the groups' own, shared with the tick's queueing, which runs
 * from interrupt context - hence the IRQ-disabled take.  The two groups are
 * locked in address order, the only nesting this lock ever sees.
 */
static int scg_merge(struct sched_cache_group *a, struct sched_cache_group *b)
{
	int ret = 0;
	struct sched_cache_group *root, *child;
	unsigned long flags;

	if (a == b)
		return 0;		/* same affinity group already */

	/* Merge links exist only between affinity groups, never an mm's. */
	if (WARN_ON_ONCE(a->type != CACHE_GROUP_AFFINITY ||
			 b->type != CACHE_GROUP_AFFINITY))
		return -EINVAL;

	if (a > b)
		swap(a, b);

	raw_spin_lock_irqsave(&a->lock, flags);
	raw_spin_lock_nested(&b->lock, SINGLE_DEPTH_NESTING);

	if (rcu_dereference_protected(a->parent, 1) != NULL ||
	    rcu_dereference_protected(b->parent, 1) != NULL) {
		ret = -EAGAIN;
		goto out;
	}
	root = a->rank < b->rank ? b : a;
	child = root == a ? b : a;
	if (root->rank == child->rank)
		root->rank++;

	/*
	 * The child's per-CPU runtime history dies with the group - the
	 * merged affinity group's occupancy starts over from what accrues on
	 * the root.  These are advisory statistics, not accounting of record;
	 * keeping the sums continuous would mean walking the child's
	 * per-CPU array under both locks, for numbers that converge again
	 * within an epoch anyway.
	 */
	refcount_inc(&root->refcnt);	/* child owns one ref on root */
	rcu_assign_pointer(child->parent, root);

out:
	raw_spin_unlock(&b->lock);
	raw_spin_unlock_irqrestore(&a->lock, flags);

	return ret;
}

/*
 * Connect @t1 and @t2: they are accounted in one group from here on.  The
 * caller's references are enough, no tasks are pinned.
 *
 * Two threads of one mm need nothing of this only while neither is in an
 * affinity group: their accounting already meets in the mm's group.  Once
 * one of them joins an affinity group the pair is split, and the hint has
 * real work to do.
 */
int sched_cache_hint(struct task_struct *t1, struct task_struct *t2)
{
	struct sched_cache_group *c1, *c2;
	struct mm_struct *mm1;
	int ret = 0;

	if (!sched_cache_enabled())
		return -EOPNOTSUPP;

	if (t1 == t2)
		return 0;

	/*
	 * The common same-mm case is two threads outside any affinity group:
	 * they share the mm's group already, so skip the lock.  These reads
	 * are racy and may skip a pair that just joined an affinity group;
	 * hints are advisory, and whatever still observes the relation
	 * submits again.
	 */
	mm1 = READ_ONCE(t1->mm);
	if (mm1 && mm1 == READ_ONCE(t2->mm)) {
		struct sched_cache_group *g1;

		rcu_read_lock();
		g1 = rcu_dereference(t1->sched_cache_grp);
		if (g1 && g1 == rcu_dereference(t2->sched_cache_grp) &&
		    READ_ONCE(g1->type) != CACHE_GROUP_AFFINITY) {
			rcu_read_unlock();
			return 0;
		}
		rcu_read_unlock();
	}

	if (!scg_can_attach(t1) || !scg_can_attach(t2))
		return -ESRCH;

	for (;;) {
		c1 = scg_get_or_alloc_affinity(t1);
		if (IS_ERR(c1)) {
			ret = PTR_ERR(c1);
			break;
		}
		c2 = scg_get_or_alloc_affinity(t2);
		if (IS_ERR(c2)) {
			sched_cache_group_put(c1);
			ret = PTR_ERR(c2);
			break;
		}
		rcu_read_lock();
		ret = scg_merge(scg_find_root(c1), scg_find_root(c2));
		rcu_read_unlock();

		sched_cache_group_put(c1);
		sched_cache_group_put(c2);

		if (ret != -EAGAIN)
			return ret;
		cond_resched();
	}
	return ret;
}

/*
 * Converge @p to the group its affinity group accounts in, and return the
 * group the caller should account in.  A task outside any affinity group
 * keeps its group, i.e. the default thread-group behaviour.
 *
 * @p is always the task running on the rq being accounted, but the caller
 * need not run on that CPU: a remote wakeup's enqueue or a bandwidth
 * unthrottle calls account_mm_sched() on rq->curr under that rq's lock, so
 * this can converge @p while @p itself is in exec_mmap() or exit_mm() on
 * its own CPU.  The move is therefore a cmpxchg, mirrored by
 * sched_cache_replace_grp() and scg_get_or_alloc_affinity(): whoever
 * loses drops the reference it just took and converges again at the next
 * accounting.
 */
struct sched_cache_group *sched_grp_refresh(struct task_struct *p,
					    struct sched_cache_group *grp)
{
	struct sched_cache_group *new_root;

	/* Outside any affinity group: keeps the mm's group, nothing to do. */
	if (!grp || READ_ONCE(grp->type) != CACHE_GROUP_AFFINITY)
		return grp;

	scoped_guard(rcu) {
		/* Still the root: the common case. */
		if (!rcu_dereference(grp->parent))
			return grp;

		/* The group we account in was merged away: follow the links. */
		new_root = scg_find_root(grp);
		/*
		 * Pinned by the reference @p holds on @grp: it keeps the whole
		 * chain above alive, and an RCU-pending @grp holds its edge on
		 * the parent until its free callback, so attaching cannot fail
		 * here.
		 */
		if (!sched_cache_group_attach(new_root))
			return grp;
		/*
		 * Move @p's reference to the new root.  Losing means @p moved
		 * on (exec installed a new mm's group, exit cleared it) after
		 * the caller read @grp: give back the membership and the
		 * reference just taken, the winner's is its own.
		 */
		if (!try_cmpxchg(&p->sched_cache_grp, &grp, new_root)) {
			sched_cache_group_detach(new_root);
			return grp;
		}
		sched_cache_group_detach(grp);	/* nr_threads + the field's reference */
	}

	return new_root;
}
