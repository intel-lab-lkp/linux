// SPDX-License-Identifier: GPL-2.0
#include <linux/cgroup.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>

#include "cgroup-internal.h"

#include <trace/events/cgroup.h>

/*
 * Update CGRP_FROZEN of cgroup.flag
 * Return true if flags is updated; false if flags has no change
 */
static bool cgroup_update_frozen_flag(struct cgroup *cgrp, bool frozen)
{
	lockdep_assert_held(&css_set_lock);

	/* Already there? */
	if (test_bit(CGRP_FROZEN, &cgrp->flags) == frozen)
		return false;

	assign_bit(CGRP_FROZEN, &cgrp->flags, frozen);

	cgroup_file_notify(&cgrp->events_file);
	TRACE_CGROUP_PATH(notify_frozen, cgrp, frozen);
	return true;
}

/*
 * A cgroup is frozen when it has to be frozen (CGRP_FREEZE bit set), all of
 * its own tasks are frozen and/or stopped, and all of its descendants are
 * frozen.  A non-leaf cgroup can have tasks of its own: threaded cgroups always
 * can, and domain cgroups can while no domain controller is enabled in their
 * subtree_control.
 */
static bool cgroup_frozen_state(struct cgroup *cgrp)
{
	/* __cgroup_task_count() walks the css_sets, test it last */
	return test_bit(CGRP_FREEZE, &cgrp->flags) &&
	       cgrp->freezer.nr_frozen_descendants == cgrp->nr_descendants &&
	       cgrp->freezer.nr_frozen_tasks == __cgroup_task_count(cgrp);
}

/*
 * Revisit the frozen state of @cgrp and propagate a change to the ancestors.
 * delta counts the cgroups below the one being looked at whose frozen state
 * changed in this update, negative if they were unfrozen.
 */
void cgroup_update_frozen(struct cgroup *cgrp)
{
	int delta = 0;

	lockdep_assert_held(&css_set_lock);

	/*
	 * An exiting task can stay linked to a cgroup after rmdir.
	 * cgroup_destroy_locked() took the cgroup out of its ancestors' counts
	 * when it cleared CSS_ONLINE.  Leave its state alone from then on.
	 */
	if (cgroup_is_dead(cgrp))
		return;

	do {
		bool frozen;

		cgrp->freezer.nr_frozen_descendants += delta;
		frozen = cgroup_frozen_state(cgrp);
		if (cgroup_update_frozen_flag(cgrp, frozen))
			delta += frozen ? 1 : -1;
	} while (delta && (cgrp = cgroup_parent(cgrp)));
}

/*
 * Increment cgroup's nr_frozen_tasks.
 */
static void cgroup_inc_frozen_cnt(struct cgroup *cgrp)
{
	cgrp->freezer.nr_frozen_tasks++;
}

/*
 * Decrement cgroup's nr_frozen_tasks.
 */
static void cgroup_dec_frozen_cnt(struct cgroup *cgrp)
{
	cgrp->freezer.nr_frozen_tasks--;
	WARN_ON_ONCE(cgrp->freezer.nr_frozen_tasks < 0);
}

/*
 * Enter frozen/stopped state, if not yet there. Update cgroup's counters,
 * and revisit the state of the cgroup, if necessary.
 */
void cgroup_enter_frozen(void)
{
	struct cgroup *cgrp;

	if (current->frozen)
		return;

	spin_lock_irq(&css_set_lock);
	current->frozen = true;
	cgrp = task_dfl_cgroup(current);
	cgroup_inc_frozen_cnt(cgrp);
	cgroup_update_frozen(cgrp);
	spin_unlock_irq(&css_set_lock);
}

/*
 * Conditionally leave frozen/stopped state. Update cgroup's counters,
 * and revisit the state of the cgroup, if necessary.
 *
 * If always_leave is not set, and the cgroup is freezing,
 * we're racing with the cgroup freezing. In this case, we don't
 * drop the frozen counter to avoid a transient switch to
 * the unfrozen state.
 */
void cgroup_leave_frozen(bool always_leave)
{
	struct cgroup *cgrp;

	spin_lock_irq(&css_set_lock);
	cgrp = task_dfl_cgroup(current);
	if (always_leave || !test_bit(CGRP_FREEZE, &cgrp->flags)) {
		cgroup_dec_frozen_cnt(cgrp);
		cgroup_update_frozen(cgrp);
		WARN_ON_ONCE(!current->frozen);
		current->frozen = false;
	} else {
		/*
		 * Test the trap bit under siglock: cgroup_freeze_task() sets it
		 * before signal_wake_up() sets TIF_SIGPENDING, and a vfork
		 * parent returns to user space right after this.
		 */
		spin_lock(&current->sighand->siglock);
		if (!(current->jobctl & JOBCTL_TRAP_FREEZE)) {
			current->jobctl |= JOBCTL_TRAP_FREEZE;
			set_thread_flag(TIF_SIGPENDING);
		}
		spin_unlock(&current->sighand->siglock);
	}
	spin_unlock_irq(&css_set_lock);
}

/*
 * Freeze or unfreeze the task by setting or clearing the JOBCTL_TRAP_FREEZE
 * jobctl bit.
 */
static void cgroup_freeze_task(struct task_struct *task, bool freeze)
{
	unsigned long flags;

	/* If the task is about to die, don't bother with freezing it. */
	if (!lock_task_sighand(task, &flags))
		return;

	if (freeze) {
		task->jobctl |= JOBCTL_TRAP_FREEZE;
		signal_wake_up(task, false);
	} else {
		task->jobctl &= ~JOBCTL_TRAP_FREEZE;
		wake_up_process(task);
	}

	unlock_task_sighand(task, &flags);
}

/*
 * Set or clear CGRP_FREEZE on a cgroup whose effective freeze state changed.
 * Read the clock here: a cgroup created during an unfreeze walk takes its
 * freeze_start_nsec from the time it was created.
 */
static void cgroup_set_freeze(struct cgroup *cgrp, bool freeze)
{
	u64 now = ktime_get_ns();

	lockdep_assert_held(&css_set_lock);

	write_seqcount_begin(&cgrp->freezer.freeze_seq);
	if (freeze) {
		set_bit(CGRP_FREEZE, &cgrp->flags);
		cgrp->freezer.freeze_start_nsec = now;
	} else {
		clear_bit(CGRP_FREEZE, &cgrp->flags);
		cgrp->freezer.frozen_nsec +=
			now - cgrp->freezer.freeze_start_nsec;
	}
	write_seqcount_end(&cgrp->freezer.freeze_seq);
}

/*
 * Freeze or unfreeze all tasks in the given cgroup after its CGRP_FREEZE
 * changed.
 */
static void cgroup_do_freeze(struct cgroup *cgrp, bool freeze)
{
	struct css_task_iter it;
	struct task_struct *task;
	struct cgroup *tcgrp;

	if (freeze)
		TRACE_CGROUP_PATH(freeze, cgrp);
	else
		TRACE_CGROUP_PATH(unfreeze, cgrp);

	css_task_iter_start(&cgrp->self, 0, &it);
	while ((task = css_task_iter_next(&it))) {
		/*
		 * Ignore kernel threads here. Freezing cgroups containing
		 * kthreads isn't supported.
		 */
		if (task->flags & PF_KTHREAD)
			continue;

		/*
		 * Without cgroup_mutex, @task can have migrated since the
		 * iterator returned it, and cgroup_freezer_migrate_task() has
		 * already set it to its new cgroup's state.  Set it to the
		 * state of the cgroup it is in now.
		 */
		spin_lock_irq(&css_set_lock);
		tcgrp = task_dfl_cgroup(task);
		cgroup_freeze_task(task, test_bit(CGRP_FREEZE, &tcgrp->flags));
		spin_unlock_irq(&css_set_lock);
	}
	css_task_iter_end(&it);

	/*
	 * Cgroup state should be revisited here to cover empty leaf cgroups
	 * and cgroups which descendants are already in the desired state.
	 */
	spin_lock_irq(&css_set_lock);
	cgroup_update_frozen(cgrp);
	spin_unlock_irq(&css_set_lock);
}

/*
 * Adjust the task state (freeze or unfreeze) and revisit the state of
 * source and destination cgroups.
 */
void cgroup_freezer_migrate_task(struct task_struct *task,
				 struct cgroup *src, struct cgroup *dst)
{
	lockdep_assert_held(&css_set_lock);

	/*
	 * Kernel threads are not supposed to be frozen at all.
	 */
	if (task->flags & PF_KTHREAD)
		return;

	/*
	 * It's not necessary to do changes if both of the src and dst cgroups
	 * are not freezing and task is not frozen, unless the task still has
	 * the freeze trap set: an unfreeze clears CGRP_FREEZE before it gets
	 * to the tasks.
	 */
	if (!test_bit(CGRP_FREEZE, &src->flags) &&
	    !test_bit(CGRP_FREEZE, &dst->flags) &&
	    !task->frozen &&
	    /*
	     * The trap bit is set and cleared under css_set_lock, but other
	     * jobctl bits change under siglock alone.
	     */
	    !data_race(task->jobctl & JOBCTL_TRAP_FREEZE))
		return;

	/*
	 * Adjust counters of freezing and frozen tasks.
	 * Note, that if the task is frozen, but the destination cgroup is not
	 * frozen, we bump both counters to keep them balanced.
	 */
	if (task->frozen) {
		cgroup_inc_frozen_cnt(dst);
		cgroup_dec_frozen_cnt(src);
	}
	cgroup_update_frozen(dst);
	cgroup_update_frozen(src);

	/*
	 * Force the task to the desired state.
	 */
	cgroup_freeze_task(task, test_bit(CGRP_FREEZE, &dst->flags));
}

/*
 * Serializes cgroup.freeze writers.  The freeze state is protected by
 * css_set_lock, which cgroup_create() uses to inherit it, so cgroup_mutex is
 * not needed.
 */
static DEFINE_MUTEX(cgroup_freeze_mutex);

/* Numbers the cgroup_freeze() calls, protected by cgroup_freeze_mutex */
static unsigned int cgroup_freeze_seq;

int cgroup_freeze(struct cgroup *cgrp, bool freeze)
{
	struct cgroup_subsys_state *css;
	bool applied = false;
	unsigned int seq;
	int ret = 0;

	mutex_lock(&cgroup_freeze_mutex);

	/*
	 * rmdir clears CSS_ONLINE under css_set_lock, so the write takes effect
	 * before the cgroup is removed or fails.  Nothing changed? Just exit.
	 */
	spin_lock_irq(&css_set_lock);
	if (cgroup_is_dead(cgrp))
		ret = -ENODEV;
	if (ret || cgrp->freezer.freeze == freeze) {
		spin_unlock_irq(&css_set_lock);
		goto out_unlock;
	}
	WRITE_ONCE(cgrp->freezer.freeze, freeze);
	spin_unlock_irq(&css_set_lock);
	seq = ++cgroup_freeze_seq;

	/*
	 * Propagate changes downwards the cgroup tree.  Set the new state of
	 * every cgroup first and walk the tasks after that, so that a task that
	 * moves inside the subtree during the task walk lands in a cgroup that
	 * already has the new state.  New cgroups inherit e_freeze from their
	 * parent under css_set_lock and become visible to this walk in the same
	 * critical section, see cgroup_create().  Removed cgroups are skipped.
	 * A cgroup removed during the walk only has exiting tasks, and
	 * cgroup_update_frozen() leaves it alone.  The first pass marks the
	 * cgroups it changes with @seq for the second pass.
	 */
	rcu_read_lock();
	css_for_each_descendant_pre(css, &cgrp->self) {
		struct cgroup *dsct = css->cgroup;
		bool e_freeze;

		spin_lock_irq(&css_set_lock);
		if (cgroup_is_dead(dsct)) {
			spin_unlock_irq(&css_set_lock);
			css = css_rightmost_descendant(css);
			continue;
		}

		/*
		 * e_freeze is affected by parent's e_freeze and dst's freeze.
		 * If old e_freeze eq new e_freeze, no change, its children
		 * will not be affected. So do nothing and skip the subtree
		 */
		e_freeze = dsct->freezer.freeze ||
			   cgroup_parent(dsct)->freezer.e_freeze;
		if (dsct->freezer.e_freeze == e_freeze) {
			spin_unlock_irq(&css_set_lock);
			css = css_rightmost_descendant(css);
			continue;
		}
		dsct->freezer.e_freeze = e_freeze;
		dsct->freezer.walk_seq = seq;
		cgroup_set_freeze(dsct, e_freeze);

		/*
		 * No task in an empty subtree needs to be signalled.  Update its
		 * frozen state now, so that the second pass can skip the whole
		 * branch.  Tasks that enter it later get the new CGRP_FREEZE
		 * state when they fork or migrate.
		 */
		if (!cgroup_is_populated(dsct)) {
			if (e_freeze)
				TRACE_CGROUP_PATH(freeze, dsct);
			else
				TRACE_CGROUP_PATH(unfreeze, dsct);
			cgroup_update_frozen(dsct);
		}
		spin_unlock_irq(&css_set_lock);
		applied = true;
	}
	rcu_read_unlock();

	/*
	 * Even if the actual state hasn't changed, let's notify a user.
	 * The state can be enforced by an ancestor cgroup: the cgroup
	 * can already be in the desired state or it can be locked in the
	 * opposite state, so that the transition will never happen.
	 * In both cases it's better to notify a user, that there is
	 * nothing to wait for.
	 */
	if (!applied) {
		TRACE_CGROUP_PATH(notify_frozen, cgrp,
				  test_bit(CGRP_FROZEN, &cgrp->flags));
		cgroup_file_notify(&cgrp->events_file);
		goto out_unlock;
	}

	/*
	 * Do change actual state: freeze or unfreeze the tasks of the cgroups
	 * changed above, and only of those.  A cgroup that the first pass didn't
	 * mark kept its state, was removed, or was created after the first pass
	 * visited its parent, and so was its whole subtree.  Subtrees without
	 * tasks were done in the first pass.
	 */
	rcu_read_lock();
	css_for_each_descendant_pre(css, &cgrp->self) {
		if (css->cgroup->freezer.walk_seq != seq ||
		    !cgroup_is_populated(css->cgroup)) {
			css = css_rightmost_descendant(css);
			continue;
		}
		if (!css_tryget_online(css))
			continue;
		rcu_read_unlock();

		cgroup_do_freeze(css->cgroup, freeze);
		cond_resched();

		rcu_read_lock();
		css_put(css);
	}
	rcu_read_unlock();

out_unlock:
	mutex_unlock(&cgroup_freeze_mutex);
	return ret;
}
