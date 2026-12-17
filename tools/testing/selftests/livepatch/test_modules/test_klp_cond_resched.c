// SPDX-License-Identifier: GPL-2.0
/*
 * test_klp_cond_resched.c - Helper module for testing livepatch transitions
 * while CPU-bound kthreads or user tasks spin in kernel cond_resched() or
 * freezer-check loops.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/capability.h>
#include <linux/compiler.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/freezer.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/livepatch.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/processor.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/string.h>

static int target_cpu = -1;
module_param(target_cpu, int, 0444);
MODULE_PARM_DESC(target_cpu, "CPU to pin kthread spinner to");

static bool spawn_kthread;
module_param(spawn_kthread, bool, 0444);
MODULE_PARM_DESC(spawn_kthread, "Spawn a SCHED_FIFO kthread spinner on load");

static char *mode = "cond_resched";
module_param(mode, charp, 0444);
MODULE_PARM_DESC(mode, "Spin mode: cond_resched, try_to_freeze, kthread_freezable");

enum klp_spin_mode {
	SPIN_COND_RESCHED,
	SPIN_TRY_TO_FREEZE,
	SPIN_KTHREAD_FREEZABLE,
};

static enum klp_spin_mode kthread_spin_mode;
static struct task_struct *cond_resched_tsk;
static struct proc_dir_entry *proc_entry;
static DECLARE_COMPLETION(spinner_started);
static bool stop_spin;

static void spin_until_patched(enum klp_spin_mode spin_mode)
{
	unsigned long deadline = jiffies + 90 * HZ;
	bool saw_pending = false;

	while (!READ_ONCE(stop_spin) &&
	       !fatal_signal_pending(current) &&
	       time_before(jiffies, deadline)) {
		if (klp_patch_pending(current))
			saw_pending = true;
		if (current->flags & PF_KTHREAD) {
			if (spin_mode == SPIN_KTHREAD_FREEZABLE) {
				if (kthread_freezable_should_stop(NULL))
					break;
			} else if (kthread_should_stop()) {
				break;
			}
		}
		if (spin_mode == SPIN_TRY_TO_FREEZE)
			try_to_freeze();
		if (klp_patch_pending(current)) {
			saw_pending = true;
		} else {
			if (saw_pending)
				break;
			/*
			 * Catch a transition completed (e.g. via
			 * klp_try_to_freeze() or preemption) before we
			 * observed TIF_PATCH_PENDING set; klp_init_transition()
			 * writes task->patch_state without WRITE_ONCE().
			 */
			if (data_race(READ_ONCE(current->patch_state)) ==
			    KLP_TRANSITION_PATCHED)
				break;
		}
		cpu_relax();
		cond_resched_tasks_rcu_qs();
	}
}

static const char *spin_mode_desc(enum klp_spin_mode spin_mode)
{
	switch (spin_mode) {
	case SPIN_TRY_TO_FREEZE:
		return "try_to_freeze()";
	case SPIN_KTHREAD_FREEZABLE:
		return "kthread_freezable_should_stop()";
	default:
		return "cond_resched()";
	}
}

static int cond_resched_kthread_fn(void *data)
{
	if (kthread_spin_mode != SPIN_COND_RESCHED)
		set_freezable();

	sched_set_fifo_low(current);
	pr_info("%s: spinning in %s\n", __func__,
		spin_mode_desc(kthread_spin_mode));
	complete(&spinner_started);

	spin_until_patched(kthread_spin_mode);

	sched_set_normal(current, 0);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(HZ);

	return 0;
}

static int user_spin_open(struct inode *inode, struct file *file)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	return 0;
}

static ssize_t user_spin_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	int orig_nice;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (*ppos > 0 || READ_ONCE(stop_spin))
		return 0;

	if (READ_ONCE(current->policy) != SCHED_NORMAL)
		return -EINVAL;
	orig_nice = task_nice(current);

	sched_set_fifo_low(current);
	pr_info("%s: spinning in cond_resched()\n", __func__);

	spin_until_patched(SPIN_COND_RESCHED);

	sched_set_normal(current, orig_nice);
	*ppos = 1;
	return 0;
}

static ssize_t user_spin_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	WRITE_ONCE(stop_spin, true);
	return count;
}

static const struct proc_ops user_spin_ops = {
	.proc_open	= user_spin_open,
	.proc_read	= user_spin_read,
	.proc_write	= user_spin_write,
};

static int __init test_klp_cond_resched_init(void)
{
	if (!mode || !strcmp(mode, "cond_resched"))
		kthread_spin_mode = SPIN_COND_RESCHED;
	else if (!strcmp(mode, "try_to_freeze"))
		kthread_spin_mode = SPIN_TRY_TO_FREEZE;
	else if (!strcmp(mode, "kthread_freezable"))
		kthread_spin_mode = SPIN_KTHREAD_FREEZABLE;
	else
		return -EINVAL;

	if (kthread_spin_mode != SPIN_COND_RESCHED && !spawn_kthread)
		return -EINVAL;

	WRITE_ONCE(stop_spin, false);

	if (spawn_kthread) {
		scoped_guard(cpus_read_lock) {
			if (target_cpu < 0)
				target_cpu = cpumask_last(cpu_online_mask);
			if ((unsigned int)target_cpu >= nr_cpu_ids ||
			    !cpu_online(target_cpu))
				return -EINVAL;

			cond_resched_tsk = kthread_create_on_cpu(
				cond_resched_kthread_fn, NULL, target_cpu,
				"klp_cond_resched/%u");
			if (IS_ERR(cond_resched_tsk)) {
				int ret = PTR_ERR(cond_resched_tsk);

				cond_resched_tsk = NULL;
				return ret;
			}
			wake_up_process(cond_resched_tsk);
		}
		wait_for_completion(&spinner_started);
	}

	proc_entry = proc_create("test_klp_cond_resched", 0600, NULL,
				 &user_spin_ops);
	if (!proc_entry) {
		if (cond_resched_tsk) {
			WRITE_ONCE(stop_spin, true);
			kthread_stop(cond_resched_tsk);
			cond_resched_tsk = NULL;
		}
		return -ENOMEM;
	}

	return 0;
}

static void __exit test_klp_cond_resched_exit(void)
{
	WRITE_ONCE(stop_spin, true);
	if (cond_resched_tsk)
		kthread_stop(cond_resched_tsk);
	proc_remove(proc_entry);
	pr_info("stopped\n");
}

module_init(test_klp_cond_resched_init);
module_exit(test_klp_cond_resched_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Livepatch test: CPU-bound cond_resched() and freezer transitions");
