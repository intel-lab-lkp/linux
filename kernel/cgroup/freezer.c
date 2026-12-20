// SPDX-License-Identifier: GPL-2.0
#include <linux/cgroup.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>

#include "cgroup-internal.h"

#include <trace/events/cgroup.h>

/*
 * Update CGRP_FROZEN of cgroup->freezer.flags
 * Return true if flags is updated; false if flags has no change
 */
static bool cgroup_update_frozen_flag(struct cgroup *cgrp, bool frozen)
{
	lockdep_assert_held(&css_set_lock);

	/* Already there? */
	if (!!(cgrp->freezer.flags & CGRP_FROZEN) == frozen)
		return false;

	if (frozen)
		cgrp->freezer.flags |= CGRP_FROZEN;
	else
		cgrp->freezer.flags &= ~CGRP_FROZEN;

	cgroup_file_notify(&cgrp->events_file);
	TRACE_CGROUP_PATH(notify_frozen, cgrp, frozen);
	return true;
}

/*
 * A cgroup is frozen when it has to be frozen (CGRP_FREEZING), all of
 * its own tasks are frozen and/or stopped, and all of its descendants are
 * frozen.  A non-leaf cgroup can have tasks of its own: threaded cgroups always
 * can, and domain cgroups can while no domain controller is enabled in their
 * subtree_control.
 */
static bool cgroup_frozen_state(struct cgroup *cgrp)
{
	return (cgrp->freezer.flags & CGRP_FREEZING) &&
	       cgrp->freezer.nr_frozen_descendants == cgrp->nr_descendants &&
	       cgrp->freezer.nr_frozen_tasks == cgrp->freezer.nr_tasks;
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
	 * when it cleared CSS_ONLINE. Leave its state alone from then on.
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
	if (always_leave || !(cgrp->freezer.flags & CGRP_FREEZING)) {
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
/*
 * Set or clear the freeze trap of @task. Called with siglock and css_set_lock
 * held: cgroup_freezer_migrate_task() tests the bit under css_set_lock.
 */
static void cgroup_set_freeze_trap(struct task_struct *task, bool freeze)
{
	if (freeze)
		task->jobctl |= JOBCTL_TRAP_FREEZE;
	else
		task->jobctl &= ~JOBCTL_TRAP_FREEZE;
}

/* Wake @task up to act on its freeze trap, with siglock held. */
static void cgroup_wake_freeze_trap(struct task_struct *task, bool freeze)
{
	if (freeze)
		signal_wake_up(task, false);
	else
		wake_up_process(task);
}

static void cgroup_freeze_task(struct task_struct *task, bool freeze)
{
	unsigned long flags;

	/* If the task is about to die, don't bother with freezing it. */
	if (!lock_task_sighand(task, &flags))
		return;

	cgroup_set_freeze_trap(task, freeze);
	cgroup_wake_freeze_trap(task, freeze);

	unlock_task_sighand(task, &flags);
}

/*
 * Set @flag, CGRP_FREEZING_SELF or CGRP_FREEZING_PARENT, of @cgrp to @set.
 * Return true if CGRP_FREEZING changed. Read the clock here: a cgroup created
 * during an unfreeze walk takes its freeze_start_nsec from the time it was
 * created.
 */
static bool cgroup_set_freezing(struct cgroup *cgrp, unsigned int flag,
				bool set)
{
	unsigned int old = cgrp->freezer.flags;
	unsigned int new = set ? old | flag : old & ~flag;
	bool freezing = new & CGRP_FREEZING;
	u64 now;

	lockdep_assert_held(&css_set_lock);

	if (freezing == !!(old & CGRP_FREEZING)) {
		cgrp->freezer.flags = new;
		return false;
	}

	now = ktime_get_ns();
	write_seqcount_begin(&cgrp->freezer.freeze_seq);
	cgrp->freezer.flags = new;
	if (freezing)
		cgrp->freezer.freeze_start_nsec = now;
	else
		cgrp->freezer.frozen_nsec +=
			now - cgrp->freezer.freeze_start_nsec;
	write_seqcount_end(&cgrp->freezer.freeze_seq);
	return true;
}

/*
 * Update the state of @cgrp after a change of its CGRP_FREEZING_SELF or of its
 * parent's CGRP_FREEZING, by setting @flag to @set. Return true if
 * CGRP_FREEZING changed.
 */
static bool cgroup_apply_freeze(struct cgroup *cgrp, unsigned int flag,
				bool set)
{
	lockdep_assert_held(&css_set_lock);

	if (!cgroup_set_freezing(cgrp, flag, set))
		return false;

	if (cgrp->freezer.flags & CGRP_FREEZING)
		TRACE_CGROUP_PATH(freeze, cgrp);
	else
		TRACE_CGROUP_PATH(unfreeze, cgrp);

	/*
	 * Update the frozen state in the section that changes CGRP_FREEZING. A
	 * fork or a migration that doesn't revisit the frozen state relies on a
	 * cgroup that isn't freezing not being frozen. Tasks that freeze or
	 * thaw later update it again.
	 */
	cgroup_update_frozen(cgrp);
	return true;
}

/*
 * Freeze or unfreeze all tasks in the given cgroup after its CGRP_FREEZING
 * changed.
 */
static void cgroup_do_freeze(struct cgroup *cgrp)
{
	struct css_task_iter it;
	struct task_struct *task;

	css_task_iter_start(&cgrp->self, 0, &it);
	while ((task = css_task_iter_next(&it))) {
		unsigned long flags;
		bool freeze;

		/*
		 * Ignore kernel threads here. Freezing cgroups containing
		 * kthreads isn't supported.
		 */
		if (task->flags & PF_KTHREAD)
			continue;

		/*
		 * Without cgroup_mutex, @task can have migrated since the
		 * iterator returned it, and cgroup_freezer_migrate_task() has
		 * already set it to its new cgroup's state. Set its trap for the
		 * state of the cgroup it is in now, under css_set_lock. Wake it
		 * up after dropping css_set_lock, still under siglock, so that
		 * the wakeups of a big cgroup don't hold up forks, exits and
		 * migrations elsewhere.
		 */
		spin_lock_irq(&css_set_lock);
		if (!lock_task_sighand(task, &flags)) {
			spin_unlock_irq(&css_set_lock);
			continue;
		}
		freeze = task_dfl_cgroup(task)->freezer.flags & CGRP_FREEZING;
		cgroup_set_freeze_trap(task, freeze);
		spin_unlock(&css_set_lock);

		cgroup_wake_freeze_trap(task, freeze);
		unlock_task_sighand(task, &flags);
		local_irq_enable();
	}
	css_task_iter_end(&it);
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
	 * the freeze trap set: an unfreeze clears CGRP_FREEZING before it gets
	 * to the tasks.
	 */
	if (!(src->freezer.flags & CGRP_FREEZING) &&
	    !(dst->freezer.flags & CGRP_FREEZING) &&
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
	cgroup_freeze_task(task, dst->freezer.flags & CGRP_FREEZING);
}

/*
 * Writers of cgroup.freeze hold neither cgroup_mutex nor a lock of their own.
 * The walk sets each cgroup from its own setting and its parent's current
 * state, and each task from the state of the cgroup it is in at that moment,
 * all under css_set_lock. A walk that changes a cgroup goes on to its tasks and
 * children, so interleaved walks end in the state that the final cgroup.freeze
 * values call for.
 */
int cgroup_freeze(struct cgroup *cgrp, bool freeze)
{
	struct cgroup_subsys_state *css;
	bool applied = false;
	int ret = 0;

	/*
	 * rmdir clears CSS_ONLINE under css_set_lock, so change the state of
	 * @cgrp in the section that tests it: the write takes effect before the
	 * cgroup is removed or fails. Nothing changed? Just exit.
	 */
	spin_lock_irq(&css_set_lock);
	if (cgroup_is_dead(cgrp))
		ret = -ENODEV;
	if (ret || !!(cgrp->freezer.flags & CGRP_FREEZING_SELF) == freeze) {
		spin_unlock_irq(&css_set_lock);
		return ret;
	}
	applied = cgroup_apply_freeze(cgrp, CGRP_FREEZING_SELF, freeze);
	spin_unlock_irq(&css_set_lock);

	/*
	 * Propagate changes downwards the cgroup tree: set the state of each
	 * cgroup, then of its tasks. A task that moves to a cgroup that the
	 * walk hasn't reached gets that cgroup's old state and keeps it until
	 * the walk gets there. That is a migration racing the freeze, and
	 * either order is fine. New cgroups inherit CGRP_FREEZING from their
	 * parent under css_set_lock and become visible to this walk in the same
	 * critical section, see cgroup_create(). Removed cgroups are skipped.
	 * A cgroup removed during the walk only has exiting tasks, and
	 * cgroup_update_frozen() leaves it alone.
	 */
	rcu_read_lock();
	css_for_each_descendant_pre(css, &cgrp->self) {
		struct cgroup *dsct = css->cgroup;
		bool changed;

		/* a big subtree without tasks can take a while */
		if (need_resched() && css_tryget(css)) {
			rcu_read_unlock();
			cond_resched();
			rcu_read_lock();
			css_put(css);
		}

		/*
		 * Removed cgroups can stay on the children list for long.
		 * CSS_ONLINE doesn't come back, so skip them without the lock.
		 */
		if (!data_race(css_is_online(css))) {
			css = css_rightmost_descendant(css);
			continue;
		}

		/* @cgrp changed above, in the section that tested it */
		spin_lock_irq(&css_set_lock);
		if (cgroup_is_dead(dsct)) {
			changed = false;
		} else if (dsct == cgrp) {
			changed = applied;
		} else {
			bool parent_freezing;

			parent_freezing = cgroup_parent(dsct)->freezer.flags &
					  CGRP_FREEZING;
			changed = cgroup_apply_freeze(dsct, CGRP_FREEZING_PARENT,
						      parent_freezing);
		}
		spin_unlock_irq(&css_set_lock);

		/*
		 * CGRP_FREEZING is affected by cgroup.freeze of @dsct and by its
		 * parent's CGRP_FREEZING. If it doesn't change, the children
		 * are not affected either, so skip the subtree.
		 */
		if (!changed) {
			css = css_rightmost_descendant(css);
			continue;
		}

		/* do change actual state: freeze or unfreeze the tasks */
		if (!cgroup_has_tasks(dsct) || !css_tryget_online(css))
			continue;
		rcu_read_unlock();

		cgroup_do_freeze(dsct);
		cond_resched();

		rcu_read_lock();
		css_put(css);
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
		/* a snapshot, CGRP_FROZEN changes under css_set_lock */
		bool frozen = data_race(cgrp->freezer.flags) & CGRP_FROZEN;

		TRACE_CGROUP_PATH(notify_frozen, cgrp, frozen);
		cgroup_file_notify(&cgrp->events_file);
	}

	return 0;
}
